#include "muon/conditions/v3/store.hh"

#include <filesystem>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <cstring>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <zstd.h>

#include "muon/edm/sha256.hh"

namespace muon::conditions::v3 {
namespace detail {

// Forward declarations from sqlite_helpers.cc
struct SqliteStmtDeleter {
  void operator()(sqlite3_stmt* stmt) const noexcept;
};
struct SqliteDbDeleter {
  void operator()(sqlite3* db) const noexcept;
};
using UniqueSqliteStmt = std::unique_ptr<sqlite3_stmt, SqliteStmtDeleter>;
using UniqueSqliteDb = std::unique_ptr<sqlite3, SqliteDbDeleter>;

class ScopedStmtReset {
 public:
  explicit ScopedStmtReset(sqlite3_stmt* stmt) noexcept;
  ~ScopedStmtReset() noexcept;
  ScopedStmtReset(const ScopedStmtReset&) = delete;
  ScopedStmtReset& operator=(const ScopedStmtReset&) = delete;
  [[nodiscard]] sqlite3_stmt* get() const noexcept;
 private:
  sqlite3_stmt* stmt_;
};

std::int64_t NowUtcNs() noexcept;
std::uint64_t NextTempSeq() noexcept;
bool PrepareStmt(sqlite3* db,
                 std::string_view sql,
                 UniqueSqliteStmt& out,
                 std::string& error_out);
bool ExecSql(sqlite3* db, std::string_view sql, std::string& error_out);
bool QueryInt64Pragma(sqlite3* db,
                      std::string_view pragma_sql,
                      std::int64_t& value_out,
                      std::string& error_out);
bool QueryTextPragma(sqlite3* db,
                     std::string_view pragma_sql,
                     std::string& value_out,
                     std::string& error_out);
bool BindText(sqlite3_stmt* stmt, int idx, std::string_view text);
bool BindBlob(sqlite3_stmt* stmt, int idx, const void* data, std::size_t size);
bool BindOptionalText(sqlite3_stmt* stmt, int idx, const std::optional<std::string>& text);
bool BindOptionalInt64(sqlite3_stmt* stmt, int idx, const std::optional<std::int64_t>& val);
bool BindOptionalUInt64(sqlite3_stmt* stmt, int idx, const std::optional<std::uint64_t>& val);
std::string ColText(sqlite3_stmt* stmt, int col);
std::optional<std::string> ColOptionalText(sqlite3_stmt* stmt, int col);
std::optional<std::int64_t> ColOptionalInt64(sqlite3_stmt* stmt, int col);
std::string PercentEncodeFileUri(std::string_view path, std::string_view query);
bool DecompressZstdBounded(std::string_view zstd_bytes,
                           std::size_t max_bytes,
                           std::vector<unsigned char>& out,
                           std::string& error_out);
bool CompressZstd(const void* data,
                  std::size_t size,
                  std::vector<std::uint8_t>& out,
                  std::string& error_out,
                  int level = 3);
bool EnsureDirectoryRecursive(const std::string& path, std::string& error_out);
std::string ParentDirectory(const std::string& path);
bool AtomicWriteFile(const std::string& dest_path,
                     const void* data,
                     std::size_t size,
                     std::string& error_out);
bool FsyncFileAndParent(const std::string& path, std::string& error_out);

// Opaque resolver statement cache implemented in lamport_resolver.cc
struct ResolverStmtCache;
void DestroyResolverStmtCache(ResolverStmtCache* cache) noexcept;

// Internal unlocked resolver hooks implemented in lamport_resolver.cc
bool ListWindowsInRangeImpl(sqlite3* db,
                            ResolverStmtCache& cache,
                            std::string_view condition_type,
                            std::string_view timeline,
                            std::int64_t from_ns,
                            std::int64_t to_ns,
                            const std::map<std::string, std::uint64_t>* vector_cut,
                            std::vector<EffectiveWindow>& out,
                            std::string& error_out);

bool ResolveImpl(sqlite3* db,
                 ResolverStmtCache& cache,
                 std::string_view condition_type,
                 std::string_view timeline_or_set,
                 bool is_condition_set,
                 std::int64_t utc_ns,
                 std::optional<EffectiveWindow>& out,
                 std::string& error_out);

bool ResolveBracketedImpl(sqlite3* db,
                          ResolverStmtCache& cache,
                          std::string_view condition_type,
                          std::string_view timeline_or_set,
                          bool is_condition_set,
                          std::int64_t utc_ns,
                          std::int64_t max_interp_gap_ns,
                          std::optional<BracketedWindows>& out,
                          std::string& error_out);

ResolverStmtCache* CreateResolverStmtCache();

}  // namespace detail

namespace {

constexpr std::size_t kMaxBundleDecompressedBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::int64_t kOneSecondNs = 1'000'000'000LL;

class ScopedSqliteTransaction {
 public:
  explicit ScopedSqliteTransaction(sqlite3* db) noexcept : db_(db) {}
  ~ScopedSqliteTransaction() noexcept {
    if (active_ && db_ != nullptr) {
      std::string ignore_err;
      (void)detail::ExecSql(db_, "ROLLBACK;", ignore_err);
    }
  }

  ScopedSqliteTransaction(const ScopedSqliteTransaction&) = delete;
  ScopedSqliteTransaction& operator=(const ScopedSqliteTransaction&) = delete;

  [[nodiscard]] bool BeginImmediate(std::string& error_out) {
    if (db_ == nullptr) {
      error_out = "null sqlite db";
      return false;
    }
    if (sqlite3_get_autocommit(db_) == 0) {
      // Already inside an outer transaction; nothing to start.
      return true;
    }
    if (!detail::ExecSql(db_, "BEGIN IMMEDIATE;", error_out)) {
      return false;
    }
    active_ = true;
    return true;
  }

  [[nodiscard]] bool Commit(std::string& error_out) {
    if (!active_) {
      return true;
    }
    if (!detail::ExecSql(db_, "COMMIT;", error_out)) {
      return false;
    }
    active_ = false;
    return true;
  }

 private:
  sqlite3* db_;
  bool active_{false};
};

class ScopedDetachBdl {
 public:
  explicit ScopedDetachBdl(sqlite3* db) noexcept : db_(db) {}
  ~ScopedDetachBdl() noexcept {
    if (attached_ && db_ != nullptr) {
      std::string ignore_err;
      (void)detail::ExecSql(db_, "DETACH DATABASE bdl;", ignore_err);
    }
  }
  void MarkAttached() noexcept { attached_ = true; }
  bool DetachNow(std::string& error_out) {
    if (!attached_) {
      return true;
    }
    attached_ = false;
    return detail::ExecSql(db_, "DETACH DATABASE bdl;", error_out);
  }
 private:
  sqlite3* db_;
  bool attached_{false};
};

class ScopedTempFileCleanup {
 public:
  explicit ScopedTempFileCleanup(std::string path) : path_(std::move(path)) {}
  ~ScopedTempFileCleanup() noexcept {
    if (!path_.empty()) {
      ::unlink(path_.c_str());
    }
  }
  void Release() noexcept { path_.clear(); }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }
 private:
  std::string path_;
};

bool IsValidDeploymentTier(std::string_view tier) noexcept {
  return tier == "standalone" || tier == "appliance" || tier == "fleet_edge" ||
         tier == "fleet_center" || tier == "candidate_overlay" || tier == "portable_bundle";
}

bool ValidateV3HeaderAndSchema(sqlite3* db, std::string& error_out) {
  std::int64_t app_id = 0;
  if (!detail::QueryInt64Pragma(db, "PRAGMA application_id;", app_id, error_out)) {
    return false;
  }
  if (static_cast<std::uint32_t>(app_id) != kConditionsDbMagicAppId) {
    std::ostringstream oss;
    oss << "invalid SQLite application_id: expected 0x" << std::hex << kConditionsDbMagicAppId
        << ", got 0x" << static_cast<std::uint32_t>(app_id);
    error_out = oss.str();
    return false;
  }

  std::int64_t user_ver = 0;
  if (!detail::QueryInt64Pragma(db, "PRAGMA user_version;", user_ver, error_out)) {
    return false;
  }
  if (user_ver != 3) {
    error_out = "invalid SQLite user_version: expected 3, got " + std::to_string(user_ver);
    return false;
  }

  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          db,
          "SELECT COUNT(*) FROM sqlite_master WHERE type='table' "
          "AND name IN ('cond_station_meta', 'cond_types', 'cond_payloads', 'cond_validity_windows');",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  if (sqlite3_step(stmt.get()) != SQLITE_ROW || sqlite3_column_int64(stmt.get(), 0) != 4) {
    error_out = "database is missing required v3 conditions tables";
    return false;
  }
  return true;
}

std::string FormatUtcNsIsoZ(std::int64_t utc_ns) {
  const std::int64_t clamped = std::max<std::int64_t>(0, utc_ns);
  const std::time_t secs = static_cast<std::time_t>(clamped / kOneSecondNs);
  const std::int64_t sub_ns = clamped % kOneSecondNs;
  std::tm tm_utc{};
  ::gmtime_r(&secs, &tm_utc);
  std::ostringstream oss;
  oss << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%S");
  if (sub_ns != 0) {
    oss << "." << std::setw(9) << std::setfill('0') << sub_ns;
  }
  oss << "Z";
  return oss.str();
}

std::array<double, 4> NormalizeQuat(std::array<double, 4> q) noexcept {
  const double norm2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
  if (!(norm2 > 0.0) || !std::isfinite(norm2)) {
    return {{0.0, 0.0, 0.0, 1.0}};
  }
  const double inv = 1.0 / std::sqrt(norm2);
  return {{q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv}};
}

std::array<double, 4> MulQuat(const std::array<double, 4>& a,
                              const std::array<double, 4>& b) noexcept {
  // Hamilton product for [x, y, z, w]
  return {{
      a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
      a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
      a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
      a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
  }};
}

std::array<double, 4> EulerIntrinsicZyxDegToQuat(double yaw_z_deg,
                                                 double pitch_y_deg,
                                                 double roll_x_deg) noexcept {
  constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
  const double hz = 0.5 * yaw_z_deg * kDegToRad;
  const double hy = 0.5 * pitch_y_deg * kDegToRad;
  const double hx = 0.5 * roll_x_deg * kDegToRad;
  const std::array<double, 4> qz{{0.0, 0.0, std::sin(hz), std::cos(hz)}};
  const std::array<double, 4> qy{{0.0, std::sin(hy), 0.0, std::cos(hy)}};
  const std::array<double, 4> qx{{std::sin(hx), 0.0, 0.0, std::cos(hx)}};
  return NormalizeQuat(MulQuat(qz, MulQuat(qy, qx)));
}

}  // namespace

struct SqliteConditionsStoreV3::Impl {
  mutable std::mutex mu{};
  detail::UniqueSqliteDb db{nullptr};
  std::string db_path{};
  std::string origin_db_uuid{};
  bool read_only{false};
  bool is_memory{false};

  // Cached prepared statements (always reset via ScopedStmtReset; finalized before db close).
  detail::UniqueSqliteStmt stmt_data_version{nullptr};
  detail::UniqueSqliteStmt stmt_put_payload{nullptr};
  detail::UniqueSqliteStmt stmt_load_payload{nullptr};
  detail::UniqueSqliteStmt stmt_payload_info{nullptr};
  detail::UniqueSqliteStmt stmt_max_origin_seq{nullptr};
  detail::UniqueSqliteStmt stmt_max_logical_seq{nullptr};
  detail::UniqueSqliteStmt stmt_insert_window{nullptr};

  std::unique_ptr<detail::ResolverStmtCache, void (*)(detail::ResolverStmtCache*)> resolver_cache{
      detail::CreateResolverStmtCache(), &detail::DestroyResolverStmtCache};

  void FinalizeAllStatements() noexcept {
    stmt_data_version.reset();
    stmt_put_payload.reset();
    stmt_load_payload.reset();
    stmt_payload_info.reset();
    stmt_max_origin_seq.reset();
    stmt_max_logical_seq.reset();
    stmt_insert_window.reset();
    resolver_cache.reset();
  }

