#include "muon/conditions/conditions_store.hh"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include <SQLiteCpp/SQLiteCpp.h>

#include "muon/conditions/tabular_csv.hh"

namespace muon::conditions {
namespace {

std::atomic<std::uint64_t> g_tmp_seq{0};
std::atomic<std::uint64_t> g_inflight_blob_writes{0};

struct InflightWriteGuard {
  InflightWriteGuard() noexcept {
    g_inflight_blob_writes.fetch_add(1U, std::memory_order_acq_rel);
  }
  ~InflightWriteGuard() noexcept {
    g_inflight_blob_writes.fetch_sub(1U, std::memory_order_acq_rel);
  }
};

std::int64_t NowUtcNs() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::string JoinPath(const std::string& a, const std::string& b) {
  if (a.empty()) {
    return b;
  }
  if (a.back() == '/') {
    return a + b;
  }
  return a + "/" + b;
}

bool IsValidKindName(std::string_view kind) {
  if (kind.empty() || kind.size() > 64U) {
    return false;
  }
  for (char c : kind) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool FsyncDirectory(const std::string& dir_path, std::string& error_out) {
  const int fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    error_out = "open(" + dir_path + ") for fsync failed: " + std::strerror(errno);
    return false;
  }
  int rc = 0;
  do {
    rc = ::fsync(fd);
  } while (rc != 0 && errno == EINTR);
  const int saved_errno = errno;
  ::close(fd);
  if (rc != 0) {
    error_out = "fsync(" + dir_path + ") failed: " + std::strerror(saved_errno);
    return false;
  }
  return true;
}

bool EnsureDirectoryRecursive(const std::string& path, std::string& error_out) {
  if (path.empty()) {
    error_out = "empty directory path";
    return false;
  }
  std::string current;
  std::size_t pos = 0;
  if (path.front() == '/') {
    current = "/";
    pos = 1;
  }
  while (pos <= path.size()) {
    const std::size_t slash = path.find('/', pos);
    const std::size_t end = (slash == std::string::npos) ? path.size() : slash;
    if (end > pos) {
      const std::string parent = current;
      if (!current.empty() && current.back() != '/') {
        current.push_back('/');
      }
      current.append(path, pos, end - pos);
      if (::mkdir(current.c_str(), 0755) == 0) {
        if (!parent.empty()) {
          std::string ignore_err;
          (void)FsyncDirectory(parent, ignore_err);
        }
      } else if (errno != EEXIST) {
        error_out = "mkdir(" + current + ") failed: " + std::strerror(errno);
        return false;
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    pos = slash + 1;
  }
  return true;
}

bool ShouldSweepTempFile(const char* name) {
  const char* marker = std::strstr(name, ".tmp.");
  if (marker == nullptr) {
    return false;
  }
  const char* pid_start = marker + 5;
  char* pid_end = nullptr;
  errno = 0;
  const long parsed_pid = std::strtol(pid_start, &pid_end, 10);
  if (errno != 0 || pid_end == pid_start || parsed_pid <= 0) {
    return true;
  }
  const pid_t pid = static_cast<pid_t>(parsed_pid);
  if (pid == ::getpid()) {
    return g_inflight_blob_writes.load(std::memory_order_acquire) == 0U;
  }
  if (::kill(pid, 0) == -1 && errno == ESRCH) {
    return true;
  }
  return false;
}

bool SweepOrphansInDir(const std::string& dir_path,
                       std::size_t& swept_count_out,
                       std::string& error_out) {
  DIR* dir = ::opendir(dir_path.c_str());
  if (dir == nullptr) {
    if (errno == ENOENT) {
      return true;
    }
    error_out = "opendir(" + dir_path + ") failed: " + std::strerror(errno);
    return false;
  }

  bool unlinked_any = false;
  struct dirent* entry = nullptr;
  while ((entry = ::readdir(dir)) != nullptr) {
    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    const std::string full = JoinPath(dir_path, entry->d_name);
    struct stat st {};
    if (::lstat(full.c_str(), &st) != 0) {
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      if (!SweepOrphansInDir(full, swept_count_out, error_out)) {
        ::closedir(dir);
        return false;
      }
    } else if (S_ISREG(st.st_mode) && ShouldSweepTempFile(entry->d_name)) {
      if (::unlink(full.c_str()) == 0) {
        ++swept_count_out;
        unlinked_any = true;
      } else if (errno != ENOENT) {
        error_out = "unlink(" + full + ") failed: " + std::strerror(errno);
        ::closedir(dir);
        return false;
      }
    }
  }
  ::closedir(dir);

  if (unlinked_any) {
    std::string fsync_err;
    (void)FsyncDirectory(dir_path, fsync_err);
  }
  return true;
}

bool AtomicWriteBlobFile(const std::string& kind_dir,
                         const std::string& sha256,
                         std::string_view bytes,
                         std::string& error_out) {
  InflightWriteGuard inflight_guard;
  if (!EnsureDirectoryRecursive(kind_dir, error_out)) {
    return false;
  }

  const pid_t pid = ::getpid();
  const std::uint64_t seq = g_tmp_seq.fetch_add(1U, std::memory_order_relaxed);
  const std::string tmp_path = JoinPath(
      kind_dir, sha256 + ".tmp." + std::to_string(static_cast<long>(pid)) + "." +
                    std::to_string(seq));
  const std::string final_path = JoinPath(kind_dir, sha256);

  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (fd < 0) {
    error_out = "open(" + tmp_path + ") failed: " + std::strerror(errno);
    return false;
  }

  const char* ptr = bytes.data();
  std::size_t remaining = bytes.size();
  while (remaining > 0) {
    const ssize_t n = ::write(fd, ptr, remaining);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      error_out = "write(" + tmp_path + ") failed: " + std::strerror(errno);
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return false;
    }
    ptr += n;
    remaining -= static_cast<std::size_t>(n);
  }

  int sync_rc = 0;
  do {
    sync_rc = ::fdatasync(fd);
  } while (sync_rc != 0 && errno == EINTR);
  if (sync_rc != 0) {
    error_out = "fdatasync(" + tmp_path + ") failed: " + std::strerror(errno);
    ::close(fd);
    ::unlink(tmp_path.c_str());
    return false;
  }

  if (::close(fd) != 0) {
    error_out = "close(" + tmp_path + ") failed: " + std::strerror(errno);
    ::unlink(tmp_path.c_str());
    return false;
  }

  if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    error_out = "rename(" + tmp_path + " -> " + final_path + ") failed: " + std::strerror(errno);
    ::unlink(tmp_path.c_str());
    return false;
  }

  if (!FsyncDirectory(kind_dir, error_out)) {
    return false;
  }
  return true;
}

bool ReadFileExact(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open blob file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading blob file: " + path;
    return false;
  }
  out = oss.str();
  return true;
}

bool TableHasColumn(SQLite::Database& db, const char* table, const char* column) {
  SQLite::Statement stmt(db, std::string("PRAGMA table_info(") + table + ");");
  while (stmt.executeStep()) {
    if (stmt.getColumn(1).getString() == column) {
      return true;
    }
  }
  return false;
}

IovRecord ReadIovRow(SQLite::Statement& stmt) {
  IovRecord rec{};
  rec.id = static_cast<std::int64_t>(stmt.getColumn(0).getInt64());
  rec.subsystem = stmt.getColumn(1).getString();
  rec.tag = stmt.getColumn(2).getString();
  rec.valid_from_ns = static_cast<std::int64_t>(stmt.getColumn(3).getInt64());
  if (!stmt.getColumn(4).isNull()) {
    rec.valid_to_ns = static_cast<std::int64_t>(stmt.getColumn(4).getInt64());
  }
  rec.blob_sha256 = stmt.getColumn(5).getString();
  rec.run_id = stmt.getColumn(6).getString();
  rec.campaign_id = stmt.getColumn(7).getString();
  rec.revision = static_cast<std::int32_t>(stmt.getColumn(8).getInt());
  rec.origin_tier = stmt.getColumn(9).getString();
  return rec;
}

}  // namespace

