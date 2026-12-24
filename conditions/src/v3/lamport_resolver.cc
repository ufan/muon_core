#include "muon/conditions/v3/store.hh"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace muon::conditions::v3 {
namespace detail {

// Forward declarations from sqlite_helpers.cc
struct SqliteStmtDeleter {
  void operator()(sqlite3_stmt* stmt) const noexcept;
};
using UniqueSqliteStmt = std::unique_ptr<sqlite3_stmt, SqliteStmtDeleter>;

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

bool PrepareStmt(sqlite3* db,
                 std::string_view sql,
                 UniqueSqliteStmt& out,
                 std::string& error_out);
bool BindText(sqlite3_stmt* stmt, int idx, std::string_view text);
std::string ColText(sqlite3_stmt* stmt, int col);
std::optional<std::string> ColOptionalText(sqlite3_stmt* stmt, int col);
std::optional<std::int64_t> ColOptionalInt64(sqlite3_stmt* stmt, int col);
bool QueryInt64Pragma(sqlite3* db,
                      std::string_view pragma_sql,
                      std::int64_t& value_out,
                      std::string& error_out);
bool DecompressZstdBounded(std::string_view zstd_bytes,
                           std::size_t max_bytes,
                           std::vector<unsigned char>& out,
                           std::string& error_out);

struct MonotonicState {
  std::int64_t data_version{-1};
  int total_changes{-1};
  std::int64_t max_commit_seq{0};
  std::uint64_t max_logical_seq{0U};
  std::int64_t max_valid_from_ns{-1};
  bool is_monotonic{false};
};

enum class TimelineFastMode : std::uint8_t {
  kGeneralFallback = 0,
  kPairwiseDisjoint = 1,
  kBoundedWidth = 2,
};

struct TimelineIndexMeta {
  std::int64_t data_version{-1};
  int total_changes{-1};
  std::uint64_t row_count{0U};
  TimelineFastMode mode{TimelineFastMode::kGeneralFallback};
  bool has_revert{false};
  std::int64_t max_width_ns{0};
  std::vector<std::int64_t> exc_commits{};

  // Exact O(log E) coordinate-compressed Segment Trees when exc_count > kMaxInlineExc.
  bool use_segtree{false};
  bool has_bounds_trees{false};
  std::vector<std::int64_t> seg_exc_commits{};
  std::vector<std::int64_t> seg_coords{};
  std::vector<std::int32_t> seg_cover{};
  std::vector<std::int64_t> by_from_ns{};
  std::vector<std::int32_t> seg_from_tree{};
  std::size_t seg_from_p{0U};
  std::vector<std::int64_t> by_to_ns{};
  std::vector<std::int32_t> seg_to_tree{};
  std::size_t seg_to_p{0U};

  bool has_max_prec{false};
  std::uint64_t max_logical_seq{0U};
  std::string max_origin_db_uuid{};
  std::uint64_t max_origin_seq{0U};

  bool has_max_narrow_prec{false};
  std::uint64_t max_narrow_logical_seq{0U};
  std::string max_narrow_origin_db_uuid{};
  std::uint64_t max_narrow_origin_seq{0U};
};

struct ChainCacheEntry {
  std::int64_t data_version{-1};
  int total_changes{-1};
  std::vector<std::pair<std::string, std::string>> chain{};
  std::string cut_set{};
  bool missing_member{false};
};

struct ResolverStmtCache {
  UniqueSqliteStmt stmt_data_version{nullptr};
  UniqueSqliteStmt stmt_timeline_meta{nullptr};
  UniqueSqliteStmt stmt_cond_set{nullptr};
  UniqueSqliteStmt stmt_cond_set_member{nullptr};
  UniqueSqliteStmt stmt_type_deps{nullptr};
  UniqueSqliteStmt stmt_payload_blob{nullptr};

  // since_stream O(log N) fast-path statements
  UniqueSqliteStmt stmt_since_winner{nullptr};
  UniqueSqliteStmt stmt_since_ceiling{nullptr};
  UniqueSqliteStmt stmt_since_max_commit{nullptr};
  UniqueSqliteStmt stmt_since_new_rows{nullptr};
  UniqueSqliteStmt stmt_since_scan_mono{nullptr};

  // Pairwise-disjoint & bounded-width O(log N) statements (F-01 / Round 14 P1-2)
  UniqueSqliteStmt stmt_tl_scan_uncut{nullptr};
  UniqueSqliteStmt stmt_tl_scan_cut{nullptr};
  UniqueSqliteStmt stmt_tl_exc_uncut{nullptr};
  UniqueSqliteStmt stmt_tl_exc_cut{nullptr};
  UniqueSqliteStmt stmt_tl_seg_uncut{nullptr};
  UniqueSqliteStmt stmt_tl_seg_cut{nullptr};
  UniqueSqliteStmt stmt_tl_seg_all_uncut{nullptr};
  UniqueSqliteStmt stmt_tl_seg_all_cut{nullptr};
  UniqueSqliteStmt stmt_disjoint_winner_uncut{nullptr};
  UniqueSqliteStmt stmt_disjoint_winner_cut{nullptr};
  UniqueSqliteStmt stmt_bw_range_uncut{nullptr};
  UniqueSqliteStmt stmt_bw_range_cut{nullptr};
  UniqueSqliteStmt stmt_bw_by_commit{nullptr};
  UniqueSqliteStmt stmt_bounds_floor_uncut{nullptr};
  UniqueSqliteStmt stmt_bounds_floor_cut{nullptr};
  UniqueSqliteStmt stmt_bounds_ceil_uncut{nullptr};
  UniqueSqliteStmt stmt_bounds_ceil_cut{nullptr};

  // General Lamport uncut statements
  UniqueSqliteStmt stmt_winner_uncut{nullptr};
  UniqueSqliteStmt stmt_bounds_uncut{nullptr};
  UniqueSqliteStmt stmt_empty_floor_uncut{nullptr};
  UniqueSqliteStmt stmt_empty_ceil_uncut{nullptr};

  // General Lamport vector-cut statements
  UniqueSqliteStmt stmt_winner_cut{nullptr};
  UniqueSqliteStmt stmt_bounds_cut{nullptr};
  UniqueSqliteStmt stmt_empty_floor_cut{nullptr};
  UniqueSqliteStmt stmt_empty_ceil_cut{nullptr};

  std::unordered_map<std::string, MonotonicState> mono_cache{};
  std::unordered_map<std::string, TimelineIndexMeta> tl_index_cache{};
  std::unordered_map<std::string, ChainCacheEntry> chain_cache{};
  std::string tmp_key{};
};

ResolverStmtCache* CreateResolverStmtCache() {
  return new ResolverStmtCache();
}

void DestroyResolverStmtCache(ResolverStmtCache* cache) noexcept {
  delete cache;
}

namespace {

constexpr std::size_t kMaxPayloadDecompressBytes = 32ULL * 1024ULL * 1024ULL;

struct ResolvedRaw {
  std::optional<EffectiveWindow> window{};
  std::int64_t floor_ns{0};
  std::int64_t ceiling_ns{kOpenEndedValidToNs};
};

[[nodiscard]] bool EnsurePrepared(sqlite3* db,
                                  UniqueSqliteStmt& slot,
                                  std::string_view sql,
                                  std::string& error_out) {
  if (slot) {
    return true;
  }
  return PrepareStmt(db, sql, slot, error_out);
}

[[nodiscard]] EffectiveWindow ReadWinnerRow(sqlite3_stmt* stmt,
                                            std::string_view condition_type,
                                            std::string_view timeline) {
  EffectiveWindow w{};
  w.condition_type = std::string(condition_type);
  w.timeline = std::string(timeline);
  w.origin_db_uuid = ColText(stmt, 0);
  w.origin_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 1));
  w.logical_seq = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 2));
  w.raw_valid_from_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt, 3));
  w.raw_valid_to_ns = ColOptionalInt64(stmt, 4);
  w.from_ns = w.raw_valid_from_ns;
  w.to_ns = w.raw_valid_to_ns.value_or(kOpenEndedValidToNs);
  w.is_epoch_promotion = (sqlite3_column_int(stmt, 5) != 0);
  w.epoch_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 7));
  w.payload_sha256 = ColText(stmt, 8);
  w.clock_quality = ColText(stmt, 9);
  w.committed_utc_ns = static_cast<std::int64_t>(sqlite3_column_int64(stmt, 10));
  w.source_run_id = ColText(stmt, 11);
  w.campaign_id = ColText(stmt, 12);
  w.author = ColText(stmt, 13);
  w.calibration_json = ColText(stmt, 14);
  if (w.calibration_json.empty()) {
    w.calibration_json = "{}";
  }
  w.schema_id = ColText(stmt, 15);
  w.pedigree = ColText(stmt, 16);
  if (w.pedigree.empty()) {
    w.pedigree = "CALIBRATED";
  }
  const auto boot_seq_opt = ColOptionalInt64(stmt, 17);
  if (boot_seq_opt.has_value() && *boot_seq_opt >= 0) {
    w.boot_session_seq = static_cast<std::uint64_t>(*boot_seq_opt);
  }
  return w;
}

[[nodiscard]] bool QueryTimelineMeta(sqlite3* db,
                                     ResolverStmtCache& cache,
                                     std::string_view condition_type,
                                     std::string_view timeline,
                                     bool& exists_out,
                                     std::optional<std::string>& parent_out,
                                     std::string& policy_out,
                                     std::string& error_out) {
  exists_out = false;
  parent_out = std::nullopt;
  policy_out.clear();
  if (!EnsurePrepared(
          db,
          cache.stmt_timeline_meta,
          "SELECT parent_timeline, timeline_policy FROM cond_timelines "
          "WHERE condition_type = ?1 AND timeline = ?2;",
          error_out)) {
    return false;
  }
  ScopedStmtReset guard(cache.stmt_timeline_meta.get());
  if (!BindText(cache.stmt_timeline_meta.get(), 1, condition_type) ||
      !BindText(cache.stmt_timeline_meta.get(), 2, timeline)) {
    error_out = "failed binding timeline meta query";
    return false;
  }
  const int rc = sqlite3_step(cache.stmt_timeline_meta.get());
  if (rc == SQLITE_DONE) {
    return true;
  }
  if (rc != SQLITE_ROW) {
    error_out = std::string("timeline meta query failed: ") + sqlite3_errmsg(db);
    return false;
  }
  exists_out = true;
  parent_out = ColOptionalText(cache.stmt_timeline_meta.get(), 0);
  policy_out = ColText(cache.stmt_timeline_meta.get(), 1);
  return true;
}