  [[nodiscard]] bool ReadStationMetaUnlocked(StationMetaRecord& out,
                                              std::string& error_out) const {
    out = StationMetaRecord{};
    detail::UniqueSqliteStmt stmt;
    if (!detail::PrepareStmt(
            db.get(),
            "SELECT station_id, db_instance_uuid, detector_serial, deployment_tier, "
            "last_applied_bundle_seq, created_utc_ns, schema_version "
            "FROM cond_station_meta WHERE singleton_id = 1;",
            stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(stmt.get());
    const int rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
      error_out = "cond_station_meta singleton row missing";
      return false;
    }
    out.station_id = detail::ColText(stmt.get(), 0);
    out.db_instance_uuid = detail::ColText(stmt.get(), 1);
    out.detector_serial = detail::ColText(stmt.get(), 2);
    out.deployment_tier = detail::ColText(stmt.get(), 3);
    out.last_applied_bundle_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 4));
    out.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 5));
    out.schema_version = static_cast<std::int32_t>(sqlite3_column_int(stmt.get(), 6));
    return true;
  }

  [[nodiscard]] bool PrepareWriterFastStatements(std::string& error_out) {
    if (!detail::PrepareStmt(db.get(), "PRAGMA data_version;", stmt_data_version, error_out)) {
      return false;
    }
    if (!detail::PrepareStmt(
            db.get(),
            "INSERT OR IGNORE INTO cond_payloads "
            "(sha256, condition_type, payload_format, schema_id, pedigree, "
            "uncompressed_byte_size, stored_byte_size, meta_json, created_utc_ns, payload_blob) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
            stmt_put_payload,
            error_out)) {
      return false;
    }
    if (!detail::PrepareStmt(
            db.get(),
            "SELECT COALESCE(MAX(origin_seq), 0) + 1 FROM cond_validity_windows "
            "WHERE origin_db_uuid = ?1;",
            stmt_max_origin_seq,
            error_out)) {
      return false;
    }
    if (!detail::PrepareStmt(
            db.get(),
            "SELECT COALESCE(MAX(logical_seq), 0) + 1 FROM cond_validity_windows;",
            stmt_max_logical_seq,
            error_out)) {
      return false;
    }
    if (!detail::PrepareStmt(
            db.get(),
            "INSERT INTO cond_validity_windows "
            "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, "
            "valid_from_ns, valid_to_ns, is_epoch_promotion, is_revert_to_parent, epoch_id, "
            "payload_sha256, promotion_id, boot_session_seq, observed_mono_ns, clock_quality, "
            "committed_utc_ns, source_run_id, campaign_id, author, calibration_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, "
            "?17, ?18, ?19, ?20);",
            stmt_insert_window,
            error_out)) {
      return false;
    }
    return true;
  }

  [[nodiscard]] bool PutPayloadUnlocked(const ConditionDocument& doc,
                                        PayloadFormat format,
                                        std::int64_t now_utc_ns,
                                        std::string& sha256_out,
                                        std::string& error_out) {
    sha256_out.clear();
    if (read_only) {
      error_out = "conditions store is read-only";
      return false;
    }
    if (!doc.IsValid()) {
      error_out = "ConditionDocument is invalid";
      return false;
    }

    std::string sha256;
    if (!doc.ComputeParamsCanonicalSha256(sha256, error_out)) {
      return false;
    }

    // Fast-path deduplication: if payload sha256 is already stored, skip encoding & DB write.
    {
      detail::UniqueSqliteStmt exists_stmt;
      if (!detail::PrepareStmt(
              db.get(),
              "SELECT 1 FROM cond_payloads WHERE sha256 = ?1 LIMIT 1;",
              exists_stmt,
              error_out)) {
        return false;
      }
      detail::ScopedStmtReset guard(exists_stmt.get());
      if (!detail::BindText(exists_stmt.get(), 1, sha256)) {
        error_out = "failed binding sha256 dedup check";
        return false;
      }
      if (sqlite3_step(exists_stmt.get()) == SQLITE_ROW) {
        sha256_out = std::move(sha256);
        return true;
      }
    }

    std::string meta_json;
    if (!doc.ExportMetaJsonString(meta_json, error_out)) {
      return false;
    }
    if (meta_json.empty()) {
      meta_json = "{}";
    }

    std::string encoded_blob;
    std::size_t uncompressed_bytes = 0U;
    if (!EncodeDbPayload(doc, format, encoded_blob, uncompressed_bytes, error_out)) {
      return false;
    }
    if (encoded_blob.empty() || encoded_blob.size() > kMaxPayloadBytes) {
      error_out = "encoded payload_blob size out of bounds (1..16 MiB): " +
                  std::to_string(encoded_blob.size());
      return false;
    }

    const std::string pedigree =
        doc.meta().pedigree.empty() ? std::string("CALIBRATED") : doc.meta().pedigree;
    const std::int64_t created_ns = (now_utc_ns >= 0) ? now_utc_ns : detail::NowUtcNs();

    if (!stmt_put_payload) {
      if (!detail::PrepareStmt(
              db.get(),
              "INSERT OR IGNORE INTO cond_payloads "
              "(sha256, condition_type, payload_format, schema_id, pedigree, "
              "uncompressed_byte_size, stored_byte_size, meta_json, created_utc_ns, payload_blob) "
              "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
              stmt_put_payload,
              error_out)) {
        return false;
      }
    }

    ScopedSqliteTransaction txn(db.get());
    if (!txn.BeginImmediate(error_out)) {
      return false;
    }

    {
      detail::ScopedStmtReset guard(stmt_put_payload.get());
      if (!detail::BindText(stmt_put_payload.get(), 1, sha256) ||
          !detail::BindText(stmt_put_payload.get(), 2, doc.condition_type()) ||
          !detail::BindText(stmt_put_payload.get(), 3, ToString(format)) ||
          !detail::BindText(stmt_put_payload.get(), 4, doc.schema_id()) ||
          !detail::BindText(stmt_put_payload.get(), 5, pedigree) ||
          sqlite3_bind_int64(
              stmt_put_payload.get(), 6, static_cast<sqlite3_int64>(uncompressed_bytes)) !=
              SQLITE_OK ||
          sqlite3_bind_int64(
              stmt_put_payload.get(), 7, static_cast<sqlite3_int64>(encoded_blob.size())) !=
              SQLITE_OK ||
          !detail::BindText(stmt_put_payload.get(), 8, meta_json) ||
          sqlite3_bind_int64(stmt_put_payload.get(), 9, static_cast<sqlite3_int64>(created_ns)) !=
              SQLITE_OK ||
          !detail::BindBlob(
              stmt_put_payload.get(), 10, encoded_blob.data(), encoded_blob.size())) {
        error_out = std::string("failed binding PutPayload statement: ") + sqlite3_errmsg(db.get());
        return false;
      }
      const int rc = sqlite3_step(stmt_put_payload.get());
      if (rc != SQLITE_DONE) {
        error_out = std::string("PutPayload insert failed: ") + sqlite3_errmsg(db.get());
        return false;
      }
    }

    if (!txn.Commit(error_out)) {
      return false;
    }
    sha256_out = std::move(sha256);
    return true;
  }

  [[nodiscard]] bool InsertWindowUnlocked(const WindowInsertSpec& spec,
                                          std::uint64_t& origin_seq_out,
                                          std::uint64_t& logical_seq_out,
                                          std::string& error_out) {
    origin_seq_out = 0U;
    logical_seq_out = 0U;
    if (read_only) {
      error_out = "conditions store is read-only";
      return false;
    }
    if (origin_db_uuid.size() < 16U) {
      error_out = "store origin_db_uuid is invalid";
      return false;
    }
    if (spec.is_revert_to_parent) {
      if (spec.payload_sha256.has_value() && !spec.payload_sha256->empty()) {
        error_out = "revert tombstone must not carry payload_sha256";
        return false;
      }
      if (spec.is_epoch_promotion) {
        error_out = "revert tombstone cannot set is_epoch_promotion=true";
        return false;
      }
    } else if (!spec.payload_sha256.has_value() || spec.payload_sha256->size() != 64U) {
      error_out = "non-revert window requires 64-hex payload_sha256";
      return false;
    }

    if (!stmt_max_origin_seq || !stmt_max_logical_seq || !stmt_insert_window) {
      if (!PrepareWriterFastStatements(error_out)) {
        return false;
      }
    }

    ScopedSqliteTransaction txn(db.get());
    if (!txn.BeginImmediate(error_out)) {
      return false;
    }

    std::uint64_t next_origin_seq = 0U;
    {
      detail::ScopedStmtReset guard(stmt_max_origin_seq.get());
      if (!detail::BindText(stmt_max_origin_seq.get(), 1, origin_db_uuid) ||
          sqlite3_step(stmt_max_origin_seq.get()) != SQLITE_ROW) {
        error_out = std::string("failed querying max(origin_seq): ") + sqlite3_errmsg(db.get());
        return false;
      }
      next_origin_seq =
          static_cast<std::uint64_t>(sqlite3_column_int64(stmt_max_origin_seq.get(), 0));
    }

    std::uint64_t next_logical_seq = 0U;
    {
      detail::ScopedStmtReset guard(stmt_max_logical_seq.get());
      if (sqlite3_step(stmt_max_logical_seq.get()) != SQLITE_ROW) {
        error_out = std::string("failed querying max(logical_seq): ") + sqlite3_errmsg(db.get());
        return false;
      }
      next_logical_seq =
          static_cast<std::uint64_t>(sqlite3_column_int64(stmt_max_logical_seq.get(), 0));
    }

    const std::optional<std::string> payload_opt =
        spec.is_revert_to_parent ? std::nullopt : spec.payload_sha256;
    const std::optional<std::string> promo_opt =
        (spec.promotion_id.has_value() && !spec.promotion_id->empty())
            ? spec.promotion_id
            : std::nullopt;
    const std::optional<std::uint64_t> boot_opt =
        (spec.boot_session_seq.has_value() && *spec.boot_session_seq >= 1U)
            ? spec.boot_session_seq
            : std::nullopt;
    const std::string calib_json =
        spec.calibration_json.empty() ? std::string("{}") : spec.calibration_json;
    const std::int64_t committed_ns =
        (spec.committed_utc_ns > 0) ? spec.committed_utc_ns : detail::NowUtcNs();

    {
      detail::ScopedStmtReset guard(stmt_insert_window.get());
      if (!detail::BindText(stmt_insert_window.get(), 1, origin_db_uuid) ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 2, static_cast<sqlite3_int64>(next_origin_seq)) !=
              SQLITE_OK ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 3, static_cast<sqlite3_int64>(next_logical_seq)) !=
              SQLITE_OK ||
          !detail::BindText(stmt_insert_window.get(), 4, spec.condition_type) ||
          !detail::BindText(stmt_insert_window.get(), 5, spec.timeline) ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 6, static_cast<sqlite3_int64>(spec.valid_from_ns)) !=
              SQLITE_OK ||
          !detail::BindOptionalInt64(stmt_insert_window.get(), 7, spec.valid_to_ns) ||
          sqlite3_bind_int(stmt_insert_window.get(), 8, spec.is_epoch_promotion ? 1 : 0) !=
              SQLITE_OK ||
          sqlite3_bind_int(stmt_insert_window.get(), 9, spec.is_revert_to_parent ? 1 : 0) !=
              SQLITE_OK ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 10, static_cast<sqlite3_int64>(spec.epoch_id)) !=
              SQLITE_OK ||
          !detail::BindOptionalText(stmt_insert_window.get(), 11, payload_opt) ||
          !detail::BindOptionalText(stmt_insert_window.get(), 12, promo_opt) ||
          !detail::BindOptionalUInt64(stmt_insert_window.get(), 13, boot_opt) ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 14, static_cast<sqlite3_int64>(spec.observed_mono_ns)) !=
              SQLITE_OK ||
          !detail::BindText(stmt_insert_window.get(), 15, ToString(spec.clock_quality)) ||
          sqlite3_bind_int64(
              stmt_insert_window.get(), 16, static_cast<sqlite3_int64>(committed_ns)) !=
              SQLITE_OK ||
          !detail::BindText(stmt_insert_window.get(), 17, spec.source_run_id) ||
          !detail::BindText(stmt_insert_window.get(), 18, spec.campaign_id) ||
          !detail::BindText(stmt_insert_window.get(), 19, spec.author) ||
          !detail::BindText(stmt_insert_window.get(), 20, calib_json)) {
        error_out =
            std::string("failed binding InsertWindow statement: ") + sqlite3_errmsg(db.get());
        return false;
      }
      const int rc = sqlite3_step(stmt_insert_window.get());
      if (rc != SQLITE_DONE) {
        error_out = std::string("InsertWindow failed: ") + sqlite3_errmsg(db.get());
        return false;
      }
    }

    if (!txn.Commit(error_out)) {
      return false;
    }
    origin_seq_out = next_origin_seq;
    logical_seq_out = next_logical_seq;
    return true;
  }

  [[nodiscard]] bool LoadDocumentUnlocked(std::string_view payload_sha256,
                                          std::string_view calibration_json,
                                          ConditionDocument& doc_out,
                                          std::string& error_out) const {
    if (!db) {
      error_out = "conditions store is not open";
      return false;
    }
    detail::UniqueSqliteStmt stmt;
    if (!detail::PrepareStmt(
            db.get(),
            "SELECT condition_type, payload_format, schema_id, meta_json, payload_blob "
            "FROM cond_payloads WHERE sha256 = ?1;",
            stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(stmt.get());
    if (!detail::BindText(stmt.get(), 1, payload_sha256)) {
      error_out = "failed binding sha256";
      return false;
    }
    const int rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
      error_out = "payload not found: " + std::string(payload_sha256);
      return false;
    }
    const std::string cond_type = detail::ColText(stmt.get(), 0);
    const std::string fmt_str = detail::ColText(stmt.get(), 1);
    const std::string schema_id = detail::ColText(stmt.get(), 2);
    const std::string meta_json = detail::ColText(stmt.get(), 3);
    const void* blob_ptr = sqlite3_column_blob(stmt.get(), 4);
    const int blob_len = sqlite3_column_bytes(stmt.get(), 4);
    const std::string_view blob_view(
        (blob_ptr != nullptr && blob_len > 0) ? static_cast<const char*>(blob_ptr) : "",
        static_cast<std::size_t>(std::max(0, blob_len)));

    PayloadFormat fmt = PayloadFormat::kJsonZst;
    if (!ParsePayloadFormat(fmt_str, fmt)) {
      error_out = "unknown payload_format in cond_payloads: " + fmt_str;
      return false;
    }
    const std::string_view calib_view =
        calibration_json.empty() ? std::string_view("{}") : calibration_json;
    return DecodeDbPayload(
        cond_type, schema_id, fmt, blob_view, meta_json, calib_view, doc_out, error_out);
  }

  [[nodiscard]] bool EnsureTimelineUnlocked(const TimelineRecord& timeline,
                                            std::string& error_out) {
    if (read_only) {
      error_out = "conditions store is read-only";
      return false;
    }
    if (timeline.condition_type.empty() || timeline.timeline.empty()) {
      error_out = "timeline condition_type and name must be non-empty";
      return false;
    }
    ScopedSqliteTransaction txn(db.get());
    if (!txn.BeginImmediate(error_out)) {
      return false;
    }

    {
      detail::UniqueSqliteStmt check_stmt;
      if (!detail::PrepareStmt(
              db.get(),
              "SELECT parent_timeline, timeline_policy FROM cond_timelines "
              "WHERE condition_type = ?1 AND timeline = ?2;",
              check_stmt,
              error_out)) {
        return false;
      }
      detail::ScopedStmtReset guard(check_stmt.get());
      if (!detail::BindText(check_stmt.get(), 1, timeline.condition_type) ||
          !detail::BindText(check_stmt.get(), 2, timeline.timeline)) {
        error_out = "failed binding timeline check";
        return false;
      }
      const int rc = sqlite3_step(check_stmt.get());
      if (rc == SQLITE_ROW) {
        const auto existing_parent = detail::ColOptionalText(check_stmt.get(), 0);
        const auto existing_policy = detail::ColText(check_stmt.get(), 1);
        if (existing_parent != timeline.parent_timeline ||
            existing_policy != timeline.timeline_policy) {
          error_out = "timeline already exists with different parent/policy: " +
                      timeline.condition_type + "/" + timeline.timeline;
          return false;
        }
        return txn.Commit(error_out);
      }
    }

    detail::UniqueSqliteStmt ins_stmt;
    if (!detail::PrepareStmt(
            db.get(),
            "INSERT INTO cond_timelines "
            "(condition_type, timeline, parent_timeline, timeline_policy, description, created_utc_ns) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6);",
            ins_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ins_stmt.get());
    const std::int64_t created_ns =
        (timeline.created_utc_ns > 0) ? timeline.created_utc_ns : detail::NowUtcNs();
    if (!detail::BindText(ins_stmt.get(), 1, timeline.condition_type) ||
        !detail::BindText(ins_stmt.get(), 2, timeline.timeline) ||
        !detail::BindOptionalText(ins_stmt.get(), 3, timeline.parent_timeline) ||
        !detail::BindText(ins_stmt.get(), 4, timeline.timeline_policy) ||
        !detail::BindText(ins_stmt.get(), 5, timeline.description) ||
        sqlite3_bind_int64(ins_stmt.get(), 6, static_cast<sqlite3_int64>(created_ns)) !=
            SQLITE_OK) {
      error_out = "failed binding EnsureTimeline";
      return false;
    }
    if (sqlite3_step(ins_stmt.get()) != SQLITE_DONE) {
      error_out = std::string("EnsureTimeline failed: ") + sqlite3_errmsg(db.get());
      return false;
    }
    return txn.Commit(error_out);
  }

  [[nodiscard]] bool BackupToMemoryUnlocked(detail::UniqueSqliteDb& mem_db_out,
                                            std::string& error_out) const {
    mem_db_out.reset();
    sqlite3* raw_mem = nullptr;
    const int open_rc = sqlite3_open_v2(
        ":memory:", &raw_mem, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    detail::UniqueSqliteDb mem_db(raw_mem);
    if (open_rc != SQLITE_OK || !mem_db) {
      error_out = std::string("failed opening :memory: backup target: ") +
                  (raw_mem != nullptr ? sqlite3_errmsg(raw_mem) : sqlite3_errstr(open_rc));
      return false;
    }

    sqlite3_backup* bak = sqlite3_backup_init(mem_db.get(), "main", db.get(), "main");
    if (bak == nullptr) {
      error_out = std::string("sqlite3_backup_init failed: ") + sqlite3_errmsg(mem_db.get());
      return false;
    }
    const int step_rc = sqlite3_backup_step(bak, -1);
    const int fin_rc = sqlite3_backup_finish(bak);
    if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
      error_out = std::string("sqlite3_backup failed: ") + sqlite3_errstr(fin_rc);
      return false;
    }
    mem_db_out = std::move(mem_db);
    return true;
  }
};

SqliteConditionsStoreV3::SqliteConditionsStoreV3() : impl_(std::make_unique<Impl>()) {}
SqliteConditionsStoreV3::~SqliteConditionsStoreV3() { Close(); }
SqliteConditionsStoreV3::SqliteConditionsStoreV3(SqliteConditionsStoreV3&&) noexcept = default;
SqliteConditionsStoreV3& SqliteConditionsStoreV3::operator=(
    SqliteConditionsStoreV3&&) noexcept = default;

bool SqliteConditionsStoreV3::OpenReadOnly(const std::string& db_path,
                                          std::unique_ptr<SqliteConditionsStoreV3>& out,
                                          std::string& error_out,
                                          bool immutable) {
  out.reset();
  error_out.clear();
  if (db_path.empty()) {
    error_out = "OpenReadOnly requires non-empty db_path";
    return false;
  }
  const std::string resolved_path = ResolveConditionsDbFilePath(db_path, false);
  struct stat st {};
  if (::stat(resolved_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    error_out = "conditions db does not exist or is not a regular file: " + resolved_path;
    return false;
  }

  auto try_open_ro = [&](bool use_immutable, detail::UniqueSqliteDb& db_out,
                         StationMetaRecord& meta_out, std::string& err_tmp) -> bool {
    err_tmp.clear();
    sqlite3* raw_db = nullptr;
    int rc = SQLITE_OK;
    if (use_immutable) {
      const std::string uri = detail::PercentEncodeFileUri(resolved_path, "immutable=1");
      rc = sqlite3_open_v2(uri.c_str(), &raw_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    } else {
      rc = sqlite3_open_v2(resolved_path.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr);
    }
    detail::UniqueSqliteDb candidate(raw_db);
    if (rc != SQLITE_OK || !candidate) {
      err_tmp = std::string("sqlite3_open_v2(READONLY) failed: ") +
                (raw_db != nullptr ? sqlite3_errmsg(raw_db) : sqlite3_errstr(rc));
      return false;
    }

    sqlite3_busy_timeout(candidate.get(), 5000);
    (void)sqlite3_db_config(candidate.get(), SQLITE_DBCONFIG_LOOKASIDE, nullptr, 0, 0);
    if (!detail::ExecSql(candidate.get(), "PRAGMA cache_size = -2048;", err_tmp)) {
      return false;
    }
    if (!ValidateV3HeaderAndSchema(candidate.get(), err_tmp)) {
      return false;
    }

    auto tmp_store = std::make_unique<SqliteConditionsStoreV3>();
    tmp_store->impl_->db = std::move(candidate);
    tmp_store->impl_->db_path = resolved_path;
    tmp_store->impl_->read_only = true;
    tmp_store->impl_->is_memory = false;
    if (!tmp_store->impl_->ReadStationMetaUnlocked(meta_out, err_tmp)) {
      return false;
    }
    db_out = std::move(tmp_store->impl_->db);
    return true;
  };

  detail::UniqueSqliteDb db;
  StationMetaRecord meta{};
  if (!try_open_ro(immutable, db, meta, error_out)) {
    if (!immutable) {
      struct stat wal_st {};
      const bool no_pending_wal =
          (::stat((resolved_path + "-wal").c_str(), &wal_st) != 0) || (wal_st.st_size == 0);
      std::string imm_err;
      if (no_pending_wal && try_open_ro(/*use_immutable=*/true, db, meta, imm_err)) {
        error_out.clear();
      } else {
        return false;
      }
    } else {
      return false;
    }
  }

  auto store = std::make_unique<SqliteConditionsStoreV3>();
  store->impl_->db = std::move(db);
  store->impl_->db_path = resolved_path;
  store->impl_->read_only = true;
  store->impl_->is_memory = false;
  store->impl_->origin_db_uuid = meta.db_instance_uuid;
  if (!detail::PrepareStmt(
          store->impl_->db.get(), "PRAGMA data_version;", store->impl_->stmt_data_version, error_out)) {
    return false;
  }
  out = std::move(store);
  return true;
}

bool SqliteConditionsStoreV3::OpenWriter(const std::string& db_path,
                                        std::unique_ptr<SqliteConditionsStoreV3>& out,
                                        std::string& error_out) {
  out.reset();
  error_out.clear();
  if (db_path.empty()) {
    error_out = "OpenWriter requires non-empty db_path";
    return false;
  }
  const std::string resolved_path = ResolveConditionsDbFilePath(db_path, false);
  struct stat st {};
  if (::stat(resolved_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 100) {
    error_out = "v3 conditions db does not exist or is empty: " + resolved_path;
    return false;
  }

  sqlite3* raw_db = nullptr;
  const int rc = sqlite3_open_v2(resolved_path.c_str(), &raw_db, SQLITE_OPEN_READWRITE, nullptr);
  detail::UniqueSqliteDb db(raw_db);
  if (rc != SQLITE_OK || !db) {
    error_out = std::string("sqlite3_open_v2(READWRITE) failed: ") +
                (raw_db != nullptr ? sqlite3_errmsg(raw_db) : sqlite3_errstr(rc));
    return false;
  }

  sqlite3_busy_timeout(db.get(), 5000);
  if (!ValidateV3HeaderAndSchema(db.get(), error_out)) {
    return false;
  }

  std::string journal_mode;
  if (!detail::QueryTextPragma(db.get(), "PRAGMA journal_mode=WAL;", journal_mode, error_out)) {
    return false;
  }
  if (journal_mode != "wal" && journal_mode != "WAL") {
    error_out = "failed to enable WAL journal_mode; got: " + journal_mode;
    return false;
  }
  if (!detail::ExecSql(
          db.get(),
          "PRAGMA synchronous=NORMAL;\n"
          "PRAGMA foreign_keys=ON;\n"
          "PRAGMA wal_autocheckpoint=1000;\n"
          "PRAGMA cache_size=-2048;",
          error_out)) {
    return false;
  }

  auto store = std::make_unique<SqliteConditionsStoreV3>();
  store->impl_->db = std::move(db);
  store->impl_->db_path = resolved_path;
  store->impl_->read_only = false;
  store->impl_->is_memory = false;

  StationMetaRecord meta{};
  if (!store->impl_->ReadStationMetaUnlocked(meta, error_out)) {
    return false;
  }
  store->impl_->origin_db_uuid = meta.db_instance_uuid;
  if (!store->impl_->PrepareWriterFastStatements(error_out)) {
    return false;
  }
  out = std::move(store);
  return true;
}

bool SqliteConditionsStoreV3::CreateEmptyWriter(const std::string& db_path,
                                               const StationMetaRecord& station_meta,
                                               std::unique_ptr<SqliteConditionsStoreV3>& out,
                                               std::string& error_out) {
  out.reset();
  error_out.clear();
  if (db_path.empty()) {
    error_out = "CreateEmptyWriter requires non-empty db_path";
    return false;
  }
  if (station_meta.station_id.empty()) {
    error_out = "station_meta.station_id must be non-empty";
    return false;
  }
  if (station_meta.db_instance_uuid.size() < 16U) {
    error_out = "station_meta.db_instance_uuid must have length >= 16";
    return false;
  }
  if (!IsValidDeploymentTier(station_meta.deployment_tier)) {
    error_out = "invalid station_meta.deployment_tier: " + station_meta.deployment_tier;
    return false;
  }
  if (station_meta.schema_version != 3) {
    error_out = "station_meta.schema_version must be 3";
    return false;
  }

  const bool is_mem = (db_path == ":memory:");
  const std::string resolved_path = is_mem ? db_path : ResolveConditionsDbFilePath(db_path, true);
  if (!is_mem) {
    struct stat st {};
    if (::stat(resolved_path.c_str(), &st) == 0 && st.st_size > 0) {
      error_out = "target database already exists and is non-empty: " + resolved_path;
      return false;
    }
    if (!detail::EnsureDirectoryRecursive(detail::ParentDirectory(resolved_path), error_out)) {
      return false;
    }
  }

  sqlite3* raw_db = nullptr;
  const int rc = sqlite3_open_v2(
      resolved_path.c_str(), &raw_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  detail::UniqueSqliteDb db(raw_db);
  if (rc != SQLITE_OK || !db) {
    error_out = std::string("sqlite3_open_v2(CREATE) failed: ") +
                (raw_db != nullptr ? sqlite3_errmsg(raw_db) : sqlite3_errstr(rc));
    return false;
  }

  sqlite3_busy_timeout(db.get(), 5000);
  const std::string_view ddl = EmbeddedConditionsDbV3SchemaSql();
  if (ddl.empty()) {
    error_out = "EmbeddedConditionsDbV3SchemaSql() returned empty DDL";
    return false;
  }
  if (!detail::ExecSql(db.get(), ddl, error_out)) {
    return false;
  }
  if (!is_mem) {
    std::string jmode;
    if (!detail::QueryTextPragma(db.get(), "PRAGMA journal_mode=WAL;", jmode, error_out)) {
      return false;
    }
    if (jmode != "wal" && jmode != "WAL") {
      error_out = "expected WAL journal_mode, got: " + jmode;
      return false;
    }
  }
  if (!detail::ExecSql(
          db.get(),
          "PRAGMA synchronous=NORMAL;\n"
          "PRAGMA foreign_keys=ON;\n"
          "PRAGMA wal_autocheckpoint=1000;\n"
          "PRAGMA cache_size=-2048;",
          error_out)) {
    return false;
  }
  if (!ValidateV3HeaderAndSchema(db.get(), error_out)) {
    return false;
  }

  {
    detail::UniqueSqliteStmt ins;
    if (!detail::PrepareStmt(
            db.get(),
            "INSERT INTO cond_station_meta "
            "(singleton_id, station_id, db_instance_uuid, detector_serial, deployment_tier, "
            "last_applied_bundle_seq, created_utc_ns, schema_version) "
            "VALUES (1, ?1, ?2, ?3, ?4, ?5, ?6, 3);",
            ins,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ins.get());
    const std::int64_t created_ns =
        (station_meta.created_utc_ns > 0) ? station_meta.created_utc_ns : detail::NowUtcNs();
    if (!detail::BindText(ins.get(), 1, station_meta.station_id) ||
        !detail::BindText(ins.get(), 2, station_meta.db_instance_uuid) ||
        !detail::BindText(ins.get(), 3, station_meta.detector_serial) ||
        !detail::BindText(ins.get(), 4, station_meta.deployment_tier) ||
        sqlite3_bind_int64(
            ins.get(), 5, static_cast<sqlite3_int64>(station_meta.last_applied_bundle_seq)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 6, static_cast<sqlite3_int64>(created_ns)) != SQLITE_OK) {
      error_out = "failed binding cond_station_meta insert";
      return false;
    }
    if (sqlite3_step(ins.get()) != SQLITE_DONE) {
      error_out = std::string("cond_station_meta insert failed: ") + sqlite3_errmsg(db.get());
      return false;
    }
  }

  auto store = std::make_unique<SqliteConditionsStoreV3>();
  store->impl_->db = std::move(db);
  store->impl_->db_path = resolved_path;
  store->impl_->origin_db_uuid = station_meta.db_instance_uuid;
  store->impl_->read_only = false;
  store->impl_->is_memory = is_mem;
  if (!store->impl_->PrepareWriterFastStatements(error_out)) {
    return false;
  }
  out = std::move(store);
  return true;
}

bool SqliteConditionsStoreV3::CreateInMemoryWriter(const StationMetaRecord& station_meta,
                                                   std::unique_ptr<SqliteConditionsStoreV3>& out,
                                                   std::string& error_out) {
  return CreateEmptyWriter(":memory:", station_meta, out, error_out);
}

bool SqliteConditionsStoreV3::OpenInMemoryFromZstd(std::string_view zstd_bytes,
                                                   std::unique_ptr<SqliteConditionsStoreV3>& out,
                                                   std::string& error_out) {
  out.reset();
  error_out.clear();

  std::vector<unsigned char> raw;
  if (!detail::DecompressZstdBounded(zstd_bytes, kMaxBundleDecompressedBytes, raw, error_out)) {
    return false;
  }
  if (raw.size() < 100U || std::memcmp(raw.data(), "SQLite format 3\0", 16U) != 0) {
    error_out = "decompressed bundle is not a valid SQLite 3 image";
    return false;
  }
  if (raw[18] == 2U || raw[19] == 2U) {
    error_out = "compressed bundle must be in rollback mode (journal_mode=DELETE), not WAL";
    return false;
  }

  unsigned char* sqlite_buf =
      static_cast<unsigned char*>(sqlite3_malloc64(static_cast<sqlite3_uint64>(raw.size())));
  if (sqlite_buf == nullptr) {
    error_out = "sqlite3_malloc64 failed for deserialized bundle";
    return false;
  }
  std::memcpy(sqlite_buf, raw.data(), raw.size());

  sqlite3* raw_db = nullptr;
  const int open_rc = sqlite3_open_v2(
      ":memory:", &raw_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  detail::UniqueSqliteDb db(raw_db);
  if (open_rc != SQLITE_OK || !db) {
    sqlite3_free(sqlite_buf);
    error_out = std::string("sqlite3_open_v2(:memory:) failed: ") +
                (raw_db != nullptr ? sqlite3_errmsg(raw_db) : sqlite3_errstr(open_rc));
    return false;
  }

  const int deser_rc = sqlite3_deserialize(
      db.get(),
      "main",
      sqlite_buf,
      static_cast<sqlite3_int64>(raw.size()),
      static_cast<sqlite3_int64>(raw.size()),
      SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY);
  if (deser_rc != SQLITE_OK) {
    error_out = std::string("sqlite3_deserialize failed: ") + sqlite3_errmsg(db.get());
    return false;
  }

  if (!detail::ExecSql(db.get(), "PRAGMA cache_size=-2048;", error_out)) {
    return false;
  }
  if (!ValidateV3HeaderAndSchema(db.get(), error_out)) {
    return false;
  }

  auto store = std::make_unique<SqliteConditionsStoreV3>();
  store->impl_->db = std::move(db);
  store->impl_->db_path = ":memory:";
  store->impl_->read_only = true;
  store->impl_->is_memory = true;

  StationMetaRecord meta{};
  if (!store->impl_->ReadStationMetaUnlocked(meta, error_out)) {
    return false;
  }
  store->impl_->origin_db_uuid = meta.db_instance_uuid;
  if (!detail::PrepareStmt(
          store->impl_->db.get(), "PRAGMA data_version;", store->impl_->stmt_data_version, error_out)) {
    return false;
  }
  out = std::move(store);
  return true;
}

void SqliteConditionsStoreV3::Close() {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->FinalizeAllStatements();
  impl_->db.reset();
}

const std::string& SqliteConditionsStoreV3::db_path() const noexcept {
  return impl_->db_path;
}

bool SqliteConditionsStoreV3::IsOpen() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->db != nullptr;
}

bool SqliteConditionsStoreV3::IsReadOnly() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->read_only;
}

std::int64_t SqliteConditionsStoreV3::DataVersion() const noexcept {
  if (!impl_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || !impl_->stmt_data_version) {
    return 0;
  }
  detail::ScopedStmtReset guard(impl_->stmt_data_version.get());
  if (sqlite3_step(impl_->stmt_data_version.get()) != SQLITE_ROW) {
    return 0;
  }
  return static_cast<std::int64_t>(sqlite3_column_int64(impl_->stmt_data_version.get(), 0));
}

bool SqliteConditionsStoreV3::ReadStationMeta(StationMetaRecord& out,
                                            std::string& error_out) const {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return impl_->ReadStationMetaUnlocked(out, error_out);
}

bool SqliteConditionsStoreV3::ReadBundleMeta(std::optional<BundleMetaRecord>& out,
                                           std::string& error_out) const {
  error_out.clear();
  out = std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT bundle_seq, target_station_id, expected_channel_map_sha256, "
          "expected_geometry_sha256, activation_policy, created_utc_ns, expires_utc_ns, "
          "key_id, signature_envelope FROM cond_bundle_meta WHERE singleton_id = 1;",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  const int rc = sqlite3_step(stmt.get());
  if (rc == SQLITE_DONE) {
    return true;
  }
  if (rc != SQLITE_ROW) {
    error_out = std::string("ReadBundleMeta query failed: ") + sqlite3_errmsg(impl_->db.get());
    return false;
  }
  BundleMetaRecord rec{};
  rec.bundle_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 0));
  rec.target_station_id = detail::ColText(stmt.get(), 1);
  rec.expected_channel_map_sha256 = detail::ColText(stmt.get(), 2);
  rec.expected_geometry_sha256 = detail::ColText(stmt.get(), 3);
  rec.activation_policy = detail::ColText(stmt.get(), 4);
  rec.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 5));
  rec.expires_utc_ns = detail::ColOptionalInt64(stmt.get(), 6);
  rec.key_id = detail::ColText(stmt.get(), 7);
  rec.signature_envelope = detail::ColText(stmt.get(), 8);
  out = std::move(rec);
  return true;
}

bool SqliteConditionsStoreV3::ListRegisteredTypes(std::vector<ConditionTypeTraits>& out,
                                                std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT t.condition_type, t.lifecycle_class, t.upgrade_class, t.payload_encoding, "
          "t.latest_schema_id, t.interp_semantics, t.default_max_interp_gap_ns, "
          "t.recommended_max_age_s, t.epoch_dependencies_json, COALESCE(s.schema_json, '') "
          "FROM cond_types t "
          "LEFT JOIN cond_type_schemas s "
          "  ON s.condition_type = t.condition_type AND s.schema_id = t.latest_schema_id "
          "ORDER BY t.condition_type ASC;",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ListRegisteredTypes failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    ConditionTypeTraits tr{};
    tr.condition_type = detail::ColText(stmt.get(), 0);
    (void)ParseConditionLifecycleClass(detail::ColText(stmt.get(), 1), tr.lifecycle_class);
    (void)ParseConditionUpgradeClass(detail::ColText(stmt.get(), 2), tr.upgrade_class);
    (void)ParseConditionReprKind(detail::ColText(stmt.get(), 3), tr.repr_kind);
    tr.schema_version = detail::ColText(stmt.get(), 4);
    (void)ParseInterpSemantics(detail::ColText(stmt.get(), 5), tr.interp_semantics);
    tr.supports_interp = (tr.interp_semantics != InterpSemantics::kDiscreteStep);
    tr.default_max_interp_gap_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 6));
    tr.recommended_max_age_s = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 7));
    const std::string deps_json = detail::ColText(stmt.get(), 8);
    if (!deps_json.empty()) {
      const auto parsed = nlohmann::json::parse(deps_json, nullptr, false);
      if (parsed.is_array()) {
        for (const auto& item : parsed) {
          if (item.is_string()) {
            tr.epoch_dependencies.push_back(item.get<std::string>());
          }
        }
      }
    }
    tr.schema_json = detail::ColText(stmt.get(), 9);
    out.push_back(std::move(tr));
  }
  return true;
}