struct SqliteConditionsStore::Impl {
  mutable std::mutex mu;
  std::string store_dir;
  std::string blobs_dir;
  std::unique_ptr<SQLite::Database> db;
  bool read_only{false};
  bool has_payload_blob_col{true};
  std::size_t last_swept_orphans{0};
};

SqliteConditionsStore::SqliteConditionsStore() : impl_(std::make_unique<Impl>()) {}
SqliteConditionsStore::~SqliteConditionsStore() { Close(); }
SqliteConditionsStore::SqliteConditionsStore(SqliteConditionsStore&&) noexcept = default;
SqliteConditionsStore& SqliteConditionsStore::operator=(SqliteConditionsStore&&) noexcept = default;

bool SqliteConditionsStore::Open(const std::string& store_dir, std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);

  if (impl_->db) {
    impl_->db.reset();
  }

  const std::string blobs_dir = JoinPath(store_dir, "blobs");
  if (!EnsureDirectoryRecursive(blobs_dir, error_out)) {
    return false;
  }

  std::size_t swept = 0;
  if (!SweepOrphansInDir(blobs_dir, swept, error_out)) {
    return false;
  }
  impl_->last_swept_orphans = swept;

  const std::string db_path = JoinPath(store_dir, "conditions.db");
  try {
    auto database = std::make_unique<SQLite::Database>(
        db_path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);

    database->exec("PRAGMA busy_timeout=5000;");
    {
      SQLite::Statement mode_stmt(*database, "PRAGMA journal_mode=WAL;");
      if (!mode_stmt.executeStep()) {
        error_out = "failed to set PRAGMA journal_mode=WAL";
        return false;
      }
      const std::string mode = mode_stmt.getColumn(0).getString();
      if (mode != "wal" && mode != "WAL") {
        error_out = "expected WAL journal_mode, got: " + mode;
        return false;
      }
    }
    database->exec("PRAGMA synchronous=FULL;");
    database->exec("PRAGMA foreign_keys=ON;");
    database->exec("PRAGMA wal_autocheckpoint=1000;");

    SQLite::Transaction txn(*database);
    database->exec(R"sql(
      CREATE TABLE IF NOT EXISTS conditions_blobs (
        sha256 TEXT PRIMARY KEY,
        kind TEXT NOT NULL,
        payload_format TEXT NOT NULL,
        byte_size INTEGER NOT NULL,
        meta_json TEXT NOT NULL,
        created_utc_ns INTEGER NOT NULL,
        payload_blob BLOB
      );

      CREATE TABLE IF NOT EXISTS conditions_iov (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        subsystem TEXT NOT NULL,
        tag TEXT NOT NULL,
        valid_from_ns INTEGER NOT NULL,
        valid_to_ns INTEGER,
        blob_sha256 TEXT NOT NULL REFERENCES conditions_blobs(sha256),
        run_id TEXT NOT NULL DEFAULT '',
        campaign_id TEXT NOT NULL DEFAULT '',
        revision INTEGER NOT NULL DEFAULT 1,
        origin_tier TEXT NOT NULL DEFAULT 'online_causal'
      );
    )sql");
    if (!TableHasColumn(*database, "conditions_blobs", "payload_blob")) {
      database->exec("ALTER TABLE conditions_blobs ADD COLUMN payload_blob BLOB;");
    }
    if (!TableHasColumn(*database, "conditions_iov", "revision")) {
      database->exec("ALTER TABLE conditions_iov ADD COLUMN revision INTEGER NOT NULL DEFAULT 1;");
    }
    if (!TableHasColumn(*database, "conditions_iov", "origin_tier")) {
      database->exec(
          "ALTER TABLE conditions_iov ADD COLUMN origin_tier TEXT NOT NULL DEFAULT 'online_causal';");
    }
    database->exec(R"sql(
      CREATE INDEX IF NOT EXISTS idx_conditions_iov_lookup_v2
        ON conditions_iov(subsystem, tag, revision DESC, valid_from_ns DESC, id DESC);
      CREATE TRIGGER IF NOT EXISTS trg_conditions_iov_no_update
        BEFORE UPDATE ON conditions_iov
        BEGIN
          SELECT RAISE(ABORT, 'conditions_iov is append-only');
        END;
      CREATE TRIGGER IF NOT EXISTS trg_conditions_iov_no_delete
        BEFORE DELETE ON conditions_iov
        BEGIN
          SELECT RAISE(ABORT, 'conditions_iov is append-only');
        END;
    )sql");
    txn.commit();

    impl_->store_dir = store_dir;
    impl_->blobs_dir = blobs_dir;
    impl_->read_only = false;
    impl_->has_payload_blob_col = true;
    impl_->db = std::move(database);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("SqliteConditionsStore::Open failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::OpenReadOnly(const std::string& store_dir, std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);

  if (impl_->db) {
    impl_->db.reset();
  }

  const std::string db_path = JoinPath(store_dir, "conditions.db");
  try {
    auto database = std::make_unique<SQLite::Database>(db_path, SQLite::OPEN_READONLY);
    database->exec("PRAGMA busy_timeout=5000;");
    impl_->store_dir = store_dir;
    impl_->blobs_dir = JoinPath(store_dir, "blobs");
    impl_->read_only = true;
    impl_->has_payload_blob_col = TableHasColumn(*database, "conditions_blobs", "payload_blob");
    impl_->db = std::move(database);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("SqliteConditionsStore::OpenReadOnly failed: ") + ex.what();
    return false;
  }
}

void SqliteConditionsStore::Close() {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->db.reset();
}

bool SqliteConditionsStore::IsOpen() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->db != nullptr;
}