[[nodiscard]] bool IsSinceStreamCausalMonotonic(sqlite3* db,
                                                ResolverStmtCache& cache,
                                                std::string_view condition_type,
                                                std::string_view timeline,
                                                bool& is_monotonic_out,
                                                std::string& error_out) {
  is_monotonic_out = false;
  if (!EnsurePrepared(db, cache.stmt_data_version, "PRAGMA data_version;", error_out)) {
    return false;
  }
  std::int64_t dv = 0;
  {
    ScopedStmtReset guard(cache.stmt_data_version.get());
    if (sqlite3_step(cache.stmt_data_version.get()) == SQLITE_ROW) {
      dv = static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_data_version.get(), 0));
    }
  }
  const int tc = sqlite3_total_changes(db);

  cache.tmp_key.clear();
  cache.tmp_key.reserve(condition_type.size() + 1U + timeline.size());
  cache.tmp_key.append(condition_type);
  cache.tmp_key.push_back('\0');
  cache.tmp_key.append(timeline);

  auto it = cache.mono_cache.find(cache.tmp_key);
  if (it != cache.mono_cache.end() && it->second.data_version == dv &&
      it->second.total_changes == tc) {
    is_monotonic_out = it->second.is_monotonic;
    return true;
  }

  // Incremental O(1) check when data_version matches (same connection wrote) and existing
  // prefix was already verified monotonic.
  if (it != cache.mono_cache.end() && it->second.data_version == dv && it->second.is_monotonic) {
    if (!EnsurePrepared(
            db,
            cache.stmt_since_max_commit,
            "SELECT COALESCE(MAX(commit_seq), 0) FROM cond_validity_windows "
            "WHERE condition_type = ?1 AND timeline = ?2;",
            error_out)) {
      return false;
    }
    std::int64_t new_max_commit = 0;
    {
      ScopedStmtReset guard(cache.stmt_since_max_commit.get());
      if (!BindText(cache.stmt_since_max_commit.get(), 1, condition_type) ||
          !BindText(cache.stmt_since_max_commit.get(), 2, timeline) ||
          sqlite3_step(cache.stmt_since_max_commit.get()) != SQLITE_ROW) {
        error_out = "failed querying max(commit_seq)";
        return false;
      }
      new_max_commit =
          static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_max_commit.get(), 0));
    }

    if (new_max_commit == it->second.max_commit_seq) {
      it->second.total_changes = tc;
      is_monotonic_out = true;
      return true;
    }

    if (new_max_commit > it->second.max_commit_seq) {
      if (!EnsurePrepared(
              db,
              cache.stmt_since_new_rows,
              "SELECT commit_seq, logical_seq, valid_from_ns FROM cond_validity_windows "
              "WHERE condition_type = ?1 AND timeline = ?2 AND commit_seq > ?3 "
              "ORDER BY commit_seq ASC;",
              error_out)) {
        return false;
      }
      ScopedStmtReset guard(cache.stmt_since_new_rows.get());
      if (!BindText(cache.stmt_since_new_rows.get(), 1, condition_type) ||
          !BindText(cache.stmt_since_new_rows.get(), 2, timeline) ||
          sqlite3_bind_int64(cache.stmt_since_new_rows.get(),
                             3,
                             static_cast<sqlite3_int64>(it->second.max_commit_seq)) != SQLITE_OK) {
        error_out = "failed binding incremental mono check";
        return false;
      }
      bool ok = true;
      std::uint64_t cur_lsq = it->second.max_logical_seq;
      std::int64_t cur_vf = it->second.max_valid_from_ns;
      std::int64_t cur_csq = it->second.max_commit_seq;
      while (true) {
        const int rc = sqlite3_step(cache.stmt_since_new_rows.get());
        if (rc == SQLITE_DONE) {
          break;
        }
        if (rc != SQLITE_ROW) {
          error_out = "incremental mono check step failed";
          return false;
        }
        const std::int64_t csq =
            static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_new_rows.get(), 0));
        const std::uint64_t lsq =
            static_cast<std::uint64_t>(sqlite3_column_int64(cache.stmt_since_new_rows.get(), 1));
        const std::int64_t vf =
            static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_new_rows.get(), 2));
        if (lsq <= cur_lsq || vf < cur_vf) {
          ok = false;
          break;
        }
        cur_csq = csq;
        cur_lsq = lsq;
        cur_vf = vf;
      }
      if (ok) {
        it->second.total_changes = tc;
        it->second.max_commit_seq = cur_csq;
        it->second.max_logical_seq = cur_lsq;
        it->second.max_valid_from_ns = cur_vf;
        it->second.is_monotonic = true;
        is_monotonic_out = true;
        return true;
      }
    }
  }

  // Full scan verification along precedence order.
  if (!EnsurePrepared(
          db,
          cache.stmt_since_scan_mono,
          "SELECT commit_seq, logical_seq, valid_from_ns "
          "FROM cond_validity_windows INDEXED BY idx_cond_windows_prec "
          "WHERE condition_type = ?1 AND timeline = ?2 "
          "ORDER BY logical_seq ASC, origin_db_uuid ASC, origin_seq ASC;",
          error_out)) {
    return false;
  }
  ScopedStmtReset guard(cache.stmt_since_scan_mono.get());
  if (!BindText(cache.stmt_since_scan_mono.get(), 1, condition_type) ||
      !BindText(cache.stmt_since_scan_mono.get(), 2, timeline)) {
    error_out = "failed binding full mono scan";
    return false;
  }

  bool mono = true;
  std::int64_t max_csq = 0;
  std::uint64_t max_lsq = 0U;
  std::int64_t max_vf = -1;
  std::int64_t prev_vf = -1;
  while (true) {
    const int rc = sqlite3_step(cache.stmt_since_scan_mono.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("since_stream mono scan failed: ") + sqlite3_errmsg(db);
      return false;
    }
    const std::int64_t csq =
        static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_scan_mono.get(), 0));
    const std::uint64_t lsq =
        static_cast<std::uint64_t>(sqlite3_column_int64(cache.stmt_since_scan_mono.get(), 1));
    const std::int64_t vf =
        static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_scan_mono.get(), 2));
    if (prev_vf >= 0 && vf < prev_vf) {
      mono = false;
      break;
    }
    prev_vf = vf;
    max_csq = std::max(max_csq, csq);
    max_lsq = std::max(max_lsq, lsq);
    max_vf = std::max(max_vf, vf);
  }

  MonotonicState st{};
  st.data_version = dv;
  st.total_changes = tc;
  st.max_commit_seq = max_csq;
  st.max_logical_seq = max_lsq;
  st.max_valid_from_ns = max_vf;
  st.is_monotonic = mono;
  cache.mono_cache[cache.tmp_key] = st;
  is_monotonic_out = mono;
  return true;
}