bool SqliteConditionsStoreV3::ListTimelines(std::string_view condition_type,
                                          std::vector<TimelineRecord>& out,
                                          std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  const char* sql = condition_type.empty()
                        ? "SELECT condition_type, timeline, parent_timeline, timeline_policy, "
                          "description, created_utc_ns FROM cond_timelines "
                          "ORDER BY condition_type ASC, timeline ASC;"
                        : "SELECT condition_type, timeline, parent_timeline, timeline_policy, "
                          "description, created_utc_ns FROM cond_timelines "
                          "WHERE condition_type = ?1 ORDER BY timeline ASC;";
  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(impl_->db.get(), sql, stmt, error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  if (!condition_type.empty() && !detail::BindText(stmt.get(), 1, condition_type)) {
    error_out = "failed binding condition_type";
    return false;
  }
  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ListTimelines failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    TimelineRecord rec{};
    rec.condition_type = detail::ColText(stmt.get(), 0);
    rec.timeline = detail::ColText(stmt.get(), 1);
    rec.parent_timeline = detail::ColOptionalText(stmt.get(), 2);
    rec.timeline_policy = detail::ColText(stmt.get(), 3);
    rec.description = detail::ColText(stmt.get(), 4);
    rec.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 5));
    out.push_back(std::move(rec));
  }
  return true;
}