bool SqliteConditionsStore::is_read_only() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->read_only;
}

std::size_t SqliteConditionsStore::last_swept_orphan_count() const noexcept {
  if (!impl_) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->last_swept_orphans;
}

const std::string& SqliteConditionsStore::store_dir() const noexcept {
  return impl_->store_dir;
}

bool SqliteConditionsStore::PutBlob(std::string_view kind,
                                    std::string_view bytes,
                                    std::string_view meta_json,
                                    std::string& sha256_out,
                                    std::string& error_out,
                                    std::string_view payload_format,
                                    std::int64_t created_utc_ns) {
  error_out.clear();
  sha256_out.clear();

  if (!IsValidKindName(kind)) {
    error_out = "invalid blob kind: " + std::string(kind);
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  if (impl_->read_only) {
    error_out = "conditions store is opened read-only";
    return false;
  }

  const std::string sha256 = ComputeSha256Hex(bytes);
  const std::string kind_str(kind);
  constexpr std::size_t kInlineBlobLimitBytes = 4U * 1024U * 1024U;
  const bool store_inline = (bytes.size() <= kInlineBlobLimitBytes);
  if (!store_inline) {
    const std::string kind_dir = JoinPath(impl_->blobs_dir, kind_str);
    if (!AtomicWriteBlobFile(kind_dir, sha256, bytes, error_out)) {
      return false;
    }
  }

  const std::int64_t ts_ns = (created_utc_ns > 0) ? created_utc_ns : NowUtcNs();

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT OR IGNORE INTO conditions_blobs "
        "(sha256, kind, payload_format, byte_size, meta_json, created_utc_ns, payload_blob) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);");
    stmt.bind(1, sha256);
    stmt.bind(2, kind_str);
    stmt.bind(3, std::string(payload_format));
    stmt.bind(4, static_cast<std::int64_t>(bytes.size()));
    stmt.bind(5, std::string(meta_json));
    stmt.bind(6, static_cast<std::int64_t>(ts_ns));
    if (store_inline) {
      stmt.bind(7, bytes.data(), static_cast<int>(bytes.size()));
    } else {
      stmt.bind(7);
    }
    stmt.exec();
    txn.commit();

    sha256_out = sha256;
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("PutBlob DB insert failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::GetBlob(std::string_view sha256,
                                    BlobRecord& out,
                                    std::string& error_out) const {
  error_out.clear();
  out = BlobRecord{};

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  try {
    const char* sql =
        impl_->has_payload_blob_col
            ? "SELECT sha256, kind, payload_format, byte_size, meta_json, created_utc_ns, "
              "payload_blob FROM conditions_blobs WHERE sha256 = ?;"
            : "SELECT sha256, kind, payload_format, byte_size, meta_json, created_utc_ns "
              "FROM conditions_blobs WHERE sha256 = ?;";
    SQLite::Statement stmt(*impl_->db, sql);
    stmt.bind(1, std::string(sha256));
    if (!stmt.executeStep()) {
      error_out = "blob not found: " + std::string(sha256);
      return false;
    }

    BlobRecord rec{};
    rec.sha256 = stmt.getColumn(0).getString();
    rec.kind = stmt.getColumn(1).getString();
    rec.payload_format = stmt.getColumn(2).getString();
    rec.byte_size = static_cast<std::uint64_t>(stmt.getColumn(3).getInt64());
    rec.meta_json = stmt.getColumn(4).getString();
    rec.created_utc_ns = static_cast<std::int64_t>(stmt.getColumn(5).getInt64());

    if (impl_->has_payload_blob_col && !stmt.getColumn(6).isNull()) {
      const auto col = stmt.getColumn(6);
      const void* raw = col.getBlob();
      const auto sz = static_cast<std::size_t>(col.getBytes());
      rec.bytes.assign(reinterpret_cast<const char*>(raw), sz);
    } else {
      const std::string blob_path = JoinPath(JoinPath(impl_->blobs_dir, rec.kind), rec.sha256);
      if (!ReadFileExact(blob_path, rec.bytes, error_out)) {
        return false;
      }
    }
    if (rec.bytes.size() != rec.byte_size) {
      error_out = "blob byte size mismatch for " + rec.sha256;
      return false;
    }
    const std::string actual_sha = ComputeSha256Hex(rec.bytes);
    if (actual_sha != rec.sha256) {
      error_out = "blob SHA-256 verification failed for " + rec.sha256;
      return false;
    }

    out = std::move(rec);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("GetBlob failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::PublishIov(const IovRecord& iov,
                                       std::int64_t& id_out,
                                       std::string& error_out) {
  error_out.clear();
  id_out = 0;

  if (iov.subsystem.empty() || iov.tag.empty() || iov.blob_sha256.empty()) {
    error_out = "PublishIov requires non-empty subsystem, tag, and blob_sha256";
    return false;
  }
  if (iov.revision < 1) {
    error_out = "PublishIov requires revision >= 1";
    return false;
  }
  if (iov.valid_to_ns.has_value() && *iov.valid_to_ns <= iov.valid_from_ns) {
    error_out = "PublishIov requires valid_to_ns > valid_from_ns";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }
  if (impl_->read_only) {
    error_out = "conditions store is opened read-only";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db, SQLite::TransactionBehavior::IMMEDIATE);
    if (!iov.valid_to_ns.has_value() && iov.revision == 1) {
      SQLite::Statement mono_stmt(
          *impl_->db,
          "SELECT MAX(valid_from_ns) FROM conditions_iov "
          "WHERE subsystem = ? AND tag = ? AND revision = 1 AND valid_to_ns IS NULL;");
      mono_stmt.bind(1, iov.subsystem);
      mono_stmt.bind(2, iov.tag);
      if (mono_stmt.executeStep() && !mono_stmt.getColumn(0).isNull()) {
        const std::int64_t prev_max = mono_stmt.getColumn(0).getInt64();
        if (iov.valid_from_ns < prev_max) {
          error_out = "PublishIov rejected non-monotonic open-ended valid_from_ns (" +
                      std::to_string(iov.valid_from_ns) + " < " + std::to_string(prev_max) + ")";
          return false;
        }
      }
    }
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT INTO conditions_iov "
        "(subsystem, tag, valid_from_ns, valid_to_ns, blob_sha256, run_id, campaign_id, "
        " revision, origin_tier) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);");
    stmt.bind(1, iov.subsystem);
    stmt.bind(2, iov.tag);
    stmt.bind(3, static_cast<std::int64_t>(iov.valid_from_ns));
    if (iov.valid_to_ns.has_value()) {
      stmt.bind(4, static_cast<std::int64_t>(*iov.valid_to_ns));
    } else {
      stmt.bind(4);
    }
    stmt.bind(5, iov.blob_sha256);
    stmt.bind(6, iov.run_id);
    stmt.bind(7, iov.campaign_id);
    stmt.bind(8, static_cast<int>(iov.revision));
    stmt.bind(9, iov.origin_tier.empty() ? std::string("online_causal") : iov.origin_tier);
    stmt.exec();
    id_out = static_cast<std::int64_t>(impl_->db->getLastInsertRowid());
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("PublishIov failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::ResolveIovAt(std::string_view subsystem,
                                         std::string_view tag,
                                         std::int64_t ts_utc_ns,
                                         std::optional<IovRecord>& out,
                                         std::string& error_out,
                                         IovResolutionMode mode) const {
  error_out.clear();
  out.reset();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  try {
    const char* sql =
        (mode == IovResolutionMode::kOnlineCausal)
            ? "SELECT id, subsystem, tag, valid_from_ns, valid_to_ns, blob_sha256, run_id, "
              "       campaign_id, revision, origin_tier "
              "FROM conditions_iov "
              "WHERE subsystem = ? AND tag = ? AND revision = 1 AND valid_from_ns <= ? "
              "  AND (valid_to_ns IS NULL OR valid_to_ns > ?) "
              "ORDER BY valid_from_ns DESC, id DESC LIMIT 1;"
            : "SELECT id, subsystem, tag, valid_from_ns, valid_to_ns, blob_sha256, run_id, "
              "       campaign_id, revision, origin_tier "
              "FROM conditions_iov "
              "WHERE subsystem = ? AND tag = ? AND valid_from_ns <= ? "
              "  AND (valid_to_ns IS NULL OR valid_to_ns > ?) "
              "ORDER BY revision DESC, valid_from_ns DESC, id DESC LIMIT 1;";
    SQLite::Statement stmt(*impl_->db, sql);
    stmt.bind(1, std::string(subsystem));
    stmt.bind(2, std::string(tag));
    stmt.bind(3, static_cast<std::int64_t>(ts_utc_ns));
    stmt.bind(4, static_cast<std::int64_t>(ts_utc_ns));

    if (!stmt.executeStep()) {
      return true;
    }
    out = ReadIovRow(stmt);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ResolveIovAt failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::ResolveBracketedIovsAt(std::string_view subsystem,
                                                   std::string_view tag,
                                                   std::int64_t ts_utc_ns,
                                                   std::optional<IovRecord>& before_out,
                                                   std::optional<IovRecord>& after_out,
                                                   std::string& error_out,
                                                   IovResolutionMode mode) const {
  error_out.clear();
  before_out.reset();
  after_out.reset();

  if (!ResolveIovAt(subsystem, tag, ts_utc_ns, before_out, error_out, mode)) {
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "conditions store is not open";
    return false;
  }

  try {
    const char* after_sql =
        (mode == IovResolutionMode::kOnlineCausal)
            ? "SELECT id, subsystem, tag, valid_from_ns, valid_to_ns, blob_sha256, run_id, "
              "       campaign_id, revision, origin_tier "
              "FROM conditions_iov "
              "WHERE subsystem = ? AND tag = ? AND revision = 1 AND valid_from_ns > ? "
              "ORDER BY valid_from_ns ASC, id DESC LIMIT 1;"
            : "SELECT id, subsystem, tag, valid_from_ns, valid_to_ns, blob_sha256, run_id, "
              "       campaign_id, revision, origin_tier "
              "FROM conditions_iov "
              "WHERE subsystem = ? AND tag = ? AND valid_from_ns > ? "
              "ORDER BY valid_from_ns ASC, revision DESC, id DESC LIMIT 1;";
    SQLite::Statement stmt(*impl_->db, after_sql);
    stmt.bind(1, std::string(subsystem));
    stmt.bind(2, std::string(tag));
    stmt.bind(3, static_cast<std::int64_t>(ts_utc_ns));

    if (stmt.executeStep()) {
      after_out = ReadIovRow(stmt);
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("ResolveBracketedIovsAt failed: ") + ex.what();
    return false;
  }
}

bool SqliteConditionsStore::VerifyIntegrity(std::string& detail_out) const {
  detail_out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    detail_out = "conditions store is not open";
    return false;
  }

  try {
    {
      SQLite::Statement stmt(*impl_->db, "PRAGMA integrity_check;");
      std::vector<std::string> rows;
      while (stmt.executeStep()) {
        rows.push_back(stmt.getColumn(0).getString());
      }
      if (rows.size() != 1U || rows[0] != "ok") {
        std::ostringstream oss;
        oss << "PRAGMA integrity_check failed:";
        for (const auto& r : rows) {
          oss << ' ' << r;
        }
        detail_out = oss.str();
        return false;
      }
    }

    {
      SQLite::Statement stmt(*impl_->db, "PRAGMA foreign_key_check;");
      if (stmt.executeStep()) {
        detail_out = "PRAGMA foreign_key_check reported foreign key violation in table " +
                     stmt.getColumn(0).getString();
        return false;
      }
    }

    std::size_t verified_blobs = 0;
    {
      const char* sql =
          impl_->has_payload_blob_col
              ? "SELECT sha256, kind, byte_size, payload_blob FROM conditions_blobs;"
              : "SELECT sha256, kind, byte_size FROM conditions_blobs;";
      SQLite::Statement stmt(*impl_->db, sql);
      while (stmt.executeStep()) {
        const std::string sha256 = stmt.getColumn(0).getString();
        const std::string kind = stmt.getColumn(1).getString();
        const std::uint64_t expected_size =
            static_cast<std::uint64_t>(stmt.getColumn(2).getInt64());
        std::string bytes;
        if (impl_->has_payload_blob_col && !stmt.getColumn(3).isNull()) {
          const auto col = stmt.getColumn(3);
          const void* raw = col.getBlob();
          const auto sz = static_cast<std::size_t>(col.getBytes());
          bytes.assign(reinterpret_cast<const char*>(raw), sz);
        } else {
          const std::string path = JoinPath(JoinPath(impl_->blobs_dir, kind), sha256);
          std::string read_err;
          if (!ReadFileExact(path, bytes, read_err)) {
            detail_out = "missing committed blob " + sha256 + ": " + read_err;
            return false;
          }
        }
        if (bytes.size() != expected_size) {
          detail_out = "torn blob size for " + sha256 + ": expected " +
                       std::to_string(expected_size) + ", got " + std::to_string(bytes.size());
          return false;
        }
        const std::string actual_sha = ComputeSha256Hex(bytes);
        if (actual_sha != sha256) {
          detail_out = "corrupt blob SHA-256 for " + sha256 + ": got " + actual_sha;
          return false;
        }
        ++verified_blobs;
      }
    }

    detail_out = "ok (verified_blobs=" + std::to_string(verified_blobs) + ")";
    return true;
  } catch (const std::exception& ex) {
    detail_out = std::string("VerifyIntegrity exception: ") + ex.what();
    return false;
  }
}

// ============================================================================
// SqliteDqmStore (`dqm.db` — separated 14-30 day rolling operational DQM DB)
// ============================================================================

struct SqliteDqmStore::Impl {
  mutable std::mutex mu;
  std::string store_dir;
  std::string db_file_path;
  std::unique_ptr<SQLite::Database> db;
};

SqliteDqmStore::SqliteDqmStore() : impl_(std::make_unique<Impl>()) {}
SqliteDqmStore::~SqliteDqmStore() { Close(); }
SqliteDqmStore::SqliteDqmStore(SqliteDqmStore&&) noexcept = default;
SqliteDqmStore& SqliteDqmStore::operator=(SqliteDqmStore&&) noexcept = default;

bool SqliteDqmStore::Open(const std::string& store_dir, std::string& error_out) {
  error_out.clear();
  std::lock_guard<std::mutex> lock(impl_->mu);

  if (impl_->db) {
    impl_->db.reset();
  }
  if (!EnsureDirectoryRecursive(store_dir, error_out)) {
    return false;
  }

  const std::string db_path = JoinPath(store_dir, "dqm.db");
  try {
    auto database = std::make_unique<SQLite::Database>(
        db_path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);

    database->exec("PRAGMA busy_timeout=5000;");
    {
      SQLite::Statement mode_stmt(*database, "PRAGMA journal_mode=WAL;");
      if (!mode_stmt.executeStep()) {
        error_out = "failed to set PRAGMA journal_mode=WAL on dqm.db";
        return false;
      }
      const std::string mode = mode_stmt.getColumn(0).getString();
      if (mode != "wal" && mode != "WAL") {
        error_out = "expected WAL journal_mode on dqm.db, got: " + mode;
        return false;
      }
    }
    database->exec("PRAGMA synchronous=NORMAL;");
    database->exec("PRAGMA wal_autocheckpoint=1000;");

    SQLite::Transaction txn(*database);
    database->exec(R"sql(
      CREATE TABLE IF NOT EXISTS dqm_metrics_10s (
        source_id TEXT NOT NULL,
        ts_utc_ns INTEGER NOT NULL,
        trigger_rate_hz REAL NOT NULL,
        burst_count INTEGER NOT NULL,
        temp_mean_max REAL NOT NULL,
        vt_mean_min REAL NOT NULL,
        regime TEXT NOT NULL,
        summary_json TEXT NOT NULL,
        PRIMARY KEY(source_id, ts_utc_ns)
      ) WITHOUT ROWID;

      CREATE TABLE IF NOT EXISTS dqm_alerts (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        ts_utc_ns INTEGER NOT NULL,
        severity TEXT NOT NULL,
        alarm_type TEXT NOT NULL,
        detail_json TEXT NOT NULL
      );

      CREATE INDEX IF NOT EXISTS idx_dqm_alerts_ts
        ON dqm_alerts(ts_utc_ns);

      CREATE TABLE IF NOT EXISTS regime_intervals (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        campaign_id TEXT NOT NULL,
        regime TEXT NOT NULL,
        start_utc_ns INTEGER NOT NULL,
        end_utc_ns INTEGER,
        source TEXT NOT NULL DEFAULT ''
      );

      CREATE INDEX IF NOT EXISTS idx_regime_intervals_lookup
        ON regime_intervals(campaign_id, start_utc_ns DESC);
    )sql");
    txn.commit();

    impl_->store_dir = store_dir;
    impl_->db_file_path = db_path;
    impl_->db = std::move(database);
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("SqliteDqmStore::Open failed: ") + ex.what();
    return false;
  }
}

void SqliteDqmStore::Close() {
  if (!impl_) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->db.reset();
}

bool SqliteDqmStore::IsOpen() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->db != nullptr;
}

const std::string& SqliteDqmStore::db_path() const noexcept {
  return impl_->db_file_path;
}

bool SqliteDqmStore::InsertDqmMetricsBatch(const std::vector<DqmMetric10sRecord>& records,
                                           std::string& error_out) {
  error_out.clear();
  if (records.empty()) {
    return true;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT OR REPLACE INTO dqm_metrics_10s "
        "(source_id, ts_utc_ns, trigger_rate_hz, burst_count, temp_mean_max, "
        " vt_mean_min, regime, summary_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?);");
    for (const auto& r : records) {
      stmt.bind(1, r.source_id);
      stmt.bind(2, static_cast<std::int64_t>(r.ts_utc_ns));
      stmt.bind(3, r.trigger_rate_hz);
      stmt.bind(4, static_cast<std::int64_t>(r.burst_count));
      stmt.bind(5, r.temp_mean_max);
      stmt.bind(6, r.vt_mean_min);
      stmt.bind(7, r.regime);
      stmt.bind(8, r.summary_json);
      stmt.exec();
      stmt.reset();
      stmt.clearBindings();
    }
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("InsertDqmMetricsBatch failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::InsertDqmAlert(const DqmAlertRecord& alert,
                                    std::int64_t& id_out,
                                    std::string& error_out) {
  error_out.clear();
  id_out = 0;

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT INTO dqm_alerts (ts_utc_ns, severity, alarm_type, detail_json) "
        "VALUES (?, ?, ?, ?);");
    stmt.bind(1, static_cast<std::int64_t>(alert.ts_utc_ns));
    stmt.bind(2, alert.severity);
    stmt.bind(3, alert.alarm_type);
    stmt.bind(4, alert.detail_json);
    stmt.exec();
    id_out = static_cast<std::int64_t>(impl_->db->getLastInsertRowid());
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("InsertDqmAlert failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::RecordRegimeInterval(const RegimeIntervalRecord& interval,
                                          std::int64_t& id_out,
                                          std::string& error_out) {
  error_out.clear();
  id_out = 0;

  if (interval.end_utc_ns.has_value() && *interval.end_utc_ns < interval.start_utc_ns) {
    error_out = "RecordRegimeInterval requires end_utc_ns >= start_utc_ns";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Transaction txn(*impl_->db);
    SQLite::Statement stmt(
        *impl_->db,
        "INSERT INTO regime_intervals (campaign_id, regime, start_utc_ns, end_utc_ns, source) "
        "VALUES (?, ?, ?, ?, ?);");
    stmt.bind(1, interval.campaign_id);
    stmt.bind(2, interval.regime);
    stmt.bind(3, static_cast<std::int64_t>(interval.start_utc_ns));
    if (interval.end_utc_ns.has_value()) {
      stmt.bind(4, static_cast<std::int64_t>(*interval.end_utc_ns));
    } else {
      stmt.bind(4);
    }
    stmt.bind(5, interval.source);
    stmt.exec();
    id_out = static_cast<std::int64_t>(impl_->db->getLastInsertRowid());
    txn.commit();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("RecordRegimeInterval failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::PruneDqmOlderThan(std::int64_t cutoff_utc_ns,
                                       std::size_t& deleted_metrics_out,
                                       std::size_t& deleted_alerts_out,
                                       std::string& error_out) {
  error_out.clear();
  deleted_metrics_out = 0;
  deleted_alerts_out = 0;

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    {
      SQLite::Transaction txn(*impl_->db);
      {
        SQLite::Statement stmt(*impl_->db, "DELETE FROM dqm_metrics_10s WHERE ts_utc_ns < ?;");
        stmt.bind(1, static_cast<std::int64_t>(cutoff_utc_ns));
        deleted_metrics_out = static_cast<std::size_t>(stmt.exec());
      }
      {
        SQLite::Statement stmt(*impl_->db, "DELETE FROM dqm_alerts WHERE ts_utc_ns < ?;");
        stmt.bind(1, static_cast<std::int64_t>(cutoff_utc_ns));
        deleted_alerts_out = static_cast<std::size_t>(stmt.exec());
      }
      txn.commit();
    }

    SQLite::Statement ckpt(*impl_->db, "PRAGMA wal_checkpoint(TRUNCATE);");
    (void)ckpt.executeStep();
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("PruneDqmOlderThan failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::QueryDqmMetrics(std::string_view source_id,
                                     std::int64_t from_utc_ns,
                                     std::int64_t to_utc_ns,
                                     std::vector<DqmMetric10sRecord>& out,
                                     std::string& error_out) const {
  error_out.clear();
  out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(
        *impl_->db,
        "SELECT source_id, ts_utc_ns, trigger_rate_hz, burst_count, temp_mean_max, "
        "       vt_mean_min, regime, summary_json "
        "FROM dqm_metrics_10s "
        "WHERE source_id = ? AND ts_utc_ns >= ? AND ts_utc_ns <= ? "
        "ORDER BY ts_utc_ns ASC;");
    stmt.bind(1, std::string(source_id));
    stmt.bind(2, static_cast<std::int64_t>(from_utc_ns));
    stmt.bind(3, static_cast<std::int64_t>(to_utc_ns));

    while (stmt.executeStep()) {
      DqmMetric10sRecord rec{};
      rec.source_id = stmt.getColumn(0).getString();
      rec.ts_utc_ns = static_cast<std::int64_t>(stmt.getColumn(1).getInt64());
      rec.trigger_rate_hz = stmt.getColumn(2).getDouble();
      rec.burst_count = static_cast<std::int64_t>(stmt.getColumn(3).getInt64());
      rec.temp_mean_max = stmt.getColumn(4).getDouble();
      rec.vt_mean_min = stmt.getColumn(5).getDouble();
      rec.regime = stmt.getColumn(6).getString();
      rec.summary_json = stmt.getColumn(7).getString();
      out.push_back(std::move(rec));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("QueryDqmMetrics failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::QueryDqmAlerts(std::int64_t from_utc_ns,
                                    std::int64_t to_utc_ns,
                                    std::vector<DqmAlertRecord>& out,
                                    std::string& error_out) const {
  error_out.clear();
  out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    error_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(
        *impl_->db,
        "SELECT id, ts_utc_ns, severity, alarm_type, detail_json "
        "FROM dqm_alerts "
        "WHERE ts_utc_ns >= ? AND ts_utc_ns <= ? "
        "ORDER BY ts_utc_ns ASC, id ASC;");
    stmt.bind(1, static_cast<std::int64_t>(from_utc_ns));
    stmt.bind(2, static_cast<std::int64_t>(to_utc_ns));

    while (stmt.executeStep()) {
      DqmAlertRecord rec{};
      rec.id = static_cast<std::int64_t>(stmt.getColumn(0).getInt64());
      rec.ts_utc_ns = static_cast<std::int64_t>(stmt.getColumn(1).getInt64());
      rec.severity = stmt.getColumn(2).getString();
      rec.alarm_type = stmt.getColumn(3).getString();
      rec.detail_json = stmt.getColumn(4).getString();
      out.push_back(std::move(rec));
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("QueryDqmAlerts failed: ") + ex.what();
    return false;
  }
}

bool SqliteDqmStore::VerifyIntegrity(std::string& detail_out) const {
  detail_out.clear();

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->db) {
    detail_out = "dqm store is not open";
    return false;
  }

  try {
    SQLite::Statement stmt(*impl_->db, "PRAGMA integrity_check;");
    std::vector<std::string> rows;
    while (stmt.executeStep()) {
      rows.push_back(stmt.getColumn(0).getString());
    }
    if (rows.size() != 1U || rows[0] != "ok") {
      detail_out = "dqm.db PRAGMA integrity_check failed";
      return false;
    }
    detail_out = "ok";
    return true;
  } catch (const std::exception& ex) {
    detail_out = std::string("SqliteDqmStore::VerifyIntegrity exception: ") + ex.what();
    return false;
  }
}

}  // namespace muon::conditions