[[nodiscard]] bool GetTimelineIndexMeta(sqlite3* db,
                                        ResolverStmtCache& cache,
                                        std::string_view condition_type,
                                        std::string_view timeline,
                                        std::string_view cut_set,
                                        const TimelineIndexMeta*& meta_out,
                                        std::string& error_out) {
  meta_out = nullptr;
  if (!EnsurePrepared(db, cache.stmt_data_version, "PRAGMA data_version;", error_out)) {
    return false;
  }
  std::int64_t dv = 0;
  {
    ScopedStmtReset guard(cache.stmt_data_version.get());
    if (sqlite3_step(cache.stmt_data_version.get()) == SQLITE_ROW) {
      dv = static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_data_version.get(), 0));
    }
  }
  const int tc = sqlite3_total_changes(db);

  cache.tmp_key.clear();
  cache.tmp_key.reserve(condition_type.size() + timeline.size() + cut_set.size() + 4U);
  cache.tmp_key.append(condition_type);
  cache.tmp_key.push_back('\0');
  cache.tmp_key.append(timeline);
  cache.tmp_key.push_back('\0');
  cache.tmp_key.append(cut_set);

  const auto cit = cache.tl_index_cache.find(cache.tmp_key);
  if (cit != cache.tl_index_cache.end() && cit->second.data_version == dv &&
      cit->second.total_changes == tc) {
    meta_out = &cit->second;
    return true;
  }

  sqlite3_stmt* scan_stmt = nullptr;
  if (cut_set.empty()) {
    if (!EnsurePrepared(
            db,
            cache.stmt_tl_scan_uncut,
            "SELECT valid_from_ns, valid_to_ns, is_revert_to_parent, "
            "       logical_seq, origin_db_uuid, origin_seq "
            "FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
            "WHERE condition_type = ?1 AND timeline = ?2 "
            "ORDER BY valid_from_ns ASC;",
            error_out)) {
      return false;
    }
    scan_stmt = cache.stmt_tl_scan_uncut.get();
  } else {
    if (!EnsurePrepared(
            db,
            cache.stmt_tl_scan_cut,
            "SELECT w.valid_from_ns, w.valid_to_ns, w.is_revert_to_parent, "
            "       w.logical_seq, w.origin_db_uuid, w.origin_seq "
            "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
            "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
            "  AND w.origin_seq <= COALESCE("
            "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
            "     WHERE c.condition_set = ?3 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
            "ORDER BY w.valid_from_ns ASC;",
            error_out)) {
      return false;
    }
    scan_stmt = cache.stmt_tl_scan_cut.get();
  }

  TimelineIndexMeta meta{};
  meta.data_version = dv;
  meta.total_changes = tc;
  bool disjoint = true;
  bool seen_open = false;
  std::int64_t prev_to = std::numeric_limits<std::int64_t>::min();
  std::int64_t min_from = std::numeric_limits<std::int64_t>::max();
  std::int64_t max_from = std::numeric_limits<std::int64_t>::min();
  std::uint64_t open_count = 0U;
  std::array<std::uint32_t, 64> hist{};
  std::array<bool, 64> bin_has_prec{};
  std::array<std::uint64_t, 64> bin_max_lseq{};
  std::array<std::string, 64> bin_max_uuid{};
  std::array<std::uint64_t, 64> bin_max_oseq{};

  {
    ScopedStmtReset guard(scan_stmt);
    if (!BindText(scan_stmt, 1, condition_type) || !BindText(scan_stmt, 2, timeline) ||
        (!cut_set.empty() && !BindText(scan_stmt, 3, cut_set))) {
      error_out = "failed binding timeline index scan";
      return false;
    }
    while (true) {
      const int rc = sqlite3_step(scan_stmt);
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        error_out = std::string("timeline index scan failed: ") + sqlite3_errmsg(db);
        return false;
      }
      ++meta.row_count;
      const std::int64_t vf =
          static_cast<std::int64_t>(sqlite3_column_int64(scan_stmt, 0));
      const bool has_vt = (sqlite3_column_type(scan_stmt, 1) != SQLITE_NULL);
      const std::int64_t vt =
          has_vt ? static_cast<std::int64_t>(sqlite3_column_int64(scan_stmt, 1)) : 0;
      const bool is_rev = (sqlite3_column_int(scan_stmt, 2) != 0);
      const std::uint64_t lsq =
          static_cast<std::uint64_t>(sqlite3_column_int64(scan_stmt, 3));
      const std::string uuid = ColText(scan_stmt, 4);
      const std::uint64_t oseq =
          static_cast<std::uint64_t>(sqlite3_column_int64(scan_stmt, 5));

      min_from = std::min(min_from, vf);
      max_from = std::max(max_from, vf);
      if (!meta.has_max_prec ||
          std::tie(lsq, uuid, oseq) >
              std::tie(meta.max_logical_seq, meta.max_origin_db_uuid, meta.max_origin_seq)) {
        meta.has_max_prec = true;
        meta.max_logical_seq = lsq;
        meta.max_origin_db_uuid = uuid;
        meta.max_origin_seq = oseq;
      }
      if (is_rev) {
        meta.has_revert = true;
        disjoint = false;
      }
      if (disjoint) {
        if (seen_open || vf < prev_to) {
          disjoint = false;
        } else if (!has_vt) {
          seen_open = true;
        } else {
          prev_to = vt;
        }
      }
      if (!has_vt) {
        ++open_count;
      } else {
        int bin = 0;
        if (vt > vf) {
          std::uint64_t tmp_d = static_cast<std::uint64_t>(vt - vf);
          while (tmp_d > 1ULL) {
            tmp_d >>= 1U;
            ++bin;
          }
          bin = std::min(bin, 63);
        }
        const std::size_t b = static_cast<std::size_t>(bin);
        ++hist[b];
        if (!bin_has_prec[b] ||
            std::tie(lsq, uuid, oseq) >
                std::tie(bin_max_lseq[b], bin_max_uuid[b], bin_max_oseq[b])) {
          bin_has_prec[b] = true;
          bin_max_lseq[b] = lsq;
          bin_max_uuid[b] = uuid;
          bin_max_oseq[b] = oseq;
        }
      }
    }
  }

  constexpr std::uint64_t kGeneralSmallCutoff = 256U;
  constexpr std::uint64_t kMaxInlineExc = 8U;
  if (meta.row_count <= kGeneralSmallCutoff) {
    meta.mode = TimelineFastMode::kGeneralFallback;
  } else if (disjoint && !meta.has_revert) {
    meta.mode = TimelineFastMode::kPairwiseDisjoint;
  } else {
    meta.mode = TimelineFastMode::kBoundedWidth;
    std::array<std::uint64_t, 65> tail_above{};
    for (int b = 63; b >= 0; --b) {
      tail_above[static_cast<std::size_t>(b)] =
          tail_above[static_cast<std::size_t>(b + 1)] + hist[static_cast<std::size_t>(b)];
    }
    const double span_ns =
        (max_from > min_from) ? static_cast<double>(max_from - min_from) : 0.0;
    auto est_range_rows = [&](int k, std::uint64_t exc_cnt) -> double {
      const std::uint64_t narrow_cnt = meta.row_count - exc_cnt;
      if (narrow_cnt == 0U) return 0.0;
      if (span_ns <= 0.0) return static_cast<double>(narrow_cnt);
      const double w = static_cast<double>((1ULL << (k + 1)) - 1ULL);
      return static_cast<double>(narrow_cnt) * std::min(1.0, w / span_ns);
    };

    int chosen_k = -1;
    std::uint64_t chosen_exc_count = 0U;
    bool use_segtree = false;
    for (int k = 0; k <= 61; ++k) {
      const std::uint64_t exc = open_count + tail_above[static_cast<std::size_t>(k + 1)];
      if (exc <= kMaxInlineExc && est_range_rows(k, exc) <= 32.0) {
        chosen_k = k;
        chosen_exc_count = exc;
        break;
      }
    }
    if (chosen_k < 0) {
      // > kMaxInlineExc wide/open spans: use O(log E) coordinate-compressed Segment Trees
      // minimizing 4*est_range_rows + exc while keeping est_range_rows bounded so dense buckets
      // don't needlessly degenerate into load_all.
      use_segtree = true;
      chosen_exc_count = meta.row_count;
      double best_cost = std::numeric_limits<double>::infinity();
      for (int k = 61; k >= 0; --k) {
        const std::uint64_t exc = open_count + tail_above[static_cast<std::size_t>(k + 1)];
        const double est = est_range_rows(k, exc);
        if (est <= 256.0) {
          const double cost = 4.0 * est + static_cast<double>(exc);
          if (cost < best_cost) {
            best_cost = cost;
            chosen_k = k;
            chosen_exc_count = exc;
          }
        }
      }
      if (chosen_k < 0) {
        best_cost = std::numeric_limits<double>::infinity();
        for (int k = 61; k >= 0; --k) {
          const std::uint64_t exc = open_count + tail_above[static_cast<std::size_t>(k + 1)];
          const double est = est_range_rows(k, exc);
          if (est <= 1024.0) {
            const double cost = 4.0 * est + static_cast<double>(exc);
            if (cost < best_cost) {
              best_cost = cost;
              chosen_k = k;
              chosen_exc_count = exc;
            }
          }
        }
      }
    }

    meta.use_segtree = use_segtree;
    meta.max_width_ns =
        (chosen_k >= 0) ? static_cast<std::int64_t>((1ULL << (chosen_k + 1)) - 1ULL) : -1;

    for (int b = 0; b <= chosen_k; ++b) {
      const std::size_t bs = static_cast<std::size_t>(b);
      if (!bin_has_prec[bs]) continue;
      if (!meta.has_max_narrow_prec ||
          std::tie(bin_max_lseq[bs], bin_max_uuid[bs], bin_max_oseq[bs]) >
              std::tie(meta.max_narrow_logical_seq, meta.max_narrow_origin_db_uuid,
                       meta.max_narrow_origin_seq)) {
        meta.has_max_narrow_prec = true;
        meta.max_narrow_logical_seq = bin_max_lseq[bs];
        meta.max_narrow_origin_db_uuid = bin_max_uuid[bs];
        meta.max_narrow_origin_seq = bin_max_oseq[bs];
      }
    }

    if (!use_segtree && chosen_exc_count > 0U) {
      sqlite3_stmt* exc_stmt = nullptr;
      if (cut_set.empty()) {
        if (!EnsurePrepared(
                db,
                cache.stmt_tl_exc_uncut,
                "SELECT commit_seq FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
                "WHERE condition_type = ?1 AND timeline = ?2 "
                "  AND (valid_to_ns IS NULL OR (valid_to_ns - valid_from_ns) > ?3);",
                error_out)) {
          return false;
        }
        exc_stmt = cache.stmt_tl_exc_uncut.get();
      } else {
        if (!EnsurePrepared(
                db,
                cache.stmt_tl_exc_cut,
                "SELECT w.commit_seq FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
                "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                "  AND (w.valid_to_ns IS NULL OR (w.valid_to_ns - w.valid_from_ns) > ?3) "
                "  AND w.origin_seq <= COALESCE("
                "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0);",
                error_out)) {
          return false;
        }
        exc_stmt = cache.stmt_tl_exc_cut.get();
      }
      ScopedStmtReset exc_guard(exc_stmt);
      if (!BindText(exc_stmt, 1, condition_type) || !BindText(exc_stmt, 2, timeline) ||
          sqlite3_bind_int64(exc_stmt, 3, static_cast<sqlite3_int64>(meta.max_width_ns)) !=
              SQLITE_OK ||
          (!cut_set.empty() && !BindText(exc_stmt, 4, cut_set))) {
        error_out = "failed binding timeline exceptions query";
        return false;
      }
      meta.exc_commits.reserve(static_cast<std::size_t>(chosen_exc_count));
      while (true) {
        const int rc = sqlite3_step(exc_stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
          error_out = std::string("timeline exceptions query failed: ") + sqlite3_errmsg(db);
          return false;
        }
        meta.exc_commits.push_back(
            static_cast<std::int64_t>(sqlite3_column_int64(exc_stmt, 0)));
      }
    } else if (use_segtree && chosen_exc_count > 0U) {
      sqlite3_stmt* seg_stmt = nullptr;
      const bool load_all = (meta.max_width_ns < 0);
      if (load_all) {
        if (cut_set.empty()) {
          if (!EnsurePrepared(
                  db,
                  cache.stmt_tl_seg_all_uncut,
                  "SELECT commit_seq, valid_from_ns, valid_to_ns, "
                  "       logical_seq, origin_db_uuid, origin_seq "
                  "FROM cond_validity_windows INDEXED BY idx_cond_windows_prec "
                  "WHERE condition_type = ?1 AND timeline = ?2 "
                  "ORDER BY logical_seq ASC, origin_db_uuid ASC, origin_seq ASC;",
                  error_out)) {
            return false;
          }
          seg_stmt = cache.stmt_tl_seg_all_uncut.get();
        } else {
          if (!EnsurePrepared(
                  db,
                  cache.stmt_tl_seg_all_cut,
                  "SELECT w.commit_seq, w.valid_from_ns, w.valid_to_ns, "
                  "       w.logical_seq, w.origin_db_uuid, w.origin_seq "
                  "FROM cond_validity_windows w INDEXED BY idx_cond_windows_prec "
                  "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                  "  AND w.origin_seq <= COALESCE("
                  "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                  "     WHERE c.condition_set = ?3 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                  "ORDER BY w.logical_seq ASC, w.origin_db_uuid ASC, w.origin_seq ASC;",
                  error_out)) {
            return false;
          }
          seg_stmt = cache.stmt_tl_seg_all_cut.get();
        }
      } else if (cut_set.empty()) {
        if (!EnsurePrepared(
                db,
                cache.stmt_tl_seg_uncut,
                "SELECT commit_seq, valid_from_ns, valid_to_ns, "
                "       logical_seq, origin_db_uuid, origin_seq "
                "FROM cond_validity_windows INDEXED BY idx_cond_windows_prec "
                "WHERE condition_type = ?1 AND timeline = ?2 "
                "  AND (valid_to_ns IS NULL OR (valid_to_ns - valid_from_ns) > ?3) "
                "ORDER BY logical_seq ASC, origin_db_uuid ASC, origin_seq ASC;",
                error_out)) {
          return false;
        }
        seg_stmt = cache.stmt_tl_seg_uncut.get();
      } else {
        if (!EnsurePrepared(
                db,
                cache.stmt_tl_seg_cut,
                "SELECT w.commit_seq, w.valid_from_ns, w.valid_to_ns, "
                "       w.logical_seq, w.origin_db_uuid, w.origin_seq "
                "FROM cond_validity_windows w INDEXED BY idx_cond_windows_prec "
                "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                "  AND (w.valid_to_ns IS NULL OR (w.valid_to_ns - w.valid_from_ns) > ?3) "
                "  AND w.origin_seq <= COALESCE("
                "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                "ORDER BY w.logical_seq ASC, w.origin_db_uuid ASC, w.origin_seq ASC;",
                error_out)) {
          return false;
        }
        seg_stmt = cache.stmt_tl_seg_cut.get();
      }

      ScopedStmtReset seg_guard(seg_stmt);
      if (!BindText(seg_stmt, 1, condition_type) || !BindText(seg_stmt, 2, timeline)) {
        error_out = "failed binding segtree load query";
        return false;
      }
      if (!load_all) {
        if (sqlite3_bind_int64(seg_stmt, 3, static_cast<sqlite3_int64>(meta.max_width_ns)) !=
                SQLITE_OK ||
            (!cut_set.empty() && !BindText(seg_stmt, 4, cut_set))) {
          error_out = "failed binding segtree width/cut parameters";
          return false;
        }
      } else if (!cut_set.empty() && !BindText(seg_stmt, 3, cut_set)) {
        error_out = "failed binding segtree cut parameter";
        return false;
      }

      struct LoadedSegRow {
        std::int64_t from_ns;
        std::int64_t to_ns;
        bool has_finite_to;
      };
      std::vector<LoadedSegRow> raw_rows;
      raw_rows.reserve(static_cast<std::size_t>(chosen_exc_count));
      meta.seg_exc_commits.reserve(static_cast<std::size_t>(chosen_exc_count));
      meta.seg_coords.reserve(static_cast<std::size_t>(chosen_exc_count) * 2U);

      while (true) {
        const int rc = sqlite3_step(seg_stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
          error_out = std::string("segtree exception scan failed: ") + sqlite3_errmsg(db);
          return false;
        }
        const std::int64_t csq = static_cast<std::int64_t>(sqlite3_column_int64(seg_stmt, 0));
        const std::int64_t vf = static_cast<std::int64_t>(sqlite3_column_int64(seg_stmt, 1));
        const bool has_vt = (sqlite3_column_type(seg_stmt, 2) != SQLITE_NULL);
        const std::int64_t vt =
            has_vt ? static_cast<std::int64_t>(sqlite3_column_int64(seg_stmt, 2))
                   : kOpenEndedValidToNs;

        meta.seg_exc_commits.push_back(csq);
        raw_rows.push_back(LoadedSegRow{vf, vt, has_vt});
        if (vt > vf) {
          meta.seg_coords.push_back(vf);
          meta.seg_coords.push_back(vt);
        }
      }

      std::sort(meta.seg_coords.begin(), meta.seg_coords.end());
      meta.seg_coords.erase(std::unique(meta.seg_coords.begin(), meta.seg_coords.end()),
                            meta.seg_coords.end());
      meta.seg_coords.shrink_to_fit();
      meta.seg_exc_commits.shrink_to_fit();

      const std::size_t n_exc = raw_rows.size();
      if (meta.seg_coords.size() >= 2U) {
        const std::size_t m_bins = meta.seg_coords.size() - 1U;
        meta.seg_cover.assign(m_bins * 2U, -1);
        for (std::size_t r = 0U; r < n_exc; ++r) {
          const auto& rw = raw_rows[r];
          if (rw.to_ns <= rw.from_ns) continue;
          const std::size_t l = static_cast<std::size_t>(
              std::lower_bound(meta.seg_coords.begin(), meta.seg_coords.end(), rw.from_ns) -
              meta.seg_coords.begin());
          const std::size_t rr = static_cast<std::size_t>(
              std::lower_bound(meta.seg_coords.begin(), meta.seg_coords.end(), rw.to_ns) -
              meta.seg_coords.begin());
          const std::int32_t rk = static_cast<std::int32_t>(r);
          for (std::size_t li = l + m_bins, ri = rr + m_bins; li < ri; li >>= 1U, ri >>= 1U) {
            if (li & 1U) {
              meta.seg_cover[li] = std::max(meta.seg_cover[li], rk);
              ++li;
            }
            if (ri & 1U) {
              --ri;
              meta.seg_cover[ri] = std::max(meta.seg_cover[ri], rk);
            }
          }
        }
      }

      // Build power-of-2 max-rank trees for exact O(log E) bounds tightening when n_exc <= 8192;
      // above 8192 fall back to SQLite idx_cond_windows_to/from to stay well within <= 4 MiB VmRSS.
      constexpr std::size_t kMaxBoundsTreeExc = 8192U;
      if (n_exc > 0U && n_exc <= kMaxBoundsTreeExc) {
        meta.has_bounds_trees = true;
        std::vector<std::pair<std::int64_t, std::int32_t>> tmp_from;
        tmp_from.reserve(n_exc);
        std::vector<std::pair<std::int64_t, std::int32_t>> tmp_to;
        tmp_to.reserve(n_exc);
        for (std::size_t r = 0U; r < n_exc; ++r) {
          tmp_from.emplace_back(raw_rows[r].from_ns, static_cast<std::int32_t>(r));
          if (raw_rows[r].has_finite_to) {
            tmp_to.emplace_back(raw_rows[r].to_ns, static_cast<std::int32_t>(r));
          }
        }
        std::sort(tmp_from.begin(), tmp_from.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        std::size_t p_from = 1U;
        while (p_from < tmp_from.size()) p_from <<= 1U;
        meta.seg_from_p = p_from;
        meta.by_from_ns.reserve(tmp_from.size());
        meta.seg_from_tree.assign(p_from * 2U, -1);
        for (std::size_t i = 0U; i < tmp_from.size(); ++i) {
          meta.by_from_ns.push_back(tmp_from[i].first);
          meta.seg_from_tree[p_from + i] = tmp_from[i].second;
        }
        for (std::size_t i = p_from - 1U; i > 0U; --i) {
          meta.seg_from_tree[i] =
              std::max(meta.seg_from_tree[i << 1U], meta.seg_from_tree[(i << 1U) | 1U]);
        }

        if (!tmp_to.empty()) {
          std::sort(tmp_to.begin(), tmp_to.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
          std::size_t p_to = 1U;
          while (p_to < tmp_to.size()) p_to <<= 1U;
          meta.seg_to_p = p_to;
          meta.by_to_ns.reserve(tmp_to.size());
          meta.seg_to_tree.assign(p_to * 2U, -1);
          for (std::size_t i = 0U; i < tmp_to.size(); ++i) {
            meta.by_to_ns.push_back(tmp_to[i].first);
            meta.seg_to_tree[p_to + i] = tmp_to[i].second;
          }
          for (std::size_t i = p_to - 1U; i > 0U; --i) {
            meta.seg_to_tree[i] =
                std::max(meta.seg_to_tree[i << 1U], meta.seg_to_tree[(i << 1U) | 1U]);
          }
        }
      }
    }
  }

  auto [ins_it, _] = cache.tl_index_cache.insert_or_assign(cache.tmp_key, std::move(meta));
  meta_out = &ins_it->second;
  return true;
}

[[nodiscard]] bool ResolveSingleLevel(sqlite3* db,
                                      ResolverStmtCache& cache,
                                      std::string_view condition_type,
                                      std::string_view timeline,
                                      std::string_view timeline_policy,
                                      std::string_view cut_set,
                                      std::int64_t utc_ns,
                                      std::int64_t& floor_ns,
                                      std::int64_t& ceiling_ns,
                                      bool& hit_revert_out,
                                      std::optional<EffectiveWindow>& winner_out,
                                      std::string& error_out) {
  hit_revert_out = false;
  winner_out = std::nullopt;

  // Fast O(log N) path for uncut causal-monotonic since_stream timelines (e.g. `online`).
  if (cut_set.empty() && timeline_policy == "since_stream") {
    bool is_mono = false;
    if (!IsSinceStreamCausalMonotonic(db, cache, condition_type, timeline, is_mono, error_out)) {
      return false;
    }
    if (is_mono) {
      if (!EnsurePrepared(
              db,
              cache.stmt_since_winner,
              "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
              "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
              "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
              "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
              "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
              "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
              "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns <= ?3 "
              "ORDER BY w.valid_from_ns DESC, w.logical_seq DESC, w.origin_db_uuid DESC, "
              "w.origin_seq DESC LIMIT 1;",
              error_out)) {
        return false;
      }
      {
        ScopedStmtReset guard(cache.stmt_since_winner.get());
        if (!BindText(cache.stmt_since_winner.get(), 1, condition_type) ||
            !BindText(cache.stmt_since_winner.get(), 2, timeline) ||
            sqlite3_bind_int64(
                cache.stmt_since_winner.get(), 3, static_cast<sqlite3_int64>(utc_ns)) !=
                SQLITE_OK) {
          error_out = "failed binding since_stream winner query";
          return false;
        }
        const int rc = sqlite3_step(cache.stmt_since_winner.get());
        if (rc == SQLITE_ROW) {
          EffectiveWindow w = ReadWinnerRow(cache.stmt_since_winner.get(), condition_type, timeline);
          floor_ns = std::max(floor_ns, w.raw_valid_from_ns);
          winner_out = std::move(w);
        } else if (rc != SQLITE_DONE) {
          error_out = std::string("since_stream winner step failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }

      if (!EnsurePrepared(
              db,
              cache.stmt_since_ceiling,
              "SELECT MIN(valid_from_ns) "
              "FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
              "WHERE condition_type = ?1 AND timeline = ?2 AND valid_from_ns > ?3;",
              error_out)) {
        return false;
      }
      {
        ScopedStmtReset guard(cache.stmt_since_ceiling.get());
        if (!BindText(cache.stmt_since_ceiling.get(), 1, condition_type) ||
            !BindText(cache.stmt_since_ceiling.get(), 2, timeline) ||
            sqlite3_bind_int64(
                cache.stmt_since_ceiling.get(), 3, static_cast<sqlite3_int64>(utc_ns)) !=
                SQLITE_OK) {
          error_out = "failed binding since_stream ceiling query";
          return false;
        }
        const int rc = sqlite3_step(cache.stmt_since_ceiling.get());
        if (rc == SQLITE_ROW && sqlite3_column_type(cache.stmt_since_ceiling.get(), 0) != SQLITE_NULL) {
          ceiling_ns = std::min(
              ceiling_ns,
              static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_since_ceiling.get(), 0)));
        } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
          error_out = std::string("since_stream ceiling step failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }

      if (winner_out.has_value()) {
        winner_out->from_ns = floor_ns;
        winner_out->to_ns = ceiling_ns;
      }
      return true;
    }
  }

  // Fast O(log N) paths for pairwise-disjoint and bounded-width timelines (reconciled, branches,
  // cut-sets, non-monotonic since_stream) while preserving 100% Lamport exactness (F-01).
  const TimelineIndexMeta* tl_meta = nullptr;
  if (!GetTimelineIndexMeta(db, cache, condition_type, timeline, cut_set, tl_meta, error_out)) {
    return false;
  }

  if (tl_meta != nullptr && tl_meta->mode == TimelineFastMode::kPairwiseDisjoint) {
    sqlite3_stmt* dj_stmt = nullptr;
    if (cut_set.empty()) {
      if (!EnsurePrepared(
              db,
              cache.stmt_disjoint_winner_uncut,
              "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
              "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
              "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
              "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
              "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
              "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
              "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns <= ?3 "
              "ORDER BY w.valid_from_ns DESC LIMIT 1;",
              error_out)) {
        return false;
      }
      dj_stmt = cache.stmt_disjoint_winner_uncut.get();
    } else {
      if (!EnsurePrepared(
              db,
              cache.stmt_disjoint_winner_cut,
              "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
              "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
              "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
              "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
              "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
              "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
              "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns <= ?3 "
              "  AND w.origin_seq <= COALESCE("
              "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
              "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
              "ORDER BY w.valid_from_ns DESC LIMIT 1;",
              error_out)) {
        return false;
      }
      dj_stmt = cache.stmt_disjoint_winner_cut.get();
    }

    bool gap = false;
    {
      ScopedStmtReset guard(dj_stmt);
      if (!BindText(dj_stmt, 1, condition_type) || !BindText(dj_stmt, 2, timeline) ||
          sqlite3_bind_int64(dj_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
          (!cut_set.empty() && !BindText(dj_stmt, 4, cut_set))) {
        error_out = "failed binding disjoint winner query";
        return false;
      }
      const int rc = sqlite3_step(dj_stmt);
      if (rc == SQLITE_ROW) {
        EffectiveWindow win = ReadWinnerRow(dj_stmt, condition_type, timeline);
        if (!win.raw_valid_to_ns.has_value() || *win.raw_valid_to_ns > utc_ns) {
          floor_ns = std::max(floor_ns, win.raw_valid_from_ns);
          if (win.raw_valid_to_ns.has_value()) {
            ceiling_ns = std::min(ceiling_ns, *win.raw_valid_to_ns);
          }
          win.from_ns = floor_ns;
          win.to_ns = ceiling_ns;
          winner_out = std::move(win);
          return true;
        }
        floor_ns = std::max(floor_ns, *win.raw_valid_to_ns);
        gap = true;
      } else if (rc == SQLITE_DONE) {
        gap = true;
      } else {
        error_out = std::string("disjoint winner query failed: ") + sqlite3_errmsg(db);
        return false;
      }
    }
    if (gap) {
      sqlite3_stmt* ce_stmt = nullptr;
      if (cut_set.empty()) {
        if (!EnsurePrepared(
                db,
                cache.stmt_empty_ceil_uncut,
                "SELECT valid_from_ns FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
                "WHERE condition_type = ?1 AND timeline = ?2 AND valid_from_ns > ?3 "
                "ORDER BY valid_from_ns ASC LIMIT 1;",
                error_out)) {
          return false;
        }
        ce_stmt = cache.stmt_empty_ceil_uncut.get();
      } else {
        if (!EnsurePrepared(
                db,
                cache.stmt_empty_ceil_cut,
                "SELECT w.valid_from_ns FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
                "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns > ?3 "
                "  AND w.origin_seq <= COALESCE("
                "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                "ORDER BY w.valid_from_ns ASC LIMIT 1;",
                error_out)) {
          return false;
        }
        ce_stmt = cache.stmt_empty_ceil_cut.get();
      }
      ScopedStmtReset guard(ce_stmt);
      if (!BindText(ce_stmt, 1, condition_type) || !BindText(ce_stmt, 2, timeline) ||
          sqlite3_bind_int64(ce_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
          (!cut_set.empty() && !BindText(ce_stmt, 4, cut_set))) {
        error_out = "failed binding disjoint ceiling query";
        return false;
      }
      const int rc = sqlite3_step(ce_stmt);
      if (rc == SQLITE_ROW && sqlite3_column_type(ce_stmt, 0) != SQLITE_NULL) {
        ceiling_ns =
            std::min(ceiling_ns, static_cast<std::int64_t>(sqlite3_column_int64(ce_stmt, 0)));
      } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        error_out = std::string("disjoint ceiling query failed: ") + sqlite3_errmsg(db);
        return false;
      }
      return true;
    }
  }

  if (tl_meta != nullptr && tl_meta->mode == TimelineFastMode::kBoundedWidth) {
    bool found = false;
    bool is_revert = false;
    EffectiveWindow win{};
    std::int32_t win_exc_rank = -1;

    if (tl_meta->max_width_ns >= 0) {
      const std::int64_t lo_ns =
          (utc_ns > tl_meta->max_width_ns) ? (utc_ns - tl_meta->max_width_ns) : 0;

      sqlite3_stmt* rng_stmt = nullptr;
      if (cut_set.empty()) {
        if (!EnsurePrepared(
                db,
                cache.stmt_bw_range_uncut,
                "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
                "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
                "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
                "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
                "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
                "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
                "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
                "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                "  AND w.valid_from_ns >= ?3 AND w.valid_from_ns <= ?4 "
                "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?4) "
                "ORDER BY w.logical_seq DESC, w.origin_db_uuid DESC, w.origin_seq DESC "
                "LIMIT 1;",
                error_out)) {
          return false;
        }
        rng_stmt = cache.stmt_bw_range_uncut.get();
      } else {
        if (!EnsurePrepared(
                db,
                cache.stmt_bw_range_cut,
                "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
                "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
                "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
                "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
                "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
                "FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
                "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
                "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                "  AND w.valid_from_ns >= ?3 AND w.valid_from_ns <= ?4 "
                "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?4) "
                "  AND w.origin_seq <= COALESCE("
                "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                "     WHERE c.condition_set = ?5 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                "ORDER BY w.logical_seq DESC, w.origin_db_uuid DESC, w.origin_seq DESC "
                "LIMIT 1;",
                error_out)) {
          return false;
        }
        rng_stmt = cache.stmt_bw_range_cut.get();
      }

      {
        ScopedStmtReset guard(rng_stmt);
        if (!BindText(rng_stmt, 1, condition_type) || !BindText(rng_stmt, 2, timeline) ||
            sqlite3_bind_int64(rng_stmt, 3, static_cast<sqlite3_int64>(lo_ns)) != SQLITE_OK ||
            sqlite3_bind_int64(rng_stmt, 4, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
            (!cut_set.empty() && !BindText(rng_stmt, 5, cut_set))) {
          error_out = "failed binding bounded-width range query";
          return false;
        }
        const int rc = sqlite3_step(rng_stmt);
        if (rc == SQLITE_ROW) {
          found = true;
          is_revert = (sqlite3_column_int(rng_stmt, 6) != 0);
          win = ReadWinnerRow(rng_stmt, condition_type, timeline);
        } else if (rc != SQLITE_DONE) {
          error_out = std::string("bounded-width range query failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }
    }

    auto ensure_by_commit = [&]() -> bool {
      return EnsurePrepared(
          db,
          cache.stmt_bw_by_commit,
          "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
          "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
          "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
          "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
          "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
          "FROM cond_validity_windows w "
          "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
          "WHERE w.commit_seq = ?1 AND w.valid_from_ns <= ?2 "
          "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?2);",
          error_out);
    };

    if (tl_meta->use_segtree) {
      std::int32_t best_exc_rank = -1;
      if (tl_meta->seg_coords.size() >= 2U && utc_ns >= tl_meta->seg_coords.front() &&
          utc_ns < tl_meta->seg_coords.back()) {
        const auto it =
            std::upper_bound(tl_meta->seg_coords.begin(), tl_meta->seg_coords.end(), utc_ns);
        const std::size_t p =
            static_cast<std::size_t>((it - tl_meta->seg_coords.begin()) - 1);
        const std::size_t m_bins = tl_meta->seg_coords.size() - 1U;
        for (std::size_t idx = p + m_bins; idx > 0U; idx >>= 1U) {
          best_exc_rank = std::max(best_exc_rank, tl_meta->seg_cover[idx]);
        }
      }
      if (best_exc_rank >= 0) {
        if (!ensure_by_commit()) return false;
        const std::int64_t csq =
            tl_meta->seg_exc_commits[static_cast<std::size_t>(best_exc_rank)];
        ScopedStmtReset guard(cache.stmt_bw_by_commit.get());
        if (sqlite3_bind_int64(cache.stmt_bw_by_commit.get(), 1, static_cast<sqlite3_int64>(csq)) !=
                SQLITE_OK ||
            sqlite3_bind_int64(
                cache.stmt_bw_by_commit.get(), 2, static_cast<sqlite3_int64>(utc_ns)) !=
                SQLITE_OK) {
          error_out = "failed binding segtree exception commit query";
          return false;
        }
        const int rc = sqlite3_step(cache.stmt_bw_by_commit.get());
        if (rc == SQLITE_ROW) {
          const bool cand_rev = (sqlite3_column_int(cache.stmt_bw_by_commit.get(), 6) != 0);
          EffectiveWindow cand = ReadWinnerRow(cache.stmt_bw_by_commit.get(), condition_type, timeline);
          if (!found ||
              std::tie(cand.logical_seq, cand.origin_db_uuid, cand.origin_seq) >
                  std::tie(win.logical_seq, win.origin_db_uuid, win.origin_seq)) {
            found = true;
            is_revert = cand_rev;
            win = std::move(cand);
            win_exc_rank = best_exc_rank;
          }
        } else if (rc != SQLITE_DONE) {
          error_out = std::string("segtree commit step failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }
    } else if (!tl_meta->exc_commits.empty()) {
      if (!ensure_by_commit()) return false;
      for (const std::int64_t csq : tl_meta->exc_commits) {
        ScopedStmtReset guard(cache.stmt_bw_by_commit.get());
        if (sqlite3_bind_int64(cache.stmt_bw_by_commit.get(), 1, static_cast<sqlite3_int64>(csq)) !=
                SQLITE_OK ||
            sqlite3_bind_int64(
                cache.stmt_bw_by_commit.get(), 2, static_cast<sqlite3_int64>(utc_ns)) !=
                SQLITE_OK) {
          error_out = "failed binding exception commit query";
          return false;
        }
        const int rc = sqlite3_step(cache.stmt_bw_by_commit.get());
        if (rc == SQLITE_ROW) {
          const bool cand_rev = (sqlite3_column_int(cache.stmt_bw_by_commit.get(), 6) != 0);
          EffectiveWindow cand = ReadWinnerRow(cache.stmt_bw_by_commit.get(), condition_type, timeline);
          if (!found ||
              std::tie(cand.logical_seq, cand.origin_db_uuid, cand.origin_seq) >
                  std::tie(win.logical_seq, win.origin_db_uuid, win.origin_seq)) {
            found = true;
            is_revert = cand_rev;
            win = std::move(cand);
          }
        } else if (rc != SQLITE_DONE) {
          error_out = std::string("exception commit step failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }
    }

    auto seg_tighten_exc_bounds = [&](std::int32_t target_rank) {
      if (!tl_meta->use_segtree) return;
      if (!tl_meta->by_to_ns.empty() && floor_ns < utc_ns) {
        const auto it =
            std::upper_bound(tl_meta->by_to_ns.begin(), tl_meta->by_to_ns.end(), utc_ns);
        const std::size_t qr = static_cast<std::size_t>(it - tl_meta->by_to_ns.begin());
        if (qr > 0U && tl_meta->seg_to_tree[1] >= target_rank) {
          const std::size_t n_to = tl_meta->by_to_ns.size();
          auto find_last = [&](auto& self, std::size_t node, std::size_t nl,
                               std::size_t nr) -> std::size_t {
            if (nl >= qr || tl_meta->seg_to_tree[node] < target_rank) return n_to;
            if (nl + 1U == nr) return (nl < n_to) ? nl : n_to;
            const std::size_t mid = (nl + nr) >> 1U;
            const std::size_t r = self(self, (node << 1U) | 1U, mid, nr);
            if (r < n_to) return r;
            return self(self, node << 1U, nl, mid);
          };
          const std::size_t j = find_last(find_last, 1U, 0U, tl_meta->seg_to_p);
          if (j < n_to) {
            floor_ns = std::max(floor_ns, tl_meta->by_to_ns[j]);
          }
        }
      }
      if (!tl_meta->by_from_ns.empty()) {
        const auto it =
            std::upper_bound(tl_meta->by_from_ns.begin(), tl_meta->by_from_ns.end(), utc_ns);
        const std::size_t ql = static_cast<std::size_t>(it - tl_meta->by_from_ns.begin());
        const std::size_t n_from = tl_meta->by_from_ns.size();
        if (ql < n_from && tl_meta->seg_from_tree[1] >= target_rank) {
          auto find_first = [&](auto& self, std::size_t node, std::size_t nl,
                                std::size_t nr) -> std::size_t {
            if (nr <= ql || tl_meta->seg_from_tree[node] < target_rank) return n_from;
            if (nl + 1U == nr) return (nl < n_from) ? nl : n_from;
            const std::size_t mid = (nl + nr) >> 1U;
            const std::size_t l = self(self, node << 1U, nl, mid);
            if (l < n_from) return l;
            return self(self, (node << 1U) | 1U, mid, nr);
          };
          const std::size_t j = find_first(find_first, 1U, 0U, tl_meta->seg_from_p);
          if (j < n_from) {
            ceiling_ns = std::min(ceiling_ns, tl_meta->by_from_ns[j]);
          }
        }
      }
    };

    if (found) {
      floor_ns = std::max(floor_ns, win.raw_valid_from_ns);
      if (win.raw_valid_to_ns.has_value()) {
        ceiling_ns = std::min(ceiling_ns, *win.raw_valid_to_ns);
      }
      const bool at_max =
          tl_meta->has_max_prec &&
          std::tie(win.logical_seq, win.origin_db_uuid, win.origin_seq) >=
              std::tie(tl_meta->max_logical_seq, tl_meta->max_origin_db_uuid,
                       tl_meta->max_origin_seq);
      if (!at_max) {
        bool need_bounds_sql = !tl_meta->use_segtree;
        if (tl_meta->use_segtree) {
          if (tl_meta->has_bounds_trees && win_exc_rank >= 0) {
            const std::int32_t target_rank = win_exc_rank + 1;
            if (static_cast<std::size_t>(target_rank) < tl_meta->seg_exc_commits.size()) {
              seg_tighten_exc_bounds(target_rank);
            }
            need_bounds_sql =
                (tl_meta->max_width_ns >= 0 && tl_meta->has_max_narrow_prec &&
                 std::tie(win.logical_seq, win.origin_db_uuid, win.origin_seq) <
                     std::tie(tl_meta->max_narrow_logical_seq, tl_meta->max_narrow_origin_db_uuid,
                              tl_meta->max_narrow_origin_seq));
          } else {
            need_bounds_sql = true;
          }
        }

        if (need_bounds_sql) {
          if (floor_ns < utc_ns) {
            sqlite3_stmt* bf_stmt = nullptr;
            if (cut_set.empty()) {
              if (!EnsurePrepared(
                      db,
                      cache.stmt_bounds_floor_uncut,
                      "SELECT valid_to_ns FROM cond_validity_windows INDEXED BY idx_cond_windows_to "
                      "WHERE condition_type = ?1 AND timeline = ?2 "
                      "  AND valid_to_ns IS NOT NULL AND valid_to_ns > ?6 AND valid_to_ns <= ?7 "
                      "  AND (logical_seq > ?3 "
                      "       OR (logical_seq = ?3 AND origin_db_uuid > ?4) "
                      "       OR (logical_seq = ?3 AND origin_db_uuid = ?4 AND origin_seq > ?5)) "
                      "ORDER BY valid_to_ns DESC LIMIT 1;",
                      error_out)) {
                return false;
              }
              bf_stmt = cache.stmt_bounds_floor_uncut.get();
            } else {
              if (!EnsurePrepared(
                      db,
                      cache.stmt_bounds_floor_cut,
                      "SELECT w.valid_to_ns FROM cond_validity_windows w INDEXED BY idx_cond_windows_to "
                      "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                      "  AND w.valid_to_ns IS NOT NULL AND w.valid_to_ns > ?6 AND w.valid_to_ns <= ?7 "
                      "  AND (w.logical_seq > ?3 "
                      "       OR (w.logical_seq = ?3 AND w.origin_db_uuid > ?4) "
                      "       OR (w.logical_seq = ?3 AND w.origin_db_uuid = ?4 AND w.origin_seq > ?5)) "
                      "  AND w.origin_seq <= COALESCE("
                      "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                      "     WHERE c.condition_set = ?8 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                      "ORDER BY w.valid_to_ns DESC LIMIT 1;",
                      error_out)) {
                return false;
              }
              bf_stmt = cache.stmt_bounds_floor_cut.get();
            }
            ScopedStmtReset guard(bf_stmt);
            if (!BindText(bf_stmt, 1, condition_type) || !BindText(bf_stmt, 2, timeline) ||
                sqlite3_bind_int64(bf_stmt, 3, static_cast<sqlite3_int64>(win.logical_seq)) !=
                    SQLITE_OK ||
                !BindText(bf_stmt, 4, win.origin_db_uuid) ||
                sqlite3_bind_int64(bf_stmt, 5, static_cast<sqlite3_int64>(win.origin_seq)) !=
                    SQLITE_OK ||
                sqlite3_bind_int64(bf_stmt, 6, static_cast<sqlite3_int64>(floor_ns)) != SQLITE_OK ||
                sqlite3_bind_int64(bf_stmt, 7, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
                (!cut_set.empty() && !BindText(bf_stmt, 8, cut_set))) {
              error_out = "failed binding bounds floor query";
              return false;
            }
            const int brc = sqlite3_step(bf_stmt);
            if (brc == SQLITE_ROW && sqlite3_column_type(bf_stmt, 0) != SQLITE_NULL) {
              floor_ns =
                  std::max(floor_ns, static_cast<std::int64_t>(sqlite3_column_int64(bf_stmt, 0)));
            } else if (brc != SQLITE_ROW && brc != SQLITE_DONE) {
              error_out = std::string("bounds floor step failed: ") + sqlite3_errmsg(db);
              return false;
            }
          }
          {
            sqlite3_stmt* bc_stmt = nullptr;
            if (cut_set.empty()) {
              if (!EnsurePrepared(
                      db,
                      cache.stmt_bounds_ceil_uncut,
                      "SELECT valid_from_ns FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
                      "WHERE condition_type = ?1 AND timeline = ?2 "
                      "  AND valid_from_ns > ?6 AND valid_from_ns < ?7 "
                      "  AND (logical_seq > ?3 "
                      "       OR (logical_seq = ?3 AND origin_db_uuid > ?4) "
                      "       OR (logical_seq = ?3 AND origin_db_uuid = ?4 AND origin_seq > ?5)) "
                      "ORDER BY valid_from_ns ASC LIMIT 1;",
                      error_out)) {
                return false;
              }
              bc_stmt = cache.stmt_bounds_ceil_uncut.get();
            } else {
              if (!EnsurePrepared(
                      db,
                      cache.stmt_bounds_ceil_cut,
                      "SELECT w.valid_from_ns FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
                      "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
                      "  AND w.valid_from_ns > ?6 AND w.valid_from_ns < ?7 "
                      "  AND (w.logical_seq > ?3 "
                      "       OR (w.logical_seq = ?3 AND w.origin_db_uuid > ?4) "
                      "       OR (w.logical_seq = ?3 AND w.origin_db_uuid = ?4 AND w.origin_seq > ?5)) "
                      "  AND w.origin_seq <= COALESCE("
                      "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
                      "     WHERE c.condition_set = ?8 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
                      "ORDER BY w.valid_from_ns ASC LIMIT 1;",
                      error_out)) {
                return false;
              }
              bc_stmt = cache.stmt_bounds_ceil_cut.get();
            }
            ScopedStmtReset guard(bc_stmt);
            if (!BindText(bc_stmt, 1, condition_type) || !BindText(bc_stmt, 2, timeline) ||
                sqlite3_bind_int64(bc_stmt, 3, static_cast<sqlite3_int64>(win.logical_seq)) !=
                    SQLITE_OK ||
                !BindText(bc_stmt, 4, win.origin_db_uuid) ||
                sqlite3_bind_int64(bc_stmt, 5, static_cast<sqlite3_int64>(win.origin_seq)) !=
                    SQLITE_OK ||
                sqlite3_bind_int64(bc_stmt, 6, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
                sqlite3_bind_int64(bc_stmt, 7, static_cast<sqlite3_int64>(ceiling_ns)) !=
                    SQLITE_OK ||
                (!cut_set.empty() && !BindText(bc_stmt, 8, cut_set))) {
              error_out = "failed binding bounds ceil query";
              return false;
            }
            const int brc = sqlite3_step(bc_stmt);
            if (brc == SQLITE_ROW && sqlite3_column_type(bc_stmt, 0) != SQLITE_NULL) {
              ceiling_ns =
                  std::min(ceiling_ns, static_cast<std::int64_t>(sqlite3_column_int64(bc_stmt, 0)));
            } else if (brc != SQLITE_ROW && brc != SQLITE_DONE) {
              error_out = std::string("bounds ceil step failed: ") + sqlite3_errmsg(db);
              return false;
            }
          }
        }
      }

      if (is_revert) {
        hit_revert_out = true;
        return true;
      }
      win.from_ns = floor_ns;
      win.to_ns = ceiling_ns;
      winner_out = std::move(win);
      return true;
    }

    // Gap at utc_ns on bounded-width timeline: update floor/ceiling in O(log N) and fall through!
    if (tl_meta->use_segtree && tl_meta->has_bounds_trees) {
      seg_tighten_exc_bounds(0);
      if (tl_meta->max_width_ns < 0) {
        return true;
      }
    }
    sqlite3_stmt* fl_stmt = nullptr;
    sqlite3_stmt* ce_stmt = nullptr;
    if (cut_set.empty()) {
      if (!EnsurePrepared(
              db,
              cache.stmt_empty_floor_uncut,
              "SELECT valid_to_ns FROM cond_validity_windows INDEXED BY idx_cond_windows_to "
              "WHERE condition_type = ?1 AND timeline = ?2 "
              "  AND valid_to_ns IS NOT NULL AND valid_to_ns <= ?3 "
              "ORDER BY valid_to_ns DESC LIMIT 1;",
              error_out) ||
          !EnsurePrepared(
              db,
              cache.stmt_empty_ceil_uncut,
              "SELECT valid_from_ns FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
              "WHERE condition_type = ?1 AND timeline = ?2 AND valid_from_ns > ?3 "
              "ORDER BY valid_from_ns ASC LIMIT 1;",
              error_out)) {
        return false;
      }
      fl_stmt = cache.stmt_empty_floor_uncut.get();
      ce_stmt = cache.stmt_empty_ceil_uncut.get();
    } else {
      if (!EnsurePrepared(
              db,
              cache.stmt_empty_floor_cut,
              "SELECT w.valid_to_ns FROM cond_validity_windows w INDEXED BY idx_cond_windows_to "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
              "  AND w.valid_to_ns IS NOT NULL AND w.valid_to_ns <= ?3 "
              "  AND w.origin_seq <= COALESCE("
              "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
              "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
              "ORDER BY w.valid_to_ns DESC LIMIT 1;",
              error_out) ||
          !EnsurePrepared(
              db,
              cache.stmt_empty_ceil_cut,
              "SELECT w.valid_from_ns FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns > ?3 "
              "  AND w.origin_seq <= COALESCE("
              "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
              "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
              "ORDER BY w.valid_from_ns ASC LIMIT 1;",
              error_out)) {
        return false;
      }
      fl_stmt = cache.stmt_empty_floor_cut.get();
      ce_stmt = cache.stmt_empty_ceil_cut.get();
    }
    {
      ScopedStmtReset guard(fl_stmt);
      if (!BindText(fl_stmt, 1, condition_type) || !BindText(fl_stmt, 2, timeline) ||
          sqlite3_bind_int64(fl_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
          (!cut_set.empty() && !BindText(fl_stmt, 4, cut_set))) {
        error_out = "failed binding empty floor query";
        return false;
      }
      const int rc = sqlite3_step(fl_stmt);
      if (rc == SQLITE_ROW && sqlite3_column_type(fl_stmt, 0) != SQLITE_NULL) {
        floor_ns = std::max(floor_ns, static_cast<std::int64_t>(sqlite3_column_int64(fl_stmt, 0)));
      } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        error_out = std::string("empty floor query failed: ") + sqlite3_errmsg(db);
        return false;
      }
    }
    {
      ScopedStmtReset guard(ce_stmt);
      if (!BindText(ce_stmt, 1, condition_type) || !BindText(ce_stmt, 2, timeline) ||
          sqlite3_bind_int64(ce_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
          (!cut_set.empty() && !BindText(ce_stmt, 4, cut_set))) {
        error_out = "failed binding empty ceiling query";
        return false;
      }
      const int rc = sqlite3_step(ce_stmt);
      if (rc == SQLITE_ROW && sqlite3_column_type(ce_stmt, 0) != SQLITE_NULL) {
        ceiling_ns =
            std::min(ceiling_ns, static_cast<std::int64_t>(sqlite3_column_int64(ce_stmt, 0)));
      } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        error_out = std::string("empty ceiling query failed: ") + sqlite3_errmsg(db);
        return false;
      }
    }
    return true;
  }

  // General exact Lamport precedence path (uncut vs vector-cut).
  sqlite3_stmt* win_stmt = nullptr;
  if (cut_set.empty()) {
    if (!EnsurePrepared(
            db,
            cache.stmt_winner_uncut,
            "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
            "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
            "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
            "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
            "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
            "FROM cond_validity_windows w INDEXED BY idx_cond_windows_prec "
            "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
            "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
            "  AND w.valid_from_ns <= ?3 "
            "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?3) "
            "ORDER BY w.logical_seq DESC, w.origin_db_uuid DESC, w.origin_seq DESC "
            "LIMIT 1;",
            error_out)) {
      return false;
    }
    win_stmt = cache.stmt_winner_uncut.get();
  } else {
    if (!EnsurePrepared(
            db,
            cache.stmt_winner_cut,
            "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
            "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
            "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
            "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
            "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
            "FROM cond_validity_windows w INDEXED BY idx_cond_windows_prec "
            "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
            "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
            "  AND w.valid_from_ns <= ?3 "
            "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?3) "
            "  AND w.origin_seq <= COALESCE("
            "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
            "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0) "
            "ORDER BY w.logical_seq DESC, w.origin_db_uuid DESC, w.origin_seq DESC "
            "LIMIT 1;",
            error_out)) {
      return false;
    }
    win_stmt = cache.stmt_winner_cut.get();
  }

  bool found = false;
  bool is_revert = false;
  EffectiveWindow win{};
  {
    ScopedStmtReset guard(win_stmt);
    if (!BindText(win_stmt, 1, condition_type) || !BindText(win_stmt, 2, timeline) ||
        sqlite3_bind_int64(win_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
        (!cut_set.empty() && !BindText(win_stmt, 4, cut_set))) {
      error_out = "failed binding winner query";
      return false;
    }
    const int rc = sqlite3_step(win_stmt);
    if (rc == SQLITE_ROW) {
      found = true;
      is_revert = (sqlite3_column_int(win_stmt, 6) != 0);
      win = ReadWinnerRow(win_stmt, condition_type, timeline);
    } else if (rc != SQLITE_DONE) {
      error_out = std::string("winner query failed: ") + sqlite3_errmsg(db);
      return false;
    }
  }

  if (found) {
    floor_ns = std::max(floor_ns, win.raw_valid_from_ns);
    if (win.raw_valid_to_ns.has_value()) {
      ceiling_ns = std::min(ceiling_ns, *win.raw_valid_to_ns);
    }

    sqlite3_stmt* bnd_stmt = nullptr;
    if (cut_set.empty()) {
      if (!EnsurePrepared(
              db,
              cache.stmt_bounds_uncut,
              "SELECT "
              "  MAX(CASE WHEN valid_to_ns IS NOT NULL AND valid_to_ns <= ?6 THEN valid_to_ns END), "
              "  MIN(CASE WHEN valid_from_ns > ?6 THEN valid_from_ns END) "
              "FROM cond_validity_windows INDEXED BY idx_cond_windows_prec "
              "WHERE condition_type = ?1 AND timeline = ?2 "
              "  AND logical_seq >= ?3 "
              "  AND (logical_seq > ?3 "
              "       OR (logical_seq = ?3 AND origin_db_uuid > ?4) "
              "       OR (logical_seq = ?3 AND origin_db_uuid = ?4 AND origin_seq > ?5));",
              error_out)) {
        return false;
      }
      bnd_stmt = cache.stmt_bounds_uncut.get();
    } else {
      if (!EnsurePrepared(
              db,
              cache.stmt_bounds_cut,
              "SELECT "
              "  MAX(CASE WHEN w.valid_to_ns IS NOT NULL AND w.valid_to_ns <= ?6 THEN w.valid_to_ns END), "
              "  MIN(CASE WHEN w.valid_from_ns > ?6 THEN w.valid_from_ns END) "
              "FROM cond_validity_windows w INDEXED BY idx_cond_windows_prec "
              "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
              "  AND w.logical_seq >= ?3 "
              "  AND (w.logical_seq > ?3 "
              "       OR (w.logical_seq = ?3 AND w.origin_db_uuid > ?4) "
              "       OR (w.logical_seq = ?3 AND w.origin_db_uuid = ?4 AND w.origin_seq > ?5)) "
              "  AND w.origin_seq <= COALESCE("
              "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
              "     WHERE c.condition_set = ?7 AND c.origin_db_uuid = w.origin_db_uuid), 0);",
              error_out)) {
        return false;
      }
      bnd_stmt = cache.stmt_bounds_cut.get();
    }

    ScopedStmtReset guard(bnd_stmt);
    if (!BindText(bnd_stmt, 1, condition_type) || !BindText(bnd_stmt, 2, timeline) ||
        sqlite3_bind_int64(bnd_stmt, 3, static_cast<sqlite3_int64>(win.logical_seq)) !=
            SQLITE_OK ||
        !BindText(bnd_stmt, 4, win.origin_db_uuid) ||
        sqlite3_bind_int64(bnd_stmt, 5, static_cast<sqlite3_int64>(win.origin_seq)) != SQLITE_OK ||
        sqlite3_bind_int64(bnd_stmt, 6, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
        (!cut_set.empty() && !BindText(bnd_stmt, 7, cut_set))) {
      error_out = "failed binding bounds query";
      return false;
    }
    const int brc = sqlite3_step(bnd_stmt);
    if (brc == SQLITE_ROW) {
      if (sqlite3_column_type(bnd_stmt, 0) != SQLITE_NULL) {
        floor_ns = std::max(floor_ns, static_cast<std::int64_t>(sqlite3_column_int64(bnd_stmt, 0)));
      }
      if (sqlite3_column_type(bnd_stmt, 1) != SQLITE_NULL) {
        ceiling_ns =
            std::min(ceiling_ns, static_cast<std::int64_t>(sqlite3_column_int64(bnd_stmt, 1)));
      }
    } else if (brc != SQLITE_DONE) {
      error_out = std::string("bounds query failed: ") + sqlite3_errmsg(db);
      return false;
    }

    if (is_revert) {
      hit_revert_out = true;
      return true;
    }
    win.from_ns = floor_ns;
    win.to_ns = ceiling_ns;
    winner_out = std::move(win);
    return true;
  }

  // Empty at utc_ns in this timeline: clamp floor and ceiling across all cut-visible rows.
  sqlite3_stmt* fl_stmt = nullptr;
  sqlite3_stmt* ce_stmt = nullptr;
  if (cut_set.empty()) {
    if (!EnsurePrepared(
            db,
            cache.stmt_empty_floor_uncut,
            "SELECT MAX(valid_to_ns) FROM cond_validity_windows INDEXED BY idx_cond_windows_to "
            "WHERE condition_type = ?1 AND timeline = ?2 "
            "  AND valid_to_ns IS NOT NULL AND valid_to_ns <= ?3;",
            error_out) ||
        !EnsurePrepared(
            db,
            cache.stmt_empty_ceil_uncut,
            "SELECT MIN(valid_from_ns) FROM cond_validity_windows INDEXED BY idx_cond_windows_from "
            "WHERE condition_type = ?1 AND timeline = ?2 AND valid_from_ns > ?3;",
            error_out)) {
      return false;
    }
    fl_stmt = cache.stmt_empty_floor_uncut.get();
    ce_stmt = cache.stmt_empty_ceil_uncut.get();
  } else {
    if (!EnsurePrepared(
            db,
            cache.stmt_empty_floor_cut,
            "SELECT MAX(w.valid_to_ns) FROM cond_validity_windows w INDEXED BY idx_cond_windows_to "
            "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
            "  AND w.valid_to_ns IS NOT NULL AND w.valid_to_ns <= ?3 "
            "  AND w.origin_seq <= COALESCE("
            "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
            "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0);",
            error_out) ||
        !EnsurePrepared(
            db,
            cache.stmt_empty_ceil_cut,
            "SELECT MIN(w.valid_from_ns) FROM cond_validity_windows w INDEXED BY idx_cond_windows_from "
            "WHERE w.condition_type = ?1 AND w.timeline = ?2 AND w.valid_from_ns > ?3 "
            "  AND w.origin_seq <= COALESCE("
            "    (SELECT c.max_origin_seq FROM cond_set_cuts c "
            "     WHERE c.condition_set = ?4 AND c.origin_db_uuid = w.origin_db_uuid), 0);",
            error_out)) {
      return false;
    }
    fl_stmt = cache.stmt_empty_floor_cut.get();
    ce_stmt = cache.stmt_empty_ceil_cut.get();
  }

  {
    ScopedStmtReset guard(fl_stmt);
    if (!BindText(fl_stmt, 1, condition_type) || !BindText(fl_stmt, 2, timeline) ||
        sqlite3_bind_int64(fl_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
        (!cut_set.empty() && !BindText(fl_stmt, 4, cut_set))) {
      error_out = "failed binding empty floor query";
      return false;
    }
    const int rc = sqlite3_step(fl_stmt);
    if (rc == SQLITE_ROW && sqlite3_column_type(fl_stmt, 0) != SQLITE_NULL) {
      floor_ns = std::max(floor_ns, static_cast<std::int64_t>(sqlite3_column_int64(fl_stmt, 0)));
    } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
      error_out = std::string("empty floor query failed: ") + sqlite3_errmsg(db);
      return false;
    }
  }
  {
    ScopedStmtReset guard(ce_stmt);
    if (!BindText(ce_stmt, 1, condition_type) || !BindText(ce_stmt, 2, timeline) ||
        sqlite3_bind_int64(ce_stmt, 3, static_cast<sqlite3_int64>(utc_ns)) != SQLITE_OK ||
        (!cut_set.empty() && !BindText(ce_stmt, 4, cut_set))) {
      error_out = "failed binding empty ceiling query";
      return false;
    }
    const int rc = sqlite3_step(ce_stmt);
    if (rc == SQLITE_ROW && sqlite3_column_type(ce_stmt, 0) != SQLITE_NULL) {
      ceiling_ns =
          std::min(ceiling_ns, static_cast<std::int64_t>(sqlite3_column_int64(ce_stmt, 0)));
    } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
      error_out = std::string("empty ceiling query failed: ") + sqlite3_errmsg(db);
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ResolveChainRaw(sqlite3* db,
                                   ResolverStmtCache& cache,
                                   std::string_view condition_type,
                                   const std::vector<std::pair<std::string, std::string>>& chain,
                                   std::string_view cut_set,
                                   std::int64_t utc_ns,
                                   ResolvedRaw& out,
                                   std::string& error_out) {
  out = ResolvedRaw{};
  std::int64_t floor_ns = 0;
  std::int64_t ceiling_ns = kOpenEndedValidToNs;

  for (const auto& [tl, policy] : chain) {
    bool hit_revert = false;
    std::optional<EffectiveWindow> winner;
    if (!ResolveSingleLevel(db,
                            cache,
                            condition_type,
                            tl,
                            policy,
                            cut_set,
                            utc_ns,
                            floor_ns,
                            ceiling_ns,
                            hit_revert,
                            winner,
                            error_out)) {
      return false;
    }
    if (winner.has_value()) {
      out.window = std::move(winner);
      out.floor_ns = floor_ns;
      out.ceiling_ns = ceiling_ns;
      return true;
    }
    // Either empty at utc_ns or hit_revert -> fall through to parent timeline with clamped bounds.
  }

  out.window = std::nullopt;
  out.floor_ns = floor_ns;
  out.ceiling_ns = ceiling_ns;
  return true;
}

[[nodiscard]] bool BuildTimelineChain(sqlite3* db,
                                      ResolverStmtCache& cache,
                                      std::string_view condition_type,
                                      std::string_view timeline_or_set,
                                      bool is_condition_set,
                                      const ChainCacheEntry*& entry_out,
                                      std::string& error_out) {
  entry_out = nullptr;

  if (!EnsurePrepared(db, cache.stmt_data_version, "PRAGMA data_version;", error_out)) {
    return false;
  }
  std::int64_t dv = 0;
  {
    ScopedStmtReset guard(cache.stmt_data_version.get());
    if (sqlite3_step(cache.stmt_data_version.get()) == SQLITE_ROW) {
      dv = static_cast<std::int64_t>(sqlite3_column_int64(cache.stmt_data_version.get(), 0));
    }
  }
  const int tc = sqlite3_total_changes(db);

  cache.tmp_key.clear();
  cache.tmp_key.reserve(condition_type.size() + timeline_or_set.size() + 4U);
  cache.tmp_key.append(condition_type);
  cache.tmp_key.push_back('\0');
  cache.tmp_key.append(timeline_or_set);
  cache.tmp_key.push_back('\0');
  cache.tmp_key.push_back(is_condition_set ? '1' : '0');

  if (const auto cit = cache.chain_cache.find(cache.tmp_key);
      cit != cache.chain_cache.end() && cit->second.data_version == dv &&
      cit->second.total_changes == tc) {
    entry_out = &cit->second;
    return true;
  }

  ChainCacheEntry entry{};
  entry.data_version = dv;
  entry.total_changes = tc;

  std::string leaf_tl;
  bool latest_reconciled_fallback = false;

  if (!is_condition_set) {
    leaf_tl = std::string(timeline_or_set);
  } else if (timeline_or_set == kConditionSetLiveOnline) {
    leaf_tl = kTimelineOnline;
  } else {
    const bool allow_latest_reconciled_fallback =
        (timeline_or_set == kConditionSetLatestReconciled);
    if (!EnsurePrepared(
            db,
            cache.stmt_cond_set,
            "SELECT locked FROM cond_sets WHERE condition_set = ?1;",
            error_out)) {
      return false;
    }
    bool locked = false;
    bool found_set = false;
    {
      ScopedStmtReset guard(cache.stmt_cond_set.get());
      if (!BindText(cache.stmt_cond_set.get(), 1, timeline_or_set)) {
        error_out = "failed binding condition_set lookup";
        return false;
      }
      const int rc = sqlite3_step(cache.stmt_cond_set.get());
      if (rc == SQLITE_ROW) {
        found_set = true;
        locked = (sqlite3_column_int(cache.stmt_cond_set.get(), 0) != 0);
      } else if (rc != SQLITE_DONE) {
        error_out = std::string("condition_set lookup failed: ") + sqlite3_errmsg(db);
        return false;
      }
    }

    if (!found_set) {
      if (allow_latest_reconciled_fallback) {
        leaf_tl = kTimelineReconciled;
        latest_reconciled_fallback = true;
      } else {
        error_out = "unknown condition_set: " + std::string(timeline_or_set);
        return false;
      }
    } else {
      if (!EnsurePrepared(
              db,
              cache.stmt_cond_set_member,
              "SELECT timeline FROM cond_set_members "
              "WHERE condition_set = ?1 AND condition_type = ?2;",
              error_out)) {
        return false;
      }
      bool found_member = false;
      {
        ScopedStmtReset guard(cache.stmt_cond_set_member.get());
        if (!BindText(cache.stmt_cond_set_member.get(), 1, timeline_or_set) ||
            !BindText(cache.stmt_cond_set_member.get(), 2, condition_type)) {
          error_out = "failed binding cond_set_members lookup";
          return false;
        }
        const int rc = sqlite3_step(cache.stmt_cond_set_member.get());
        if (rc == SQLITE_ROW) {
          found_member = true;
          leaf_tl = ColText(cache.stmt_cond_set_member.get(), 0);
        } else if (rc != SQLITE_DONE) {
          error_out = std::string("cond_set_members lookup failed: ") + sqlite3_errmsg(db);
          return false;
        }
      }
      if (!found_member) {
        if (allow_latest_reconciled_fallback) {
          leaf_tl = kTimelineReconciled;
          latest_reconciled_fallback = true;
        } else {
          entry.missing_member = true;
          auto [ins_it, _] = cache.chain_cache.insert_or_assign(cache.tmp_key, std::move(entry));
          entry_out = &ins_it->second;
          return true;
        }
      } else {
        if (allow_latest_reconciled_fallback) {
          latest_reconciled_fallback = true;
        }
        if (locked) {
          entry.cut_set = std::string(timeline_or_set);
        }
      }
    }
  }

  // Walk at most 1 hop (`leaf_tl` -> `parent_timeline`).
  bool exists = false;
  std::optional<std::string> parent;
  std::string policy;
  if (!QueryTimelineMeta(
          db, cache, condition_type, leaf_tl, exists, parent, policy, error_out)) {
    return false;
  }

  if (!exists) {
    if (latest_reconciled_fallback) {
      bool online_exists = false;
      std::optional<std::string> online_parent;
      std::string online_policy;
      if (!QueryTimelineMeta(db,
                             cache,
                             condition_type,
                             kTimelineOnline,
                             online_exists,
                             online_parent,
                             online_policy,
                             error_out)) {
        return false;
      }
      if (online_exists) {
        entry.chain.emplace_back(kTimelineOnline, online_policy);
      } else {
        entry.missing_member = true;
      }
      auto [ins_it, _] = cache.chain_cache.insert_or_assign(cache.tmp_key, std::move(entry));
      entry_out = &ins_it->second;
      return true;
    }
    entry.missing_member = true;
    auto [ins_it, _] = cache.chain_cache.insert_or_assign(cache.tmp_key, std::move(entry));
    entry_out = &ins_it->second;
    return true;
  }

  entry.chain.emplace_back(leaf_tl, policy);
  std::optional<std::string> effective_parent = parent;
  if (!effective_parent.has_value() && latest_reconciled_fallback && leaf_tl != kTimelineOnline) {
    effective_parent = std::string(kTimelineOnline);
  }
  if (effective_parent.has_value() && *effective_parent != leaf_tl) {
    bool p_exists = false;
    std::optional<std::string> p_parent;
    std::string p_policy;
    if (!QueryTimelineMeta(
            db, cache, condition_type, *effective_parent, p_exists, p_parent, p_policy, error_out)) {
      return false;
    }
    if (p_exists) {
      entry.chain.emplace_back(*effective_parent, p_policy);
    }
  }
  auto [ins_it, _] = cache.chain_cache.insert_or_assign(cache.tmp_key, std::move(entry));
  entry_out = &ins_it->second;
  return true;
}

[[nodiscard]] bool SameWinnerIdentity(const EffectiveWindow& a,
                                      const EffectiveWindow& b) noexcept {
  return a.origin_db_uuid == b.origin_db_uuid && a.origin_seq == b.origin_seq;
}

[[nodiscard]] std::map<std::string, std::string> ExtractUpstreamConditions(
    std::string_view calib_json_str) {
  std::map<std::string, std::string> out;
  if (calib_json_str.empty() || calib_json_str == "{}") {
    return out;
  }
  const auto parsed = nlohmann::json::parse(calib_json_str, nullptr, false);
  if (!parsed.is_object()) {
    return out;
  }
  auto inputs_it = parsed.find("inputs");
  if (inputs_it == parsed.end() || !inputs_it->is_object()) {
    return out;
  }
  auto up_it = inputs_it->find("upstream_conditions");
  if (up_it == inputs_it->end() || !up_it->is_object()) {
    return out;
  }
  for (auto it = up_it->begin(); it != up_it->end(); ++it) {
    if (it.value().is_string()) {
      out[it.key()] = it.value().get<std::string>();
    }
  }
  return out;
}

[[nodiscard]] bool JsonDiscreteFieldsEqual(const nlohmann::json& a,
                                           const nlohmann::json& b) {
  if (a.type() != b.type()) {
    // Allow integer vs float type variations only if both are numbers? No, keep strict for discrete.
    if (a.is_number_float() && b.is_number_float()) {
      return true;
    }
    return false;
  }
  if (a.is_boolean() || a.is_string()) {
    return a == b;
  }
  if (a.is_number_integer() || a.is_number_unsigned()) {
    return a == b;
  }
  if (a.is_number_float()) {
    return true;
  }
  if (a.is_object()) {
    for (auto it = a.begin(); it != a.end(); ++it) {
      auto bit = b.find(it.key());
      if (bit == b.end()) {
        if (it.value().is_boolean() || it.value().is_string() ||
            it.value().is_number_integer() || it.value().is_number_unsigned()) {
          return false;
        }
        continue;
      }
      if (!JsonDiscreteFieldsEqual(it.value(), *bit)) {
        return false;
      }
    }
    for (auto bit = b.begin(); bit != b.end(); ++bit) {
      if (!a.contains(bit.key())) {
        if (bit.value().is_boolean() || bit.value().is_string() ||
            bit.value().is_number_integer() || bit.value().is_number_unsigned()) {
          return false;
        }
      }
    }
    return true;
  }
  if (a.is_array()) {
    // Arrays of numbers (e.g., q_xyzw, cov_rp_rad2, chamber_mesh_hv_v) are continuous axes;
    // arrays of objects/strings/booleans are compared elementwise.
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i) {
      if (!JsonDiscreteFieldsEqual(a[i], b[i])) {
        return false;
      }
    }
    return true;
  }
  return true;
}

[[nodiscard]] bool LoadPayloadRawAndDecode(sqlite3* db,
                                           ResolverStmtCache& cache,
                                           std::string_view condition_type,
                                           std::string_view sha256,
                                           std::string_view calib_json,
                                           PayloadFormat& fmt_out,
                                           std::string& json_text_out,
                                           ConditionDocument& doc_out,
                                           bool decode_doc,
                                           std::string& error_out) {
  json_text_out.clear();
  if (!EnsurePrepared(
          db,
          cache.stmt_payload_blob,
          "SELECT payload_format, payload_blob, meta_json, schema_id "
          "FROM cond_payloads WHERE sha256 = ?1;",
          error_out)) {
    return false;
  }
  ScopedStmtReset guard(cache.stmt_payload_blob.get());
  if (!BindText(cache.stmt_payload_blob.get(), 1, sha256)) {
    error_out = "failed binding payload sha256";
    return false;
  }
  const int rc = sqlite3_step(cache.stmt_payload_blob.get());
  if (rc != SQLITE_ROW) {
    error_out = "payload not found: " + std::string(sha256);
    return false;
  }
  const std::string fmt_str = ColText(cache.stmt_payload_blob.get(), 0);
  if (!ParsePayloadFormat(fmt_str, fmt_out)) {
    error_out = "unknown payload_format: " + fmt_str;
    return false;
  }
  const void* blob_ptr = sqlite3_column_blob(cache.stmt_payload_blob.get(), 1);
  const int blob_len = sqlite3_column_bytes(cache.stmt_payload_blob.get(), 1);
  const std::string_view blob_view(
      (blob_ptr != nullptr && blob_len > 0) ? static_cast<const char*>(blob_ptr) : "",
      static_cast<std::size_t>(std::max(0, blob_len)));
  const std::string meta_json = ColText(cache.stmt_payload_blob.get(), 2);
  const std::string schema_id = ColText(cache.stmt_payload_blob.get(), 3);

  if (decode_doc) {
    return DecodeDbPayload(condition_type,
                           schema_id,
                           fmt_out,
                           blob_view,
                           meta_json,
                           calib_json.empty() ? std::string_view("{}") : calib_json,
                           doc_out,
                           error_out);
  }

  if (fmt_out == PayloadFormat::kJson) {
    json_text_out.assign(blob_view.data(), blob_view.size());
    return true;
  }
  if (fmt_out == PayloadFormat::kJsonZst) {
    std::vector<unsigned char> raw;
    if (!DecompressZstdBounded(blob_view, kMaxPayloadDecompressBytes, raw, error_out)) {
      return false;
    }
    json_text_out.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    return true;
  }
  return true;
}

}  // namespace

bool ListWindowsInRangeImpl(sqlite3* db,
                            ResolverStmtCache& /*cache*/,
                            std::string_view condition_type,
                            std::string_view timeline,
                            std::int64_t from_ns,
                            std::int64_t to_ns,
                            const std::map<std::string, std::uint64_t>* vector_cut,
                            std::vector<EffectiveWindow>& out,
                            std::string& error_out) {
  out.clear();
  if (to_ns <= from_ns) {
    return true;
  }

  UniqueSqliteStmt stmt;
  if (!PrepareStmt(
          db,
          "SELECT w.origin_db_uuid, w.origin_seq, w.logical_seq, w.valid_from_ns, "
          "w.valid_to_ns, w.is_epoch_promotion, w.is_revert_to_parent, w.epoch_id, "
          "w.payload_sha256, w.clock_quality, w.committed_utc_ns, w.source_run_id, "
          "w.campaign_id, w.author, w.calibration_json, COALESCE(p.schema_id, ''), "
          "COALESCE(p.pedigree, 'CALIBRATED'), w.boot_session_seq "
          "FROM cond_validity_windows w "
          "LEFT JOIN cond_payloads p ON p.sha256 = w.payload_sha256 "
          "WHERE w.condition_type = ?1 AND w.timeline = ?2 "
          "  AND w.valid_from_ns < ?4 "
          "  AND (w.valid_to_ns IS NULL OR w.valid_to_ns > ?3) "
          "ORDER BY w.valid_from_ns ASC, w.logical_seq ASC, w.origin_db_uuid ASC, w.origin_seq ASC;",
          stmt,
          error_out)) {
    return false;
  }
  ScopedStmtReset guard(stmt.get());
  if (!BindText(stmt.get(), 1, condition_type) || !BindText(stmt.get(), 2, timeline) ||
      sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(from_ns)) != SQLITE_OK ||
      sqlite3_bind_int64(stmt.get(), 4, static_cast<sqlite3_int64>(to_ns)) != SQLITE_OK) {
    error_out = "failed binding ListWindowsInRange";
    return false;
  }

  while (true) {
    const int rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) {
      break;
    }
    if (rc != SQLITE_ROW) {
      error_out = std::string("ListWindowsInRange failed: ") + sqlite3_errmsg(db);
      return false;
    }
    EffectiveWindow w = ReadWinnerRow(stmt.get(), condition_type, timeline);
    if (vector_cut != nullptr) {
      const auto it = vector_cut->find(w.origin_db_uuid);
      const std::uint64_t max_seq = (it != vector_cut->end()) ? it->second : 0U;
      if (w.origin_seq > max_seq) {
        continue;
      }
    }
    out.push_back(std::move(w));
  }
  return true;
}

bool ResolveImpl(sqlite3* db,
                 ResolverStmtCache& cache,
                 std::string_view condition_type,
                 std::string_view timeline_or_set,
                 bool is_condition_set,
                 std::int64_t utc_ns,
                 std::optional<EffectiveWindow>& out,
                 std::string& error_out) {
  out = std::nullopt;
  if (utc_ns < 0) {
    return true;
  }

  const ChainCacheEntry* chain_entry = nullptr;
  if (!BuildTimelineChain(db,
                          cache,
                          condition_type,
                          timeline_or_set,
                          is_condition_set,
                          chain_entry,
                          error_out)) {
    return false;
  }
  if (chain_entry == nullptr || chain_entry->missing_member || chain_entry->chain.empty()) {
    return true;
  }
  const auto& chain = chain_entry->chain;
  const auto& cut_set = chain_entry->cut_set;

  ResolvedRaw center;
  if (!ResolveChainRaw(db, cache, condition_type, chain, cut_set, utc_ns, center, error_out)) {
    return false;
  }
  if (!center.window.has_value()) {
    return true;
  }

  // Same-winner coalescing is only needed when a child timeline can overlay/revert a parent
  // and the raw row itself extends beyond the clamped [floor_ns, ceiling_ns) bounds.
  if (chain.size() > 1U) {
    std::int64_t coalesced_from = center.floor_ns;
    std::int64_t coalesced_to = center.ceiling_ns;
    const std::int64_t raw_from = center.window->raw_valid_from_ns;
    const std::int64_t raw_to = center.window->raw_valid_to_ns.value_or(kOpenEndedValidToNs);

    while (coalesced_to < raw_to) {
      ResolvedRaw probe;
      if (!ResolveChainRaw(
              db, cache, condition_type, chain, cut_set, coalesced_to, probe, error_out)) {
        return false;
      }
      if (!probe.window.has_value() || !SameWinnerIdentity(*probe.window, *center.window)) {
        break;
      }
      if (probe.ceiling_ns <= coalesced_to) {
        break;
      }
      coalesced_to = probe.ceiling_ns;
    }

    while (coalesced_from > raw_from) {
      ResolvedRaw probe;
      if (!ResolveChainRaw(
              db, cache, condition_type, chain, cut_set, coalesced_from - 1, probe, error_out)) {
        return false;
      }
      if (!probe.window.has_value() || !SameWinnerIdentity(*probe.window, *center.window)) {
        break;
      }
      if (probe.floor_ns >= coalesced_from) {
        break;
      }
      coalesced_from = probe.floor_ns;
    }

    center.window->from_ns = coalesced_from;
    center.window->to_ns = coalesced_to;
  }

  out = std::move(center.window);
  return true;
}

bool ResolveBracketedImpl(sqlite3* db,
                          ResolverStmtCache& cache,
                          std::string_view condition_type,
                          std::string_view timeline_or_set,
                          bool is_condition_set,
                          std::int64_t utc_ns,
                          std::int64_t max_interp_gap_ns,
                          std::optional<BracketedWindows>& out,
                          std::string& error_out) {
  out = std::nullopt;

  std::optional<EffectiveWindow> before_opt;
  if (!ResolveImpl(
          db, cache, condition_type, timeline_or_set, is_condition_set, utc_ns, before_opt, error_out)) {
    return false;
  }
  if (!before_opt.has_value()) {
    return true;
  }

  BracketedWindows bw{};
  bw.before = std::move(*before_opt);
  bw.can_interpolate = false;

  if (bw.before.to_ns == kOpenEndedValidToNs) {
    bw.clamp_reason = "open_ended_tail";
    out = std::move(bw);
    return true;
  }

  std::optional<EffectiveWindow> after_opt;
  if (!ResolveImpl(db,
                   cache,
                   condition_type,
                   timeline_or_set,
                   is_condition_set,
                   bw.before.to_ns,
                   after_opt,
                   error_out)) {
    return false;
  }
  if (!after_opt.has_value()) {
    bw.clamp_reason = "no_next_window";
    out = std::move(bw);
    return true;
  }
  bw.after = std::move(*after_opt);

  // Barrier 1: Both endpoints must be unclipped point-sample knots (never boxcar backfills or epoch promotions).
  if (bw.before.is_epoch_promotion || bw.after->is_epoch_promotion) {
    bw.clamp_reason = "epoch_promotion_boundary";
    out = std::move(bw);
    return true;
  }
  if (!bw.before.is_point_sample() || !bw.after->is_point_sample()) {
    bw.clamp_reason = "non_point_sample_window";
    out = std::move(bw);
    return true;
  }

  // Barrier 2: Positive gap within max_interp_gap_ns.
  const std::int64_t dt = bw.after->from_ns - bw.before.from_ns;
  if (max_interp_gap_ns <= 0 || dt <= 0 || dt > max_interp_gap_ns) {
    bw.clamp_reason = (max_interp_gap_ns <= 0) ? "interp_disabled" : "interp_gap_exceeded";
    out = std::move(bw);
    return true;
  }

  // Barrier 3: Matching epoch_id, clock_quality continuity across holdover transitions,
  // and upstream_conditions SHAs in calibration_json (+ epoch_dependencies).
  if (bw.before.epoch_id != bw.after->epoch_id) {
    bw.clamp_reason = "epoch_id_mismatch";
    out = std::move(bw);
    return true;
  }
  {
    const bool before_holdover =
        (bw.before.clock_quality == ToString(ClockQuality::kUnsyncedHoldover) ||
         bw.before.clock_quality == ToString(ClockQuality::kRtcHoldover));
    const bool after_holdover =
        (bw.after->clock_quality == ToString(ClockQuality::kUnsyncedHoldover) ||
         bw.after->clock_quality == ToString(ClockQuality::kRtcHoldover));
    if (bw.before.clock_quality != bw.after->clock_quality &&
        (before_holdover || after_holdover)) {
      bw.clamp_reason = "clock_quality_jump";
      out = std::move(bw);
      return true;
    }
    if ((before_holdover || after_holdover) &&
        bw.before.boot_session_seq != bw.after->boot_session_seq) {
      bw.clamp_reason = "boot_session_changed";
      out = std::move(bw);
      return true;
    }
  }
  const auto up_before = ExtractUpstreamConditions(bw.before.calibration_json);
  const auto up_after = ExtractUpstreamConditions(bw.after->calibration_json);
  if (up_before != up_after) {
    bw.clamp_reason = "upstream_conditions_mismatch";
    out = std::move(bw);
    return true;
  }

  if (!EnsurePrepared(
          db,
          cache.stmt_type_deps,
          "SELECT epoch_dependencies_json FROM cond_types WHERE condition_type = ?1;",
          error_out)) {
    return false;
  }
  std::vector<std::string> deps;
  {
    ScopedStmtReset guard(cache.stmt_type_deps.get());
    if (!BindText(cache.stmt_type_deps.get(), 1, condition_type)) {
      error_out = "failed binding type deps lookup";
      return false;
    }
    if (sqlite3_step(cache.stmt_type_deps.get()) == SQLITE_ROW) {
      const std::string deps_str = ColText(cache.stmt_type_deps.get(), 0);
      const auto parsed = nlohmann::json::parse(deps_str, nullptr, false);
      if (parsed.is_array()) {
        for (const auto& item : parsed) {
          if (item.is_string()) {
            deps.push_back(item.get<std::string>());
          }
        }
      }
    }
  }
  for (const auto& dep : deps) {
    if (dep == condition_type || up_before.find(dep) != up_before.end()) {
      continue;
    }
    std::optional<EffectiveWindow> dep_b;
    std::optional<EffectiveWindow> dep_a;
    if (!ResolveImpl(
            db, cache, dep, timeline_or_set, is_condition_set, bw.before.from_ns, dep_b, error_out) ||
        !ResolveImpl(
            db, cache, dep, timeline_or_set, is_condition_set, bw.after->from_ns, dep_a, error_out)) {
      return false;
    }
    if (dep_b.has_value() != dep_a.has_value() ||
        (dep_b.has_value() && dep_b->payload_sha256 != dep_a->payload_sha256)) {
      bw.clamp_reason = "upstream_dependency_changed";
      out = std::move(bw);
      return true;
    }
  }

  // Barrier 4: Discrete regime/fault state equality (codec when registered, else JSON fields).
  if (bw.before.payload_sha256 != bw.after->payload_sha256) {
    const auto codec = ConditionTypeRegistry::Instance().FindCodec(condition_type);
    if (codec != nullptr) {
      if (!codec->Traits().supports_interp) {
        bw.clamp_reason = "discrete_step_type";
        out = std::move(bw);
        return true;
      }
      PayloadFormat fmt_b = PayloadFormat::kJsonZst;
      PayloadFormat fmt_a = PayloadFormat::kJsonZst;
      std::string dummy_json;
      ConditionDocument doc_b;
      ConditionDocument doc_a;
      if (!LoadPayloadRawAndDecode(db,
                                   cache,
                                   condition_type,
                                   bw.before.payload_sha256,
                                   bw.before.calibration_json,
                                   fmt_b,
                                   dummy_json,
                                   doc_b,
                                   true,
                                   error_out) ||
          !LoadPayloadRawAndDecode(db,
                                   cache,
                                   condition_type,
                                   bw.after->payload_sha256,
                                   bw.after->calibration_json,
                                   fmt_a,
                                   dummy_json,
                                   doc_a,
                                   true,
                                   error_out)) {
        return false;
      }
      CompiledPayloadPtr comp_b;
      CompiledPayloadPtr comp_a;
      if (!codec->Compile(doc_b, comp_b, error_out) ||
          !codec->Compile(doc_a, comp_a, error_out)) {
        return false;
      }
      if (!codec->DiscreteStateEqual(comp_b.get(), comp_a.get())) {
        bw.clamp_reason = "discrete_state_mismatch";
        out = std::move(bw);
        return true;
      }
    } else {
      PayloadFormat fmt_b = PayloadFormat::kJsonZst;
      PayloadFormat fmt_a = PayloadFormat::kJsonZst;
      std::string json_b;
      std::string json_a;
      ConditionDocument dummy_doc;
      if (!LoadPayloadRawAndDecode(db,
                                   cache,
                                   condition_type,
                                   bw.before.payload_sha256,
                                   bw.before.calibration_json,
                                   fmt_b,
                                   json_b,
                                   dummy_doc,
                                   false,
                                   error_out) ||
          !LoadPayloadRawAndDecode(db,
                                   cache,
                                   condition_type,
                                   bw.after->payload_sha256,
                                   bw.after->calibration_json,
                                   fmt_a,
                                   json_a,
                                   dummy_doc,
                                   false,
                                   error_out)) {
        return false;
      }
      if (!json_b.empty() && !json_a.empty()) {
        const auto jb = nlohmann::json::parse(json_b, nullptr, false);
        const auto ja = nlohmann::json::parse(json_a, nullptr, false);
        if (jb.is_object() && ja.is_object()) {
          const nlohmann::json& pb = jb.contains("params") ? jb["params"] : jb;
          const nlohmann::json& pa = ja.contains("params") ? ja["params"] : ja;
          if (!JsonDiscreteFieldsEqual(pb, pa)) {
            bw.clamp_reason = "discrete_state_mismatch";
            out = std::move(bw);
            return true;
          }
        }
      }
    }
  }

  bw.can_interpolate = true;
  bw.clamp_reason.clear();
  out = std::move(bw);
  return true;
}

}  // namespace detail
}  // namespace muon::conditions::v3