bool SqliteConditionsStoreV3::ListConditionSets(std::vector<ConditionSetRecord>& out,
                                              std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT condition_set, locked, description, created_utc_ns, author "
          "FROM cond_sets ORDER BY condition_set ASC;",
          stmt,
          error_out)) {
    return false;
  }
  {
    detail::ScopedStmtReset guard(stmt.get());
    while (true) {
      const int rc = sqlite3_step(stmt.get());
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        error_out = std::string("ListConditionSets failed: ") + sqlite3_errmsg(impl_->db.get());
        return false;
      }
      ConditionSetRecord rec{};
      rec.condition_set = detail::ColText(stmt.get(), 0);
      rec.locked = (sqlite3_column_int(stmt.get(), 1) != 0);
      rec.description = detail::ColText(stmt.get(), 2);
      rec.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 3));
      rec.author = detail::ColText(stmt.get(), 4);
      out.push_back(std::move(rec));
    }
  }

  detail::UniqueSqliteStmt m_stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT condition_type, timeline FROM cond_set_members WHERE condition_set = ?1;",
          m_stmt,
          error_out)) {
    return false;
  }
  detail::UniqueSqliteStmt c_stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT origin_db_uuid, max_origin_seq FROM cond_set_cuts WHERE condition_set = ?1;",
          c_stmt,
          error_out)) {
    return false;
  }

  for (auto& rec : out) {
    {
      detail::ScopedStmtReset mg(m_stmt.get());
      if (!detail::BindText(m_stmt.get(), 1, rec.condition_set)) {
        error_out = "failed binding condition_set";
        return false;
      }
      while (sqlite3_step(m_stmt.get()) == SQLITE_ROW) {
        rec.members[detail::ColText(m_stmt.get(), 0)] = detail::ColText(m_stmt.get(), 1);
      }
    }
    {
      detail::ScopedStmtReset cg(c_stmt.get());
      if (!detail::BindText(c_stmt.get(), 1, rec.condition_set)) {
        error_out = "failed binding condition_set";
        return false;
      }
      while (sqlite3_step(c_stmt.get()) == SQLITE_ROW) {
        rec.cuts[detail::ColText(c_stmt.get(), 0)] =
            static_cast<std::uint64_t>(sqlite3_column_int64(c_stmt.get(), 1));
      }
    }
  }
  return true;
}

bool SqliteConditionsStoreV3::GetConditionSet(std::string_view condition_set,
                                            ConditionSetRecord& out,
                                            std::string& error_out) const {
  error_out.clear();
  out = ConditionSetRecord{};
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT condition_set, locked, description, created_utc_ns, author "
          "FROM cond_sets WHERE condition_set = ?1;",
          stmt,
          error_out)) {
    return false;
  }
  {
    detail::ScopedStmtReset guard(stmt.get());
    if (!detail::BindText(stmt.get(), 1, condition_set)) {
      error_out = "failed binding condition_set";
      return false;
    }
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      error_out = "condition_set not found: " + std::string(condition_set);
      return false;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("GetConditionSet failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    out.condition_set = detail::ColText(stmt.get(), 0);
    out.locked = (sqlite3_column_int(stmt.get(), 1) != 0);
    out.description = detail::ColText(stmt.get(), 2);
    out.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 3));
    out.author = detail::ColText(stmt.get(), 4);
  }

  {
    detail::UniqueSqliteStmt m_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT condition_type, timeline FROM cond_set_members WHERE condition_set = ?1;",
            m_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(m_stmt.get());
    if (!detail::BindText(m_stmt.get(), 1, out.condition_set)) {
      error_out = "failed binding condition_set";
      return false;
    }
    while (sqlite3_step(m_stmt.get()) == SQLITE_ROW) {
      out.members[detail::ColText(m_stmt.get(), 0)] = detail::ColText(m_stmt.get(), 1);
    }
  }
  {
    detail::UniqueSqliteStmt c_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT origin_db_uuid, max_origin_seq FROM cond_set_cuts WHERE condition_set = ?1;",
            c_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(c_stmt.get());
    if (!detail::BindText(c_stmt.get(), 1, out.condition_set)) {
      error_out = "failed binding condition_set";
      return false;
    }
    while (sqlite3_step(c_stmt.get()) == SQLITE_ROW) {
      out.cuts[detail::ColText(c_stmt.get(), 0)] =
          static_cast<std::uint64_t>(sqlite3_column_int64(c_stmt.get(), 1));
    }
  }
  return true;
}

bool SqliteConditionsStoreV3::ListPromotions(std::size_t limit,
                                           std::vector<PromotionRecord>& out,
                                           std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT promotion_id, origin_db_uuid, target_timeline, source_kind, "
          "source_bundle_sha256, qc_evidence_sha256, quality_grade, author, reason, committed_utc_ns "
          "FROM cond_promotions ORDER BY committed_utc_ns DESC, rowid DESC LIMIT ?1;",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  const std::int64_t lim = (limit == 0U) ? -1 : static_cast<std::int64_t>(limit);
  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(lim));
  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ListPromotions failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    PromotionRecord rec{};
    rec.promotion_id = detail::ColText(stmt.get(), 0);
    rec.origin_db_uuid = detail::ColText(stmt.get(), 1);
    rec.target_timeline = detail::ColText(stmt.get(), 2);
    rec.source_kind = detail::ColText(stmt.get(), 3);
    rec.source_bundle_sha256 = detail::ColText(stmt.get(), 4);
    rec.qc_evidence_sha256 = detail::ColText(stmt.get(), 5);
    rec.quality_grade = detail::ColText(stmt.get(), 6);
    rec.author = detail::ColText(stmt.get(), 7);
    rec.reason = detail::ColText(stmt.get(), 8);
    rec.committed_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 9));
    out.push_back(std::move(rec));
  }
  return true;
}

bool SqliteConditionsStoreV3::ListWindowsInRange(
    std::string_view condition_type,
    std::string_view timeline,
    std::int64_t from_ns,
    std::int64_t to_ns,
    const std::map<std::string, std::uint64_t>* vector_cut,
    std::vector<EffectiveWindow>& out,
    std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return detail::ListWindowsInRangeImpl(impl_->db.get(),
                                        *impl_->resolver_cache,
                                        condition_type,
                                        timeline,
                                        from_ns,
                                        to_ns,
                                        vector_cut,
                                        out,
                                        error_out);
}

bool SqliteConditionsStoreV3::Resolve(std::string_view condition_type,
                                    std::string_view timeline_or_set,
                                    bool is_condition_set,
                                    std::int64_t utc_ns,
                                    std::optional<EffectiveWindow>& out,
                                    std::string& error_out) const {
  error_out.clear();
  out = std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return detail::ResolveImpl(impl_->db.get(),
                             *impl_->resolver_cache,
                             condition_type,
                             timeline_or_set,
                             is_condition_set,
                             utc_ns,
                             out,
                             error_out);
}

bool SqliteConditionsStoreV3::ResolveBracketed(std::string_view condition_type,
                                             std::string_view timeline_or_set,
                                             bool is_condition_set,
                                             std::int64_t utc_ns,
                                             std::int64_t max_interp_gap_ns,
                                             std::optional<BracketedWindows>& out,
                                             std::string& error_out) const {
  error_out.clear();
  out = std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return detail::ResolveBracketedImpl(impl_->db.get(),
                                      *impl_->resolver_cache,
                                      condition_type,
                                      timeline_or_set,
                                      is_condition_set,
                                      utc_ns,
                                      max_interp_gap_ns,
                                      out,
                                      error_out);
}

bool SqliteConditionsStoreV3::LoadDocument(std::string_view payload_sha256,
                                         std::string_view calibration_json,
                                         ConditionDocument& doc_out,
                                         std::string& error_out) const {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->LoadDocumentUnlocked(payload_sha256, calibration_json, doc_out, error_out);
}

bool SqliteConditionsStoreV3::GetPayloadInfo(std::string_view payload_sha256,
                                           StoredPayloadInfo& out,
                                           std::string& error_out) const {
  error_out.clear();
  out = StoredPayloadInfo{};
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT sha256, condition_type, payload_format, schema_id, pedigree, "
          "uncompressed_byte_size, stored_byte_size, meta_json, created_utc_ns "
          "FROM cond_payloads WHERE sha256 = ?1;",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  if (!detail::BindText(stmt.get(), 1, payload_sha256)) {
    error_out = "failed binding sha256";
    return false;
  }
  const int rc = sqlite3_step(stmt.get());
  if (rc == SQLITE_DONE) {
    error_out = "payload not found: " + std::string(payload_sha256);
    return false;
  }
  if (rc != SQLITE_ROW) {
    error_out = std::string("GetPayloadInfo failed: ") + sqlite3_errmsg(impl_->db.get());
    return false;
  }
  out.sha256 = detail::ColText(stmt.get(), 0);
  out.condition_type = detail::ColText(stmt.get(), 1);
  (void)ParsePayloadFormat(detail::ColText(stmt.get(), 2), out.payload_format);
  out.schema_id = detail::ColText(stmt.get(), 3);
  out.pedigree = detail::ColText(stmt.get(), 4);
  out.uncompressed_byte_size = static_cast<std::size_t>(sqlite3_column_int64(stmt.get(), 5));
  out.stored_byte_size = static_cast<std::size_t>(sqlite3_column_int64(stmt.get(), 6));
  out.meta_json = detail::ColText(stmt.get(), 7);
  out.created_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 8));
  return true;
}

bool SqliteConditionsStoreV3::ReadBootSessions(std::vector<BootSessionRecord>& out,
                                             std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(
          impl_->db.get(),
          "SELECT origin_db_uuid, boot_session_seq, kernel_boot_id, writer_role, "
          "opened_utc_ns, opened_mono_ns, session_base_utc_ns, initial_clock_quality "
          "FROM cond_boot_sessions ORDER BY origin_db_uuid ASC, boot_session_seq ASC;",
          stmt,
          error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ReadBootSessions failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    BootSessionRecord rec{};
    rec.origin_db_uuid = detail::ColText(stmt.get(), 0);
    rec.boot_session_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 1));
    rec.kernel_boot_id = detail::ColText(stmt.get(), 2);
    rec.writer_role = detail::ColText(stmt.get(), 3);
    rec.opened_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 4));
    rec.opened_mono_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 5));
    rec.session_base_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 6));
    (void)ParseClockQuality(detail::ColText(stmt.get(), 7), rec.initial_clock_quality);
    out.push_back(std::move(rec));
  }
  return true;
}

bool SqliteConditionsStoreV3::ReadClockAnchors(std::string_view origin_db_uuid,
                                             std::uint64_t boot_session_seq,
                                             std::vector<ClockAnchorRecord>& out,
                                             std::string& error_out) const {
  error_out.clear();
  out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  std::string sql =
      "SELECT origin_db_uuid, anchor_seq, boot_session_seq, mono_ns, true_utc_ns, "
      "clock_quality, recorded_at_mono_ns FROM cond_clock_anchors WHERE 1=1";
  if (!origin_db_uuid.empty()) {
    sql += " AND origin_db_uuid = ?1";
  }
  if (boot_session_seq > 0U) {
    sql += !origin_db_uuid.empty() ? " AND boot_session_seq = ?2" : " AND boot_session_seq = ?1";
  }
  sql += " ORDER BY mono_ns ASC, anchor_seq ASC;";

  detail::UniqueSqliteStmt stmt;
  if (!detail::PrepareStmt(impl_->db.get(), sql, stmt, error_out)) {
    return false;
  }
  detail::ScopedStmtReset guard(stmt.get());
  int next_idx = 1;
  if (!origin_db_uuid.empty()) {
    if (!detail::BindText(stmt.get(), next_idx++, origin_db_uuid)) {
      error_out = "failed binding origin_db_uuid";
      return false;
    }
  }
  if (boot_session_seq > 0U) {
    sqlite3_bind_int64(stmt.get(), next_idx++, static_cast<sqlite3_int64>(boot_session_seq));
  }

  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ReadClockAnchors failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    ClockAnchorRecord rec{};
    rec.origin_db_uuid = detail::ColText(stmt.get(), 0);
    rec.anchor_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 1));
    rec.boot_session_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.get(), 2));
    rec.mono_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 3));
    rec.true_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 4));
    (void)ParseClockQuality(detail::ColText(stmt.get(), 5), rec.clock_quality);
    rec.recorded_at_mono_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 6));
    out.push_back(std::move(rec));
  }
  return true;
}

bool SqliteConditionsStoreV3::VerifyIntegrity(std::string& detail_out) const {
  detail_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    detail_out = "conditions store is not open";
    return false;
  }

  std::string err;
  detail::UniqueSqliteStmt ic_stmt;
  if (!detail::PrepareStmt(impl_->db.get(), "PRAGMA integrity_check;", ic_stmt, err)) {
    detail_out = err;
    return false;
  }
  {
    detail::ScopedStmtReset guard(ic_stmt.get());
    std::vector<std::string> lines;
    while (true) {
      const int rc = sqlite3_step(ic_stmt.get());
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        detail_out =
            std::string("PRAGMA integrity_check failed: ") + sqlite3_errmsg(impl_->db.get());
        return false;
      }
      lines.push_back(detail::ColText(ic_stmt.get(), 0));
    }
    if (lines.size() != 1U || lines[0] != "ok") {
      std::ostringstream oss;
      for (std::size_t i = 0U; i < lines.size(); ++i) {
        if (i > 0U) {
          oss << "; ";
        }
        oss << lines[i];
      }
      detail_out = oss.str();
      return false;
    }
  }

  detail::UniqueSqliteStmt fk_stmt;
  if (!detail::PrepareStmt(impl_->db.get(), "PRAGMA foreign_key_check;", fk_stmt, err)) {
    detail_out = err;
    return false;
  }
  {
    detail::ScopedStmtReset guard(fk_stmt.get());
    const int rc = sqlite3_step(fk_stmt.get());
    if (rc == SQLITE_ROW) {
      detail_out = "foreign_key_check failed on table: " + detail::ColText(fk_stmt.get(), 0);
      return false;
    }
    if (rc != SQLITE_DONE) {
      detail_out =
          std::string("PRAGMA foreign_key_check failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  detail_out = "ok";
  return true;
}

bool SqliteConditionsStoreV3::CheckpointWal(bool truncate, std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  if (impl_->read_only) {
    error_out = "cannot checkpoint read-only store";
    return false;
  }
  if (impl_->is_memory) {
    return true;
  }

  if (truncate) {
    if (!detail::ExecSql(impl_->db.get(), "PRAGMA synchronous=FULL;", error_out)) {
      return false;
    }
  }
  int log_frames = 0;
  int ckpt_frames = 0;
  const int mode = truncate ? SQLITE_CHECKPOINT_TRUNCATE : SQLITE_CHECKPOINT_PASSIVE;
  const int rc =
      sqlite3_wal_checkpoint_v2(impl_->db.get(), "main", mode, &log_frames, &ckpt_frames);
  std::string restore_err;
  if (truncate) {
    (void)detail::ExecSql(impl_->db.get(), "PRAGMA synchronous=NORMAL;", restore_err);
  }
  if (rc != SQLITE_OK) {
    error_out = std::string("sqlite3_wal_checkpoint_v2 failed (rc=") + std::to_string(rc) +
                "): " + sqlite3_errmsg(impl_->db.get());
    return false;
  }
  if (truncate && (log_frames != 0 || ckpt_frames != 0)) {
    error_out = "wal_checkpoint(TRUNCATE) incomplete: remaining frames=" +
                std::to_string(log_frames) + ", ckpt=" + std::to_string(ckpt_frames);
    return false;
  }
  if (!restore_err.empty()) {
    error_out = restore_err;
    return false;
  }
  return true;
}

bool SqliteConditionsStoreV3::BackupToFile(const std::string& dest_db_path,
                                          std::string& error_out) const {
  error_out.clear();
  if (dest_db_path.empty() || dest_db_path == ":memory:") {
    error_out = "BackupToFile requires a valid filesystem path";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  if (!detail::EnsureDirectoryRecursive(detail::ParentDirectory(dest_db_path), error_out)) {
    return false;
  }
  const std::string tmp_path =
      dest_db_path + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." +
      std::to_string(detail::NextTempSeq());
  ScopedTempFileCleanup tmp_guard(tmp_path);

  {
    sqlite3* raw_dest = nullptr;
    const int open_rc = sqlite3_open_v2(
        tmp_path.c_str(), &raw_dest, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    detail::UniqueSqliteDb dest_db(raw_dest);
    if (open_rc != SQLITE_OK || !dest_db) {
      error_out = std::string("sqlite3_open_v2(backup dest) failed: ") +
                  (raw_dest != nullptr ? sqlite3_errmsg(raw_dest) : sqlite3_errstr(open_rc));
      return false;
    }

    sqlite3_backup* bak = sqlite3_backup_init(dest_db.get(), "main", impl_->db.get(), "main");
    if (bak == nullptr) {
      error_out = std::string("sqlite3_backup_init failed: ") + sqlite3_errmsg(dest_db.get());
      return false;
    }
    const int step_rc = sqlite3_backup_step(bak, -1);
    const int fin_rc = sqlite3_backup_finish(bak);
    if (step_rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
      error_out = std::string("sqlite3_backup failed: ") + sqlite3_errstr(fin_rc);
      return false;
    }

    std::string jmode;
    if (!detail::QueryTextPragma(dest_db.get(), "PRAGMA journal_mode=DELETE;", jmode, error_out)) {
      return false;
    }
    if (jmode != "delete" && jmode != "DELETE") {
      error_out = "BackupToFile failed to switch dest journal_mode=DELETE, got: " + jmode;
      return false;
    }
    if (!detail::ExecSql(dest_db.get(), "PRAGMA synchronous=FULL;", error_out)) {
      return false;
    }
    std::string ic;
    if (!detail::QueryTextPragma(dest_db.get(), "PRAGMA integrity_check;", ic, error_out)) {
      return false;
    }
    if (ic != "ok") {
      error_out = "BackupToFile integrity_check failed: " + ic;
      return false;
    }
  }

  if (!detail::FsyncFileAndParent(tmp_path, error_out)) {
    return false;
  }
  if (::rename(tmp_path.c_str(), dest_db_path.c_str()) != 0) {
    error_out = "rename(" + tmp_path + " -> " + dest_db_path + ") failed: " + std::strerror(errno);
    return false;
  }
  tmp_guard.Release();
  return detail::FsyncFileAndParent(dest_db_path, error_out);
}

bool SqliteConditionsStoreV3::ExportZstdBundle(
    std::vector<std::uint8_t>& zstd_bytes_out,
    std::string& error_out,
    const std::optional<BundleMetaRecord>& bundle_meta) const {
  error_out.clear();
  zstd_bytes_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  detail::UniqueSqliteDb mem_db;
  if (!impl_->BackupToMemoryUnlocked(mem_db, error_out)) {
    return false;
  }

  if (bundle_meta.has_value()) {
    if (!detail::ExecSql(
            mem_db.get(),
            "UPDATE cond_station_meta SET deployment_tier = 'portable_bundle' "
            "WHERE singleton_id = 1;",
            error_out)) {
      return false;
    }
    detail::UniqueSqliteStmt stmt;
    if (!detail::PrepareStmt(
            mem_db.get(),
            "INSERT OR REPLACE INTO cond_bundle_meta "
            "(singleton_id, bundle_seq, target_station_id, expected_channel_map_sha256, "
            "expected_geometry_sha256, activation_policy, created_utc_ns, expires_utc_ns, "
            "key_id, signature_envelope) "
            "VALUES (1, ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
            stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(stmt.get());
    const std::int64_t created_ns = (bundle_meta->created_utc_ns > 0)
                                        ? bundle_meta->created_utc_ns
                                        : detail::NowUtcNs();
    if (sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(bundle_meta->bundle_seq)) !=
            SQLITE_OK ||
        !detail::BindText(stmt.get(), 2, bundle_meta->target_station_id) ||
        !detail::BindText(stmt.get(), 3, bundle_meta->expected_channel_map_sha256) ||
        !detail::BindText(stmt.get(), 4, bundle_meta->expected_geometry_sha256) ||
        !detail::BindText(stmt.get(), 5, bundle_meta->activation_policy) ||
        sqlite3_bind_int64(stmt.get(), 6, static_cast<sqlite3_int64>(created_ns)) != SQLITE_OK ||
        !detail::BindOptionalInt64(stmt.get(), 7, bundle_meta->expires_utc_ns) ||
        !detail::BindText(stmt.get(), 8, bundle_meta->key_id) ||
        !detail::BindText(stmt.get(), 9, bundle_meta->signature_envelope)) {
      error_out = "failed binding cond_bundle_meta";
      return false;
    }
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
      error_out = std::string("cond_bundle_meta insert failed: ") + sqlite3_errmsg(mem_db.get());
      return false;
    }
  }

  sqlite3_int64 ser_sz = 0;
  unsigned char* ser_ptr = sqlite3_serialize(mem_db.get(), "main", &ser_sz, 0);
  if (ser_ptr == nullptr || ser_sz < 100) {
    if (ser_ptr != nullptr) {
      sqlite3_free(ser_ptr);
    }
    error_out = "sqlite3_serialize failed on :memory: bundle image";
    return false;
  }
  std::vector<unsigned char> raw(ser_ptr, ser_ptr + static_cast<std::size_t>(ser_sz));
  sqlite3_free(ser_ptr);

  // Force clean rollback-mode (journal_mode=DELETE) header bytes [18..19] = 1,1 so
  // OpenInMemoryFromZstd (`sqlite3_deserialize`) and read-only mounts open cleanly.
  raw[18] = 1U;
  raw[19] = 1U;

  return detail::CompressZstd(raw.data(), raw.size(), zstd_bytes_out, error_out, 3);
}

bool SqliteConditionsStoreV3::ExportZstdBundleToFile(
    const std::string& dest_zst_path,
    std::string& error_out,
    const std::optional<BundleMetaRecord>& bundle_meta) const {
  if (dest_zst_path.empty()) {
    error_out = "ExportZstdBundleToFile requires non-empty path";
    return false;
  }
  std::vector<std::uint8_t> zst;
  if (!ExportZstdBundle(zst, error_out, bundle_meta)) {
    return false;
  }
  return detail::AtomicWriteFile(dest_zst_path, zst.data(), zst.size(), error_out);
}

bool SqliteConditionsStoreV3::AttachAndMergeBundle(const std::string& bundle_db_path,
                                                    std::string& error_out,
                                                    bool ignore_anti_rollback) {
  error_out.clear();
  if (bundle_db_path.empty()) {
    error_out = "AttachAndMergeBundle requires non-empty bundle_db_path";
    return false;
  }
  struct stat st {};
  if (::stat(bundle_db_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    error_out = "bundle db file not found: " + bundle_db_path;
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  if (impl_->read_only) {
    error_out = "cannot merge bundle into read-only store";
    return false;
  }
  if (sqlite3_get_autocommit(impl_->db.get()) == 0) {
    error_out = "AttachAndMergeBundle cannot be called inside an existing transaction";
    return false;
  }

  ScopedDetachBdl detach_guard(impl_->db.get());
  {
    detail::UniqueSqliteStmt attach_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(), "ATTACH DATABASE ?1 AS bdl;", attach_stmt, error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(attach_stmt.get());
    if (!detail::BindText(attach_stmt.get(), 1, bundle_db_path) ||
        sqlite3_step(attach_stmt.get()) != SQLITE_DONE) {
      error_out = std::string("ATTACH DATABASE failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
    detach_guard.MarkAttached();
  }

  std::int64_t bdl_app_id = 0;
  if (!detail::QueryInt64Pragma(impl_->db.get(), "PRAGMA bdl.application_id;", bdl_app_id, error_out)) {
    return false;
  }
  if (static_cast<std::uint32_t>(bdl_app_id) != kConditionsDbMagicAppId) {
    error_out = "bundle application_id mismatch (expected 0x4D434E33)";
    return false;
  }
  std::int64_t bdl_ver = 0;
  if (!detail::QueryInt64Pragma(impl_->db.get(), "PRAGMA bdl.user_version;", bdl_ver, error_out)) {
    return false;
  }
  if (bdl_ver != 3) {
    error_out = "bundle user_version mismatch (expected 3)";
    return false;
  }

  // Round 12 P1-1 preflight: validate station identity, anti-rollback, expiry, and expected SHAs.
  {
    std::string main_station_id;
    std::uint64_t main_last_applied_seq = 0U;
    {
      detail::UniqueSqliteStmt st;
      if (!detail::PrepareStmt(
              impl_->db.get(),
              "SELECT station_id, last_applied_bundle_seq FROM main.cond_station_meta "
              "WHERE singleton_id = 1;",
              st,
              error_out)) {
        return false;
      }
      if (sqlite3_step(st.get()) == SQLITE_ROW) {
        main_station_id = detail::ColText(st.get(), 0);
        main_last_applied_seq = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 1));
      }
    }

    std::string bdl_station_id;
    {
      detail::UniqueSqliteStmt st;
      if (!detail::PrepareStmt(
              impl_->db.get(),
              "SELECT station_id FROM bdl.cond_station_meta WHERE singleton_id = 1;",
              st,
              error_out)) {
        return false;
      }
      if (sqlite3_step(st.get()) == SQLITE_ROW) {
        bdl_station_id = detail::ColText(st.get(), 0);
      }
    }

    bool has_bundle_meta = false;
    std::uint64_t bdl_seq = 0U;
    std::string target_station_id;
    std::string exp_ch_sha;
    std::string exp_geo_sha;
    std::optional<std::int64_t> expires_utc_ns;
    {
      detail::UniqueSqliteStmt st;
      if (!detail::PrepareStmt(
              impl_->db.get(),
              "SELECT bundle_seq, target_station_id, expected_channel_map_sha256, "
              "expected_geometry_sha256, expires_utc_ns "
              "FROM bdl.cond_bundle_meta WHERE singleton_id = 1;",
              st,
              error_out)) {
        return false;
      }
      const int rc = sqlite3_step(st.get());
      if (rc == SQLITE_ROW) {
        has_bundle_meta = true;
        bdl_seq = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 0));
        target_station_id = detail::ColText(st.get(), 1);
        exp_ch_sha = detail::ColText(st.get(), 2);
        exp_geo_sha = detail::ColText(st.get(), 3);
        expires_utc_ns = detail::ColOptionalInt64(st.get(), 4);
      } else if (rc != SQLITE_DONE) {
        error_out = std::string("bundle metadata preflight query failed: ") +
                    sqlite3_errmsg(impl_->db.get());
        return false;
      }
    }

    if (has_bundle_meta) {
      if (!target_station_id.empty() && !main_station_id.empty() &&
          target_station_id != main_station_id) {
        error_out = "bundle target_station_id mismatch: expected '" + main_station_id +
                    "', got '" + target_station_id + "'";
        return false;
      }
      if (!ignore_anti_rollback && bdl_seq <= main_last_applied_seq) {
        error_out = "anti-rollback rejected bundle_seq=" + std::to_string(bdl_seq) +
                    " <= last_applied_bundle_seq=" + std::to_string(main_last_applied_seq);
        return false;
      }
      if (expires_utc_ns.has_value() && *expires_utc_ns > 0 &&
          detail::NowUtcNs() > *expires_utc_ns) {
        error_out = "bundle expired at expires_utc_ns=" + std::to_string(*expires_utc_ns);
        return false;
      }
      auto current_main_online_sha = [&](const char* ctype, std::string& sha_out) -> bool {
        sha_out.clear();
        detail::UniqueSqliteStmt st;
        if (!detail::PrepareStmt(
                impl_->db.get(),
                "SELECT payload_sha256 FROM main.cond_validity_windows "
                "WHERE condition_type = ?1 AND timeline = 'online' AND is_revert_to_parent = 0 "
                "ORDER BY valid_from_ns DESC, logical_seq DESC LIMIT 1;",
                st,
                error_out)) {
          return false;
        }
        if (!detail::BindText(st.get(), 1, ctype)) {
          return false;
        }
        if (sqlite3_step(st.get()) == SQLITE_ROW) {
          sha_out = detail::ColText(st.get(), 0);
        }
        return true;
      };
      if (!exp_ch_sha.empty()) {
        std::string cur_ch_sha;
        if (!current_main_online_sha("planar.channel_map", cur_ch_sha)) return false;
        if (cur_ch_sha != exp_ch_sha) {
          error_out = "bundle expected_channel_map_sha256 mismatch: expected '" + exp_ch_sha +
                      "', main='" + cur_ch_sha + "'";
          return false;
        }
      }
      if (!exp_geo_sha.empty()) {
        std::string cur_geo_sha;
        if (!current_main_online_sha("planar.geometry", cur_geo_sha)) return false;
        if (cur_geo_sha != exp_geo_sha) {
          error_out = "bundle expected_geometry_sha256 mismatch: expected '" + exp_geo_sha +
                      "', main='" + cur_geo_sha + "'";
          return false;
        }
      }
    }
    if (!ignore_anti_rollback && !has_bundle_meta) {
      error_out = "anti-rollback rejected bundle missing cond_bundle_meta against "
                  "last_applied_bundle_seq=" +
                  std::to_string(main_last_applied_seq);
      return false;
    }
    if (!has_bundle_meta || target_station_id.empty()) {
      if (!bdl_station_id.empty() && !main_station_id.empty() &&
          bdl_station_id != main_station_id) {
        error_out = "bundle station_id mismatch: expected '" + main_station_id +
                    "', got '" + bdl_station_id + "'";
        return false;
      }
    }
  }

  // CS-08 preflight: reject any bundle payload whose payload_format violates its type's payload_encoding.
  {
    detail::UniqueSqliteStmt chk_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT p.condition_type, p.payload_format, "
            "  COALESCE("
            "    (SELECT mt.payload_encoding FROM main.cond_types mt WHERE mt.condition_type = p.condition_type), "
            "    (SELECT bt.payload_encoding FROM bdl.cond_types bt WHERE bt.condition_type = p.condition_type)"
            "  ) AS enc "
            "FROM bdl.cond_payloads p "
            "WHERE ("
            "  (enc = 'arrow_table' AND p.payload_format != 'arrow.zst') OR "
            "  (enc = 'json_tree' AND p.payload_format NOT IN ('json', 'json.zst')) OR "
            "  enc IS NULL OR length(p.payload_blob) != p.stored_byte_size OR p.stored_byte_size <= 0"
            ") LIMIT 1;",
            chk_stmt,
            error_out)) {
      return false;
    }
    const int chk_rc = sqlite3_step(chk_stmt.get());
    if (chk_rc == SQLITE_ROW) {
      error_out = "bundle contains incompatible or corrupt payload_format '" +
                  detail::ColText(chk_stmt.get(), 1) + "' for condition_type '" +
                  detail::ColText(chk_stmt.get(), 0) + "' (encoding='" +
                  detail::ColText(chk_stmt.get(), 2) + "')";
      return false;
    }
    if (chk_rc != SQLITE_DONE) {
      error_out = std::string("bundle payload preflight check failed: ") +
                  sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  // Round 7 P1-1 preflight: decode every payload in bdl.cond_payloads and verify its canonical
  // [params] SHA-256 matches the declared sha256 before opening the write transaction.
  {
    detail::UniqueSqliteStmt pay_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT sha256, condition_type, payload_format, schema_id, uncompressed_byte_size, "
            "meta_json, payload_blob "
            "FROM bdl.cond_payloads;",
            pay_stmt,
            error_out)) {
      return false;
    }
    while (true) {
      const int rc = sqlite3_step(pay_stmt.get());
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        error_out = std::string("bundle payload verification query failed: ") +
                    sqlite3_errmsg(impl_->db.get());
        return false;
      }
      const std::string row_sha = detail::ColText(pay_stmt.get(), 0);
      const std::string ctype = detail::ColText(pay_stmt.get(), 1);
      const std::string fmt_str = detail::ColText(pay_stmt.get(), 2);
      const std::string schema_id = detail::ColText(pay_stmt.get(), 3);
      const std::int64_t uncomp_sz = static_cast<std::int64_t>(sqlite3_column_int64(pay_stmt.get(), 4));
      const std::string meta_json = detail::ColText(pay_stmt.get(), 5);
      const void* blob_ptr = sqlite3_column_blob(pay_stmt.get(), 6);
      const int blob_len = sqlite3_column_bytes(pay_stmt.get(), 6);
      const std::string_view blob_view(
          (blob_ptr != nullptr && blob_len > 0) ? static_cast<const char*>(blob_ptr) : "",
          static_cast<std::size_t>(std::max(0, blob_len)));

      if (uncomp_sz <= 0) {
        error_out = "bundle payload has invalid uncompressed_byte_size for sha256=" + row_sha;
        return false;
      }
      PayloadFormat fmt = PayloadFormat::kJsonZst;
      if (!ParsePayloadFormat(fmt_str, fmt)) {
        error_out = "bundle payload has invalid payload_format '" + fmt_str + "'";
        return false;
      }
      ConditionDocument decoded_doc;
      std::string dec_err;
      if (!DecodeDbPayload(ctype, schema_id, fmt, blob_view, meta_json, "{}",
                           decoded_doc, dec_err)) {
        error_out = "bundle payload corrupt for '" + ctype + "' (sha256=" + row_sha + "): " +
                    dec_err;
        return false;
      }
      std::string computed_sha;
      if (!decoded_doc.ComputeParamsCanonicalSha256(computed_sha, dec_err)) {
        error_out = "bundle payload canonical sha256 failed for '" + ctype + "': " + dec_err;
        return false;
      }
      if (computed_sha != row_sha) {
        error_out = "bundle payload sha256 mismatch for '" + ctype + "': declared=" + row_sha +
                    ", computed=" + computed_sha;
        return false;
      }
    }
  }

  {
    ScopedSqliteTransaction txn(impl_->db.get());
    if (!txn.BeginImmediate(error_out)) {
      return false;
    }

    static constexpr std::string_view kMergeSql = R"sql(
      INSERT OR IGNORE INTO main.cond_types
        (condition_type, lifecycle_class, upgrade_class, payload_encoding, latest_schema_id,
         interp_semantics, default_max_interp_gap_ns, recommended_max_age_s,
         epoch_dependencies_json, plugin_origin, registered_utc_ns)
      SELECT condition_type, lifecycle_class, upgrade_class, payload_encoding, latest_schema_id,
             interp_semantics, default_max_interp_gap_ns, recommended_max_age_s,
             epoch_dependencies_json, plugin_origin, registered_utc_ns
      FROM bdl.cond_types;

      INSERT OR IGNORE INTO main.cond_type_schemas
        (condition_type, schema_id, schema_json, registered_utc_ns)
      SELECT condition_type, schema_id, schema_json, registered_utc_ns
      FROM bdl.cond_type_schemas;

      INSERT OR IGNORE INTO main.cond_payloads
        (sha256, condition_type, payload_format, schema_id, pedigree,
         uncompressed_byte_size, stored_byte_size, meta_json, created_utc_ns, payload_blob)
      SELECT sha256, condition_type, payload_format, schema_id, pedigree,
             uncompressed_byte_size, stored_byte_size, meta_json, created_utc_ns, payload_blob
      FROM bdl.cond_payloads;

      INSERT OR IGNORE INTO main.cond_boot_sessions
        (origin_db_uuid, boot_session_seq, kernel_boot_id, writer_role, opened_utc_ns,
         opened_mono_ns, session_base_utc_ns, initial_clock_quality)
      SELECT origin_db_uuid, boot_session_seq, kernel_boot_id, writer_role, opened_utc_ns,
             opened_mono_ns, session_base_utc_ns, initial_clock_quality
      FROM bdl.cond_boot_sessions;

      INSERT OR IGNORE INTO main.cond_clock_anchors
        (origin_db_uuid, anchor_seq, boot_session_seq, mono_ns, true_utc_ns,
         clock_quality, recorded_at_mono_ns)
      SELECT origin_db_uuid, anchor_seq, boot_session_seq, mono_ns, true_utc_ns,
             clock_quality, recorded_at_mono_ns
      FROM bdl.cond_clock_anchors;

      INSERT OR IGNORE INTO main.cond_timelines
        (condition_type, timeline, parent_timeline, timeline_policy, description, created_utc_ns)
      SELECT condition_type, timeline, parent_timeline, timeline_policy, description, created_utc_ns
      FROM bdl.cond_timelines
      ORDER BY CASE WHEN parent_timeline IS NULL THEN 0 ELSE 1 END;

      INSERT OR IGNORE INTO main.cond_promotions
        (promotion_id, origin_db_uuid, target_timeline, source_kind, source_bundle_sha256,
         qc_evidence_sha256, quality_grade, author, reason, committed_utc_ns)
      SELECT promotion_id, origin_db_uuid, target_timeline, source_kind, source_bundle_sha256,
             qc_evidence_sha256, quality_grade, author, reason, committed_utc_ns
      FROM bdl.cond_promotions;

      INSERT OR IGNORE INTO main.cond_validity_windows
        (origin_db_uuid, origin_seq, logical_seq, condition_type, timeline,
         valid_from_ns, valid_to_ns, is_epoch_promotion, is_revert_to_parent, epoch_id,
         payload_sha256, promotion_id, boot_session_seq, observed_mono_ns,
         clock_quality, committed_utc_ns, source_run_id, campaign_id, author, calibration_json)
      SELECT origin_db_uuid, origin_seq, logical_seq, condition_type, timeline,
             valid_from_ns, valid_to_ns, is_epoch_promotion, is_revert_to_parent, epoch_id,
             payload_sha256, promotion_id, boot_session_seq, observed_mono_ns,
             clock_quality, committed_utc_ns, source_run_id, campaign_id, author, calibration_json
      FROM bdl.cond_validity_windows
      ORDER BY commit_seq ASC;

      -- Insert new cond_sets initially unlocked so members/cuts triggers do not fire prematurely.
      INSERT OR IGNORE INTO main.cond_sets
        (condition_set, locked, description, created_utc_ns, author)
      SELECT condition_set, 0, description, created_utc_ns, author
      FROM bdl.cond_sets;

      INSERT OR IGNORE INTO main.cond_set_members (condition_set, condition_type, timeline)
      SELECT m.condition_set, m.condition_type, m.timeline
      FROM bdl.cond_set_members m
      WHERE NOT EXISTS (
        SELECT 1 FROM main.cond_sets s WHERE s.condition_set = m.condition_set AND s.locked = 1
      );

      INSERT OR IGNORE INTO main.cond_set_cuts (condition_set, origin_db_uuid, max_origin_seq)
      SELECT c.condition_set, c.origin_db_uuid, c.max_origin_seq
      FROM bdl.cond_set_cuts c
      WHERE NOT EXISTS (
        SELECT 1 FROM main.cond_sets s WHERE s.condition_set = c.condition_set AND s.locked = 1
      );

      UPDATE main.cond_sets
      SET locked = 1
      WHERE locked = 0
        AND condition_set IN (SELECT condition_set FROM bdl.cond_sets WHERE locked = 1)
        AND EXISTS (SELECT 1 FROM main.cond_set_members m WHERE m.condition_set = main.cond_sets.condition_set);

      UPDATE main.cond_station_meta
      SET last_applied_bundle_seq = MAX(
        last_applied_bundle_seq,
        COALESCE((SELECT MAX(bundle_seq) FROM bdl.cond_bundle_meta), 0)
      )
      WHERE singleton_id = 1;
    )sql";

    if (!detail::ExecSql(impl_->db.get(), kMergeSql, error_out)) {
      return false;
    }
    if (!txn.Commit(error_out)) {
      return false;
    }
  }

  return detach_guard.DetachNow(error_out);
}

bool SqliteConditionsStoreV3::AttachAndMergeBundleZstd(std::string_view zstd_bytes,
                                                        std::string& error_out,
                                                        bool ignore_anti_rollback) {
  error_out.clear();
  std::vector<unsigned char> raw;
  if (!detail::DecompressZstdBounded(zstd_bytes, kMaxBundleDecompressedBytes, raw, error_out)) {
    return false;
  }
  if (raw.size() < 100U || std::memcmp(raw.data(), "SQLite format 3\0", 16U) != 0) {
    error_out = "decompressed bundle is not a valid SQLite 3 image";
    return false;
  }

  std::string base_dir = "/tmp";
  if (!impl_->is_memory && !impl_->db_path.empty()) {
    base_dir = detail::ParentDirectory(impl_->db_path);
  }
  const std::string tmp_path =
      base_dir + "/.cond_merge_" + std::to_string(static_cast<long>(::getpid())) + "_" +
      std::to_string(detail::NextTempSeq()) + ".db";
  ScopedTempFileCleanup tmp_guard(tmp_path);
  if (!detail::AtomicWriteFile(tmp_path, raw.data(), raw.size(), error_out)) {
    return false;
  }
  return AttachAndMergeBundle(tmp_path, error_out, ignore_anti_rollback);
}

bool SqliteConditionsStoreV3::EnsureTypeRegistered(const ConditionTypeTraits& traits,
                                                 std::string_view schema_json,
                                                 std::int64_t now_utc_ns,
                                                 std::string& error_out) {
  error_out.clear();
  if (traits.condition_type.size() < 3U || traits.schema_version.empty()) {
    error_out = "invalid ConditionTypeTraits condition_type or schema_version";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  const std::string type_prefix = traits.condition_type + ".";
  const std::string canonical_schema_id =
      (traits.schema_version.rfind(type_prefix, 0U) == 0U)
          ? traits.schema_version
          : (type_prefix + traits.schema_version);

  const std::string deps_json = nlohmann::json(traits.epoch_dependencies).dump();
  const std::int64_t reg_ns = (now_utc_ns >= 0) ? now_utc_ns : detail::NowUtcNs();

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  {
    detail::UniqueSqliteStmt stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_types "
            "(condition_type, lifecycle_class, upgrade_class, payload_encoding, latest_schema_id, "
            "interp_semantics, default_max_interp_gap_ns, recommended_max_age_s, "
            "epoch_dependencies_json, plugin_origin, registered_utc_ns) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, 'builtin', ?10) "
            "ON CONFLICT(condition_type) DO UPDATE SET "
            "lifecycle_class = excluded.lifecycle_class, "
            "upgrade_class = excluded.upgrade_class, "
            "payload_encoding = excluded.payload_encoding, "
            "latest_schema_id = excluded.latest_schema_id, "
            "interp_semantics = excluded.interp_semantics, "
            "default_max_interp_gap_ns = excluded.default_max_interp_gap_ns, "
            "recommended_max_age_s = excluded.recommended_max_age_s, "
            "epoch_dependencies_json = excluded.epoch_dependencies_json;",
            stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(stmt.get());
    if (!detail::BindText(stmt.get(), 1, traits.condition_type) ||
        !detail::BindText(stmt.get(), 2, ToString(traits.lifecycle_class)) ||
        !detail::BindText(stmt.get(), 3, ToString(traits.upgrade_class)) ||
        !detail::BindText(stmt.get(), 4, ToString(traits.repr_kind)) ||
        !detail::BindText(stmt.get(), 5, canonical_schema_id) ||
        !detail::BindText(stmt.get(), 6, ToString(traits.interp_semantics)) ||
        sqlite3_bind_int64(
            stmt.get(), 7, static_cast<sqlite3_int64>(traits.default_max_interp_gap_ns)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(
            stmt.get(), 8, static_cast<sqlite3_int64>(traits.recommended_max_age_s)) !=
            SQLITE_OK ||
        !detail::BindText(stmt.get(), 9, deps_json) ||
        sqlite3_bind_int64(stmt.get(), 10, static_cast<sqlite3_int64>(reg_ns)) != SQLITE_OK) {
      error_out = "failed binding EnsureTypeRegistered cond_types";
      return false;
    }
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
      error_out = std::string("cond_types upsert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  {
    detail::UniqueSqliteStmt s_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT OR IGNORE INTO cond_type_schemas "
            "(condition_type, schema_id, schema_json, registered_utc_ns) "
            "VALUES (?1, ?2, ?3, ?4);",
            s_stmt,
            error_out)) {
      return false;
    }
    const std::string_view effective_schema =
        schema_json.empty() ? std::string_view(traits.schema_json) : schema_json;
    auto insert_schema_row = [&](std::string_view sid) -> bool {
      detail::ScopedStmtReset guard(s_stmt.get());
      if (!detail::BindText(s_stmt.get(), 1, traits.condition_type) ||
          !detail::BindText(s_stmt.get(), 2, sid) ||
          !detail::BindText(s_stmt.get(), 3, effective_schema) ||
          sqlite3_bind_int64(s_stmt.get(), 4, static_cast<sqlite3_int64>(reg_ns)) != SQLITE_OK) {
        error_out = "failed binding cond_type_schemas";
        return false;
      }
      if (sqlite3_step(s_stmt.get()) != SQLITE_DONE) {
        error_out =
            std::string("cond_type_schemas insert failed: ") + sqlite3_errmsg(impl_->db.get());
        return false;
      }
      return true;
    };
    if (!insert_schema_row(canonical_schema_id)) {
      return false;
    }
    if (traits.schema_version != canonical_schema_id &&
        !insert_schema_row(traits.schema_version)) {
      return false;
    }
  }

  return txn.Commit(error_out);
}

bool SqliteConditionsStoreV3::EnsureTimeline(const TimelineRecord& timeline,
                                           std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }
  return impl_->EnsureTimelineUnlocked(timeline, error_out);
}

bool SqliteConditionsStoreV3::UpsertConditionSet(const ConditionSetRecord& cs,
                                               bool lock_now,
                                               std::string& error_out) {
  error_out.clear();
  if (cs.condition_set.empty()) {
    error_out = "condition_set name must be non-empty";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  {
    detail::UniqueSqliteStmt chk;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT locked FROM cond_sets WHERE condition_set = ?1;",
            chk,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(chk.get());
    if (!detail::BindText(chk.get(), 1, cs.condition_set)) {
      error_out = "failed binding condition_set";
      return false;
    }
    if (sqlite3_step(chk.get()) == SQLITE_ROW && sqlite3_column_int(chk.get(), 0) != 0) {
      error_out = "locked cond_sets entry is immutable: " + cs.condition_set;
      return false;
    }
  }

  {
    detail::UniqueSqliteStmt ins;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_sets (condition_set, locked, description, created_utc_ns, author) "
            "VALUES (?1, 0, ?2, ?3, ?4) "
            "ON CONFLICT(condition_set) DO UPDATE SET "
            "description = excluded.description, author = excluded.author;",
            ins,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ins.get());
    const std::int64_t created_ns =
        (cs.created_utc_ns > 0) ? cs.created_utc_ns : detail::NowUtcNs();
    if (!detail::BindText(ins.get(), 1, cs.condition_set) ||
        !detail::BindText(ins.get(), 2, cs.description) ||
        sqlite3_bind_int64(ins.get(), 3, static_cast<sqlite3_int64>(created_ns)) != SQLITE_OK ||
        !detail::BindText(ins.get(), 4, cs.author)) {
      error_out = "failed binding cond_sets upsert";
      return false;
    }
    if (sqlite3_step(ins.get()) != SQLITE_DONE) {
      error_out = std::string("cond_sets upsert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  {
    detail::UniqueSqliteStmt del_m;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "DELETE FROM cond_set_members WHERE condition_set = ?1;",
            del_m,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(del_m.get());
    if (!detail::BindText(del_m.get(), 1, cs.condition_set) ||
        sqlite3_step(del_m.get()) != SQLITE_DONE) {
      error_out = std::string("cond_set_members clear failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }
  {
    detail::UniqueSqliteStmt ins_m;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_set_members (condition_set, condition_type, timeline) "
            "VALUES (?1, ?2, ?3);",
            ins_m,
            error_out)) {
      return false;
    }
    for (const auto& [ctype, tl] : cs.members) {
      detail::ScopedStmtReset guard(ins_m.get());
      if (!detail::BindText(ins_m.get(), 1, cs.condition_set) ||
          !detail::BindText(ins_m.get(), 2, ctype) ||
          !detail::BindText(ins_m.get(), 3, tl) ||
          sqlite3_step(ins_m.get()) != SQLITE_DONE) {
        error_out =
            std::string("cond_set_members insert failed: ") + sqlite3_errmsg(impl_->db.get());
        return false;
      }
    }
  }

  if (!cs.cuts.empty() || lock_now) {
    detail::UniqueSqliteStmt del_c;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "DELETE FROM cond_set_cuts WHERE condition_set = ?1;",
            del_c,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(del_c.get());
    if (!detail::BindText(del_c.get(), 1, cs.condition_set) ||
        sqlite3_step(del_c.get()) != SQLITE_DONE) {
      error_out = std::string("cond_set_cuts clear failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  if (!cs.cuts.empty()) {
    detail::UniqueSqliteStmt ins_c;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_set_cuts (condition_set, origin_db_uuid, max_origin_seq) "
            "VALUES (?1, ?2, ?3);",
            ins_c,
            error_out)) {
      return false;
    }
    for (const auto& [uuid, seq] : cs.cuts) {
      detail::ScopedStmtReset guard(ins_c.get());
      if (!detail::BindText(ins_c.get(), 1, cs.condition_set) ||
          !detail::BindText(ins_c.get(), 2, uuid) ||
          sqlite3_bind_int64(ins_c.get(), 3, static_cast<sqlite3_int64>(seq)) != SQLITE_OK ||
          sqlite3_step(ins_c.get()) != SQLITE_DONE) {
        error_out = std::string("cond_set_cuts insert failed: ") + sqlite3_errmsg(impl_->db.get());
        return false;
      }
    }
  } else if (lock_now) {
    // Snapshot current vector cut across all origins present in cond_validity_windows.
    detail::UniqueSqliteStmt snap_c;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_set_cuts (condition_set, origin_db_uuid, max_origin_seq) "
            "SELECT ?1, origin_db_uuid, MAX(origin_seq) FROM cond_validity_windows "
            "GROUP BY origin_db_uuid;",
            snap_c,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(snap_c.get());
    if (!detail::BindText(snap_c.get(), 1, cs.condition_set) ||
        sqlite3_step(snap_c.get()) != SQLITE_DONE) {
      error_out = std::string("cond_set_cuts snapshot failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  if (lock_now) {
    detail::UniqueSqliteStmt lock_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "UPDATE cond_sets SET locked = 1 WHERE condition_set = ?1;",
            lock_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(lock_stmt.get());
    if (!detail::BindText(lock_stmt.get(), 1, cs.condition_set) ||
        sqlite3_step(lock_stmt.get()) != SQLITE_DONE) {
      error_out = std::string("locking condition_set failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  return txn.Commit(error_out);
}

bool SqliteConditionsStoreV3::PutPayload(const ConditionDocument& doc,
                                         PayloadFormat format,
                                         std::int64_t now_utc_ns,
                                         std::string& sha256_out,
                                         std::string& error_out) {
  error_out.clear();
  sha256_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return impl_->PutPayloadUnlocked(doc, format, now_utc_ns, sha256_out, error_out);
}

bool SqliteConditionsStoreV3::OpenBootSession(const std::string& kernel_boot_id,
                                              const std::string& writer_role,
                                              std::int64_t opened_utc_ns,
                                              std::int64_t opened_mono_ns,
                                              ClockQuality initial_clock_quality,
                                              BootSessionRecord& session_out,
                                              std::string& error_out) {
  error_out.clear();
  session_out = BootSessionRecord{};
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  std::uint64_t next_seq = 1U;
  {
    detail::UniqueSqliteStmt seq_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT COALESCE(MAX(boot_session_seq), 0) + 1 "
            "FROM cond_boot_sessions WHERE origin_db_uuid = ?1;",
            seq_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(seq_stmt.get());
    if (!detail::BindText(seq_stmt.get(), 1, impl_->origin_db_uuid) ||
        sqlite3_step(seq_stmt.get()) != SQLITE_ROW) {
      error_out = "failed querying boot_session_seq";
      return false;
    }
    next_seq = static_cast<std::uint64_t>(sqlite3_column_int64(seq_stmt.get(), 0));
  }

  std::int64_t session_base_utc_ns = opened_utc_ns;
  {
    detail::UniqueSqliteStmt max_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT MAX(valid_from_ns) FROM cond_validity_windows;",
            max_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(max_stmt.get());
    if (sqlite3_step(max_stmt.get()) == SQLITE_ROW &&
        sqlite3_column_type(max_stmt.get(), 0) != SQLITE_NULL) {
      const std::int64_t global_max_valid_from =
          static_cast<std::int64_t>(sqlite3_column_int64(max_stmt.get(), 0));
      session_base_utc_ns = std::max(opened_utc_ns, global_max_valid_from + kOneSecondNs);
    }
  }

  {
    detail::UniqueSqliteStmt ins;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_boot_sessions "
            "(origin_db_uuid, boot_session_seq, kernel_boot_id, writer_role, "
            "opened_utc_ns, opened_mono_ns, session_base_utc_ns, initial_clock_quality) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);",
            ins,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ins.get());
    if (!detail::BindText(ins.get(), 1, impl_->origin_db_uuid) ||
        sqlite3_bind_int64(ins.get(), 2, static_cast<sqlite3_int64>(next_seq)) != SQLITE_OK ||
        !detail::BindText(ins.get(), 3, kernel_boot_id) ||
        !detail::BindText(ins.get(), 4, writer_role) ||
        sqlite3_bind_int64(ins.get(), 5, static_cast<sqlite3_int64>(opened_utc_ns)) != SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 6, static_cast<sqlite3_int64>(opened_mono_ns)) != SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 7, static_cast<sqlite3_int64>(session_base_utc_ns)) !=
            SQLITE_OK ||
        !detail::BindText(ins.get(), 8, ToString(initial_clock_quality))) {
      error_out = "failed binding OpenBootSession insert";
      return false;
    }
    if (sqlite3_step(ins.get()) != SQLITE_DONE) {
      error_out = std::string("OpenBootSession insert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  if (!txn.Commit(error_out)) {
    return false;
  }
  session_out.origin_db_uuid = impl_->origin_db_uuid;
  session_out.boot_session_seq = next_seq;
  session_out.kernel_boot_id = kernel_boot_id;
  session_out.writer_role = writer_role;
  session_out.opened_utc_ns = opened_utc_ns;
  session_out.opened_mono_ns = opened_mono_ns;
  session_out.session_base_utc_ns = session_base_utc_ns;
  session_out.initial_clock_quality = initial_clock_quality;
  return true;
}

bool SqliteConditionsStoreV3::RecordClockAnchor(std::uint64_t boot_session_seq,
                                                std::int64_t mono_ns,
                                                std::int64_t true_utc_ns,
                                                ClockQuality clock_quality,
                                                std::int64_t recorded_at_mono_ns,
                                                ClockAnchorRecord& anchor_out,
                                                std::string& error_out) {
  error_out.clear();
  anchor_out = ClockAnchorRecord{};
  if (clock_quality != ClockQuality::kSyncedGnss && clock_quality != ClockQuality::kSyncedNtp) {
    error_out = "RecordClockAnchor requires clock_quality synced_gnss or synced_ntp";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  std::uint64_t next_anchor_seq = 1U;
  {
    detail::UniqueSqliteStmt seq_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT COALESCE(MAX(anchor_seq), 0) + 1 "
            "FROM cond_clock_anchors WHERE origin_db_uuid = ?1;",
            seq_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(seq_stmt.get());
    if (!detail::BindText(seq_stmt.get(), 1, impl_->origin_db_uuid) ||
        sqlite3_step(seq_stmt.get()) != SQLITE_ROW) {
      error_out = "failed querying anchor_seq";
      return false;
    }
    next_anchor_seq = static_cast<std::uint64_t>(sqlite3_column_int64(seq_stmt.get(), 0));
  }

  {
    detail::UniqueSqliteStmt ins;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_clock_anchors "
            "(origin_db_uuid, anchor_seq, boot_session_seq, mono_ns, true_utc_ns, "
            "clock_quality, recorded_at_mono_ns) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);",
            ins,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ins.get());
    if (!detail::BindText(ins.get(), 1, impl_->origin_db_uuid) ||
        sqlite3_bind_int64(ins.get(), 2, static_cast<sqlite3_int64>(next_anchor_seq)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 3, static_cast<sqlite3_int64>(boot_session_seq)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 4, static_cast<sqlite3_int64>(mono_ns)) != SQLITE_OK ||
        sqlite3_bind_int64(ins.get(), 5, static_cast<sqlite3_int64>(true_utc_ns)) != SQLITE_OK ||
        !detail::BindText(ins.get(), 6, ToString(clock_quality)) ||
        sqlite3_bind_int64(ins.get(), 7, static_cast<sqlite3_int64>(recorded_at_mono_ns)) !=
            SQLITE_OK) {
      error_out = "failed binding RecordClockAnchor insert";
      return false;
    }
    if (sqlite3_step(ins.get()) != SQLITE_DONE) {
      error_out =
          std::string("RecordClockAnchor insert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  if (!txn.Commit(error_out)) {
    return false;
  }
  anchor_out.origin_db_uuid = impl_->origin_db_uuid;
  anchor_out.anchor_seq = next_anchor_seq;
  anchor_out.boot_session_seq = boot_session_seq;
  anchor_out.mono_ns = mono_ns;
  anchor_out.true_utc_ns = true_utc_ns;
  anchor_out.clock_quality = clock_quality;
  anchor_out.recorded_at_mono_ns = recorded_at_mono_ns;
  return true;
}

bool SqliteConditionsStoreV3::AppendStreamWindow(std::string_view condition_type,
                                                 const ConditionDocument& doc,
                                                 std::int64_t valid_from_ns,
                                                 std::uint64_t boot_session_seq,
                                                 std::int64_t observed_mono_ns,
                                                 ClockQuality clock_quality,
                                                 std::uint64_t epoch_id,
                                                 std::string& payload_sha256_out,
                                                 std::uint64_t& origin_seq_out,
                                                 std::string& error_out,
                                                 std::string_view source_run_id) {
  error_out.clear();
  payload_sha256_out.clear();
  origin_seq_out = 0U;
  if (!doc.IsValid()) {
    error_out = "AppendStreamWindow requires valid ConditionDocument";
    return false;
  }
  if (doc.condition_type() != condition_type) {
    error_out = "ConditionDocument condition_type mismatch";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  const PayloadFormat fmt = (doc.repr_kind() == ConditionReprKind::kArrowTable)
                                ? PayloadFormat::kArrowZst
                                : PayloadFormat::kJsonZst;
  if (!impl_->PutPayloadUnlocked(doc, fmt, valid_from_ns, payload_sha256_out, error_out)) {
    return false;
  }

  std::string calib_json;
  if (!doc.ExportCalibrationJsonString(calib_json, error_out)) {
    return false;
  }
  if (calib_json.empty()) {
    calib_json = "{}";
  }

  WindowInsertSpec spec{};
  spec.condition_type = std::string(condition_type);
  spec.timeline = kTimelineOnline;
  spec.valid_from_ns = valid_from_ns;
  spec.valid_to_ns = std::nullopt;
  spec.is_epoch_promotion = false;
  spec.is_revert_to_parent = false;
  spec.epoch_id = epoch_id;
  spec.payload_sha256 = payload_sha256_out;
  if (boot_session_seq >= 1U) {
    spec.boot_session_seq = boot_session_seq;
  }
  spec.observed_mono_ns = observed_mono_ns;
  spec.clock_quality = clock_quality;
  spec.committed_utc_ns = detail::NowUtcNs();
  spec.source_run_id = std::string(source_run_id);
  spec.author = doc.meta().author;
  spec.calibration_json = std::move(calib_json);

  std::uint64_t logical_seq_ignored = 0U;
  if (!impl_->InsertWindowUnlocked(spec, origin_seq_out, logical_seq_ignored, error_out)) {
    return false;
  }
  return txn.Commit(error_out);
}

bool SqliteConditionsStoreV3::InsertWindow(const WindowInsertSpec& spec,
                                           std::uint64_t& origin_seq_out,
                                           std::uint64_t& logical_seq_out,
                                           std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  return impl_->InsertWindowUnlocked(spec, origin_seq_out, logical_seq_out, error_out);
}

bool SqliteConditionsStoreV3::RecordPromotionAndWindows(
    const PromotionRecord& promo,
    const std::vector<WindowInsertSpec>& windows,
    std::string& error_out) {
  error_out.clear();
  if (promo.promotion_id.size() < 16U) {
    error_out = "promotion_id must have length >= 16";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  {
    detail::UniqueSqliteStmt p_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_promotions "
            "(promotion_id, origin_db_uuid, target_timeline, source_kind, "
            "source_bundle_sha256, qc_evidence_sha256, quality_grade, author, reason, "
            "committed_utc_ns) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
            p_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(p_stmt.get());
    const std::string& origin_uuid =
        promo.origin_db_uuid.empty() ? impl_->origin_db_uuid : promo.origin_db_uuid;
    const std::int64_t committed_ns =
        (promo.committed_utc_ns > 0) ? promo.committed_utc_ns : detail::NowUtcNs();
    if (!detail::BindText(p_stmt.get(), 1, promo.promotion_id) ||
        !detail::BindText(p_stmt.get(), 2, origin_uuid) ||
        !detail::BindText(p_stmt.get(), 3, promo.target_timeline) ||
        !detail::BindText(p_stmt.get(), 4, promo.source_kind) ||
        !detail::BindText(p_stmt.get(), 5, promo.source_bundle_sha256) ||
        !detail::BindText(p_stmt.get(), 6, promo.qc_evidence_sha256) ||
        !detail::BindText(p_stmt.get(), 7, promo.quality_grade) ||
        !detail::BindText(p_stmt.get(), 8, promo.author) ||
        !detail::BindText(p_stmt.get(), 9, promo.reason) ||
        sqlite3_bind_int64(p_stmt.get(), 10, static_cast<sqlite3_int64>(committed_ns)) !=
            SQLITE_OK) {
      error_out = "failed binding cond_promotions insert";
      return false;
    }
    if (sqlite3_step(p_stmt.get()) != SQLITE_DONE) {
      error_out = std::string("cond_promotions insert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  for (const auto& w : windows) {
    WindowInsertSpec w_copy = w;
    if (!w_copy.promotion_id.has_value() || w_copy.promotion_id->empty()) {
      w_copy.promotion_id = promo.promotion_id;
    }
    std::uint64_t origin_seq = 0U;
    std::uint64_t logical_seq = 0U;
    if (!impl_->InsertWindowUnlocked(w_copy, origin_seq, logical_seq, error_out)) {
      return false;
    }
  }

  return txn.Commit(error_out);
}

bool SqliteConditionsStoreV3::SynthesizeExtrinsicsWithHistoricalAttitude(
    std::int64_t t_a_ns,
    std::int64_t t_b_ns,
    const StationExtrinsics& raw_extrinsics,
    std::string_view target_timeline,
    std::string_view author,
    std::string_view reason,
    std::string& promotion_id_out,
    std::string& error_out) {
  error_out.clear();
  promotion_id_out.clear();
  if (t_a_ns < 0 || t_b_ns <= t_a_ns) {
    error_out = "SynthesizeExtrinsicsWithHistoricalAttitude requires 0 <= t_a_ns < t_b_ns";
    return false;
  }
  if (target_timeline.empty() || target_timeline == kTimelineOnline) {
    error_out = "target_timeline must be a bounded timeline (e.g. 'reconciled')";
    return false;
  }
  if (raw_extrinsics.site_origin_id.empty() || raw_extrinsics.position_source.empty()) {
    error_out = "raw_extrinsics requires non-empty site_origin_id and position_source";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db || impl_->read_only) {
    error_out = "store is not open for writing";
    return false;
  }

  StationMetaRecord station_meta{};
  if (!impl_->ReadStationMetaUnlocked(station_meta, error_out)) {
    return false;
  }

  ScopedSqliteTransaction txn(impl_->db.get());
  if (!txn.BeginImmediate(error_out)) {
    return false;
  }

  // Ensure target timeline exists for station.extrinsics.
  TimelineRecord tl_rec{};
  tl_rec.condition_type = StationExtrinsics::kTypeId;
  tl_rec.timeline = std::string(target_timeline);
  tl_rec.parent_timeline = kTimelineOnline;
  tl_rec.timeline_policy = "overlay_bounded";
  tl_rec.created_utc_ns = detail::NowUtcNs();
  if (!impl_->EnsureTimelineUnlocked(tl_rec, error_out)) {
    return false;
  }

  // Determine next epoch_id for station.extrinsics.
  std::uint64_t next_epoch_id = 1U;
  {
    detail::UniqueSqliteStmt ep_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "SELECT COALESCE(MAX(epoch_id), 0) + 1 FROM cond_validity_windows "
            "WHERE condition_type = 'station.extrinsics';",
            ep_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(ep_stmt.get());
    if (sqlite3_step(ep_stmt.get()) == SQLITE_ROW) {
      next_epoch_id = static_cast<std::uint64_t>(sqlite3_column_int64(ep_stmt.get(), 0));
    }
  }

  const std::int64_t now_ns = detail::NowUtcNs();
  const std::string promo_seed = station_meta.station_id + ":" + std::to_string(t_a_ns) + ":" +
                                 std::to_string(t_b_ns) + ":" + std::to_string(now_ns) + ":" +
                                 std::to_string(detail::NextTempSeq());
  const std::string promo_sha = muon::edm::ComputeSha256Hex(promo_seed);
  const std::string promo_id = "synth-ext-" + promo_sha.substr(0U, 16U);

  std::vector<WindowInsertSpec> windows;
  std::int64_t cur_t = t_a_ns;
  while (cur_t < t_b_ns) {
    std::optional<EffectiveWindow> att_win;
    if (!detail::ResolveImpl(impl_->db.get(),
                             *impl_->resolver_cache,
                             StationAttitude::kTypeId,
                             kConditionSetLatestReconciled,
                             true,
                             cur_t,
                             att_win,
                             error_out)) {
      return false;
    }

    std::optional<EffectiveWindow> imu_win;
    if (!detail::ResolveImpl(impl_->db.get(),
                             *impl_->resolver_cache,
                             StationImuMount::kTypeId,
                             kConditionSetLatestReconciled,
                             true,
                             cur_t,
                             imu_win,
                             error_out)) {
      return false;
    }

    std::int64_t next_t = t_b_ns;
    if (att_win.has_value()) {
      next_t = std::min(next_t, att_win->to_ns);
    } else {
      std::vector<EffectiveWindow> future_att;
      if (detail::ListWindowsInRangeImpl(impl_->db.get(),
                                         *impl_->resolver_cache,
                                         StationAttitude::kTypeId,
                                         kTimelineOnline,
                                         cur_t,
                                         t_b_ns,
                                         nullptr,
                                         future_att,
                                         error_out)) {
        for (const auto& fw : future_att) {
          if (fw.from_ns > cur_t) {
            next_t = std::min(next_t, fw.from_ns);
          }
        }
      } else {
        return false;
      }
    }
    if (imu_win.has_value()) {
      next_t = std::min(next_t, imu_win->to_ns);
    }
    if (next_t <= cur_t) {
      next_t = t_b_ns;
    }

    std::array<double, 4> q_att{{0.0, 0.0, 0.0, 1.0}};
    bool att_tilt_shifted = false;
    if (att_win.has_value()) {
      ConditionDocument att_doc;
      if (!impl_->LoadDocumentUnlocked(
              att_win->payload_sha256, att_win->calibration_json, att_doc, error_out)) {
        return false;
      }
      std::string att_params_str;
      if (!att_doc.ExportParamsJsonString(att_params_str, error_out)) {
        return false;
      }
      const auto att_json = nlohmann::json::parse(att_params_str, nullptr, false);
      if (att_json.is_object() && att_json.contains("q_xyzw") && att_json["q_xyzw"].is_array() &&
          att_json["q_xyzw"].size() == 4U) {
        for (std::size_t i = 0U; i < 4U; ++i) {
          q_att[i] = att_json["q_xyzw"][i].get<double>();
        }
        q_att = NormalizeQuat(q_att);
      }
      if (att_json.is_object() && att_json.contains("tilt_shifted") &&
          att_json["tilt_shifted"].is_boolean()) {
        att_tilt_shifted = att_json["tilt_shifted"].get<bool>();
      }
    }

    std::array<double, 4> q_imu{{0.0, 0.0, 0.0, 1.0}};
    if (imu_win.has_value()) {
      ConditionDocument imu_doc;
      if (!impl_->LoadDocumentUnlocked(
              imu_win->payload_sha256, imu_win->calibration_json, imu_doc, error_out)) {
        return false;
      }
      std::string imu_params_str;
      if (!imu_doc.ExportParamsJsonString(imu_params_str, error_out)) {
        return false;
      }
      const auto imu_json = nlohmann::json::parse(imu_params_str, nullptr, false);
      if (imu_json.is_object()) {
        if (imu_json.contains("q_xyzw") && imu_json["q_xyzw"].is_array() &&
            imu_json["q_xyzw"].size() == 4U) {
          for (std::size_t i = 0U; i < 4U; ++i) {
            q_imu[i] = imu_json["q_xyzw"][i].get<double>();
          }
          q_imu = NormalizeQuat(q_imu);
        } else if (imu_json.contains("euler_intrinsic_zyx_deg") &&
                   imu_json["euler_intrinsic_zyx_deg"].is_array() &&
                   imu_json["euler_intrinsic_zyx_deg"].size() == 3U) {
          q_imu = EulerIntrinsicZyxDegToQuat(
              imu_json["euler_intrinsic_zyx_deg"][0].get<double>(),
              imu_json["euler_intrinsic_zyx_deg"][1].get<double>(),
              imu_json["euler_intrinsic_zyx_deg"][2].get<double>());
        }
      }
    }

    const std::array<double, 4> q_level_from_det = NormalizeQuat(MulQuat(q_att, q_imu));
    const std::array<double, 4> q_combined =
        NormalizeQuat(MulQuat(NormalizeQuat(raw_extrinsics.q_xyzw), q_level_from_det));

    nlohmann::json params;
    params["parent_frame_id"] =
        raw_extrinsics.parent_frame_id.empty() ? "site_metric" : raw_extrinsics.parent_frame_id;
    params["child_frame_id"] =
        raw_extrinsics.child_frame_id.empty() ? "detector_local" : raw_extrinsics.child_frame_id;
    params["site_origin_id"] = raw_extrinsics.site_origin_id;
    params["position_source"] = raw_extrinsics.position_source;
    params["t_m"] = raw_extrinsics.t_m;
    params["q_xyzw"] = q_combined;
    params["cov_6x6"] = raw_extrinsics.cov_6x6;
    if (raw_extrinsics.ring_no.has_value()) {
      params["ring_no"] = *raw_extrinsics.ring_no;
    }
    if (raw_extrinsics.chainage_m.has_value()) {
      params["chainage_m"] = *raw_extrinsics.chainage_m;
    }
    if (raw_extrinsics.site_origin_wgs84.has_value()) {
      params["site_origin_wgs84"] = {
          {"lat_deg", raw_extrinsics.site_origin_wgs84->lat_deg},
          {"lon_deg", raw_extrinsics.site_origin_wgs84->lon_deg},
          {"height_m", raw_extrinsics.site_origin_wgs84->height_m},
      };
    }

    ConditionMeta meta{};
    meta.author = author.empty() ? "muon" : std::string(author);
    meta.created_utc = FormatUtcNsIsoZ(now_ns);
    meta.detector_model =
        station_meta.detector_serial.empty() ? "muon_station" : station_meta.detector_serial;
    meta.pedigree = "CALIBRATED";
    meta.notes = std::string(reason);

    CalibrationCertificate calib{};
    if (att_win.has_value()) {
      calib.inputs.upstream_conditions[StationAttitude::kTypeId] = att_win->payload_sha256;
    }
    if (imu_win.has_value()) {
      calib.inputs.upstream_conditions[StationImuMount::kTypeId] = imu_win->payload_sha256;
    }
    calib.method.solver = "SynthesizeExtrinsicsWithHistoricalAttitude";
#ifdef MUON_CORE_GIT_SHA
    calib.method.core_git_sha = MUON_CORE_GIT_SHA;
#else
    calib.method.core_git_sha = "v3";
#endif
    calib.method.solver_params_json = nlohmann::json({
        {"t_a_utc", FormatUtcNsIsoZ(t_a_ns)},
        {"t_b_utc", FormatUtcNsIsoZ(t_b_ns)},
        {"slice_from_utc", FormatUtcNsIsoZ(cur_t)},
        {"slice_to_utc", FormatUtcNsIsoZ(next_t)},
    }).dump();
    calib.quality_grade = "PASS";
    calib.diagnostics_json = nlohmann::json({
        {"quality_grade", "PASS"},
        {"attitude_joined", att_win.has_value()},
        {"tilt_shifted", att_tilt_shifted},
    }).dump();

    ConditionDocument ext_doc;
    if (!ConditionDocument::FromJsonTreeString(StationExtrinsics::kTypeId,
                                               "station.extrinsics.v1",
                                               std::move(meta),
                                               calib,
                                               params.dump(),
                                               ext_doc,
                                               error_out)) {
      return false;
    }

    std::string payload_sha;
    if (!impl_->PutPayloadUnlocked(
            ext_doc, PayloadFormat::kJsonZst, cur_t, payload_sha, error_out)) {
      return false;
    }
    std::string calib_json;
    if (!ext_doc.ExportCalibrationJsonString(calib_json, error_out)) {
      return false;
    }
    if (calib_json.empty()) {
      calib_json = "{}";
    }

    // Coalesce adjacent sub-intervals that resolve to the identical synthesized payload and
    // upstream attitude/imu_mount state (e.g. steady-state attitude heartbeats).
    if (!windows.empty() && windows.back().valid_to_ns == cur_t &&
        windows.back().payload_sha256 == payload_sha) {
      const auto prev_att =
          nlohmann::json::parse(windows.back().calibration_json, nullptr, false);
      const auto cur_att = nlohmann::json::parse(calib_json, nullptr, false);
      if (prev_att.is_object() && cur_att.is_object() &&
          prev_att.value("inputs", nlohmann::json::object()) ==
              cur_att.value("inputs", nlohmann::json::object())) {
        windows.back().valid_to_ns = next_t;
        cur_t = next_t;
        continue;
      }
    }

    WindowInsertSpec w{};
    w.condition_type = StationExtrinsics::kTypeId;
    w.timeline = std::string(target_timeline);
    w.valid_from_ns = cur_t;
    w.valid_to_ns = next_t;
    w.is_epoch_promotion = false;
    w.is_revert_to_parent = false;
    w.epoch_id = next_epoch_id++;
    w.payload_sha256 = std::move(payload_sha);
    w.promotion_id = promo_id;
    w.clock_quality = ClockQuality::kOfflineAuthored;
    w.committed_utc_ns = now_ns;
    w.author = std::string(author);
    w.calibration_json = std::move(calib_json);
    windows.push_back(std::move(w));

    cur_t = next_t;
  }

  // Record cond_promotions and all closed windows atomically.
  {
    detail::UniqueSqliteStmt p_stmt;
    if (!detail::PrepareStmt(
            impl_->db.get(),
            "INSERT INTO cond_promotions "
            "(promotion_id, origin_db_uuid, target_timeline, source_kind, "
            "source_bundle_sha256, qc_evidence_sha256, quality_grade, author, reason, "
            "committed_utc_ns) "
            "VALUES (?1, ?2, ?3, 'candidate_overlay', '', '', 'QUALIFIED_PASS', ?4, ?5, ?6);",
            p_stmt,
            error_out)) {
      return false;
    }
    detail::ScopedStmtReset guard(p_stmt.get());
    if (!detail::BindText(p_stmt.get(), 1, promo_id) ||
        !detail::BindText(p_stmt.get(), 2, impl_->origin_db_uuid) ||
        !detail::BindText(p_stmt.get(), 3, target_timeline) ||
        !detail::BindText(p_stmt.get(), 4, author) ||
        !detail::BindText(p_stmt.get(), 5, reason) ||
        sqlite3_bind_int64(p_stmt.get(), 6, static_cast<sqlite3_int64>(now_ns)) != SQLITE_OK) {
      error_out = "failed binding SynthesizeExtrinsics cond_promotions";
      return false;
    }
    if (sqlite3_step(p_stmt.get()) != SQLITE_DONE) {
      error_out = std::string("cond_promotions insert failed: ") + sqlite3_errmsg(impl_->db.get());
      return false;
    }
  }

  for (const auto& w : windows) {
    std::uint64_t oseq = 0U;
    std::uint64_t lseq = 0U;
    if (!impl_->InsertWindowUnlocked(w, oseq, lseq, error_out)) {
      return false;
    }
  }

  if (!txn.Commit(error_out)) {
    return false;
  }
  promotion_id_out = promo_id;
  return true;
}

std::string ResolveConditionsDbFilePath(const std::string& raw_path,
                                        bool for_create_or_write) {
  if (raw_path.empty() || raw_path == ":memory:") {
    return raw_path;
  }
  namespace fs = std::filesystem;
  std::error_code ec;
  const bool trailing_sep = (raw_path.back() == '/' || raw_path.back() == '\\');
  const fs::path p(raw_path);
  if (trailing_sep || fs::is_directory(p, ec)) {
    std::string trimmed = raw_path;
    while (trimmed.size() > 1U && (trimmed.back() == '/' || trimmed.back() == '\\')) {
      trimmed.pop_back();
    }
    const fs::path dir_p(trimmed);
    if (for_create_or_write && !dir_p.empty()) {
      fs::create_directories(dir_p, ec);
    }
    return (dir_p / "conditions.db").string();
  }
  if (for_create_or_write && !p.parent_path().empty()) {
    fs::create_directories(p.parent_path(), ec);
  }
  return p.string();
}

}  // namespace muon::conditions::v3
