#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <sqlite3.h>
#include <zstd.h>

namespace muon::conditions::v3::detail {

namespace {

std::atomic<std::uint64_t> g_tmp_seq{0U};

void CloseFdNoThrow(int fd) noexcept {
  if (fd >= 0) {
    ::close(fd);
  }
}

bool FsyncFd(int fd, std::string& error_out, std::string_view label) {
  int rc = 0;
  do {
    rc = ::fsync(fd);
  } while (rc != 0 && errno == EINTR);
  if (rc != 0) {
    error_out = "fsync(" + std::string(label) + ") failed: " + std::strerror(errno);
    return false;
  }
  return true;
}

}  // namespace

struct SqliteStmtDeleter {
  void operator()(sqlite3_stmt* stmt) const noexcept;
};

struct SqliteDbDeleter {
  void operator()(sqlite3* db) const noexcept;
};

void SqliteStmtDeleter::operator()(sqlite3_stmt* stmt) const noexcept {
  if (stmt != nullptr) {
    sqlite3_finalize(stmt);
  }
}

void SqliteDbDeleter::operator()(sqlite3* db) const noexcept {
  if (db != nullptr) {
    sqlite3_close_v2(db);
  }
}

using UniqueSqliteStmt = std::unique_ptr<sqlite3_stmt, SqliteStmtDeleter>;
using UniqueSqliteDb = std::unique_ptr<sqlite3, SqliteDbDeleter>;

class ScopedStmtReset {
 public:
  explicit ScopedStmtReset(sqlite3_stmt* stmt) noexcept;
  ~ScopedStmtReset() noexcept;

  ScopedStmtReset(const ScopedStmtReset&) = delete;
  ScopedStmtReset& operator=(const ScopedStmtReset&) = delete;
  ScopedStmtReset(ScopedStmtReset&&) = delete;
  ScopedStmtReset& operator=(ScopedStmtReset&&) = delete;

  [[nodiscard]] sqlite3_stmt* get() const noexcept;

 private:
  sqlite3_stmt* stmt_;
};

ScopedStmtReset::ScopedStmtReset(sqlite3_stmt* stmt) noexcept : stmt_(stmt) {}

ScopedStmtReset::~ScopedStmtReset() noexcept {
  if (stmt_ != nullptr) {
    sqlite3_reset(stmt_);
    sqlite3_clear_bindings(stmt_);
  }
}

sqlite3_stmt* ScopedStmtReset::get() const noexcept {
  return stmt_;
}

std::int64_t NowUtcNs() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::uint64_t NextTempSeq() noexcept {
  return g_tmp_seq.fetch_add(1U, std::memory_order_relaxed);
}

bool PrepareStmt(sqlite3* db,
                 std::string_view sql,
                 UniqueSqliteStmt& out,
                 std::string& error_out) {
  out.reset();
  if (db == nullptr) {
    error_out = "sqlite db handle is null";
    return false;
  }
  sqlite3_stmt* raw = nullptr;
  const int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &raw, nullptr);
  if (rc != SQLITE_OK) {
    error_out = std::string("sqlite3_prepare_v2 failed: ") + sqlite3_errmsg(db);
    if (raw != nullptr) {
      sqlite3_finalize(raw);
    }
    return false;
  }
  out.reset(raw);
  return true;
}

bool ExecSql(sqlite3* db, std::string_view sql, std::string& error_out) {
  if (db == nullptr) {
    error_out = "sqlite db handle is null";
    return false;
  }
  // Ensure null-terminated copy for sqlite3_exec.
  const std::string sql_copy(sql);
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db, sql_copy.c_str(), nullptr, nullptr, &errmsg);
  if (rc != SQLITE_OK) {
    error_out = std::string("sqlite3_exec failed: ") +
                (errmsg != nullptr ? errmsg : sqlite3_errstr(rc));
    if (errmsg != nullptr) {
      sqlite3_free(errmsg);
    }
    return false;
  }
  return true;
}

bool QueryInt64Pragma(sqlite3* db,
                      std::string_view pragma_sql,
                      std::int64_t& value_out,
                      std::string& error_out) {
  UniqueSqliteStmt stmt;
  if (!PrepareStmt(db, pragma_sql, stmt, error_out)) {
    return false;
  }
  ScopedStmtReset guard(stmt.get());
  const int rc = sqlite3_step(stmt.get());
  if (rc != SQLITE_ROW) {
    error_out = std::string("pragma did not return a row (") + std::string(pragma_sql) +
                "): " + sqlite3_errmsg(db);
    return false;
  }
  value_out = static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(), 0));
  return true;
}

bool QueryTextPragma(sqlite3* db,
                     std::string_view pragma_sql,
                     std::string& value_out,
                     std::string& error_out) {
  UniqueSqliteStmt stmt;
  if (!PrepareStmt(db, pragma_sql, stmt, error_out)) {
    return false;
  }
  ScopedStmtReset guard(stmt.get());
  const int rc = sqlite3_step(stmt.get());
  if (rc != SQLITE_ROW) {
    error_out = std::string("pragma did not return a row (") + std::string(pragma_sql) +
                "): " + sqlite3_errmsg(db);
    return false;
  }
  const unsigned char* txt = sqlite3_column_text(stmt.get(), 0);
  const int bytes = sqlite3_column_bytes(stmt.get(), 0);
  if (txt == nullptr || bytes <= 0) {
    value_out.clear();
  } else {
    value_out.assign(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(bytes));
  }
  return true;
}

bool BindText(sqlite3_stmt* stmt, int idx, std::string_view text) {
  return sqlite3_bind_text(stmt,
                           idx,
                           text.empty() ? "" : text.data(),
                           static_cast<int>(text.size()),
                           SQLITE_TRANSIENT) == SQLITE_OK;
}

bool BindBlob(sqlite3_stmt* stmt, int idx, const void* data, std::size_t size) {
  return sqlite3_bind_blob64(stmt,
                             idx,
                             (size == 0U) ? "" : data,
                             static_cast<sqlite3_uint64>(size),
                             SQLITE_TRANSIENT) == SQLITE_OK;
}

bool BindOptionalText(sqlite3_stmt* stmt, int idx, const std::optional<std::string>& text) {
  if (!text.has_value()) {
    return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
  }
  return BindText(stmt, idx, *text);
}

bool BindOptionalInt64(sqlite3_stmt* stmt, int idx, const std::optional<std::int64_t>& val) {
  if (!val.has_value()) {
    return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
  }
  return sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*val)) == SQLITE_OK;
}

bool BindOptionalUInt64(sqlite3_stmt* stmt, int idx, const std::optional<std::uint64_t>& val) {
  if (!val.has_value()) {
    return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
  }
  return sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*val)) == SQLITE_OK;
}

std::string ColText(sqlite3_stmt* stmt, int col) {
  if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
    return {};
  }
  const unsigned char* txt = sqlite3_column_text(stmt, col);
  const int bytes = sqlite3_column_bytes(stmt, col);
  if (txt == nullptr || bytes <= 0) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(txt), static_cast<std::size_t>(bytes));
}

std::optional<std::string> ColOptionalText(sqlite3_stmt* stmt, int col) {
  if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
    return std::nullopt;
  }
  return ColText(stmt, col);
}

std::optional<std::int64_t> ColOptionalInt64(sqlite3_stmt* stmt, int col) {
  if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(sqlite3_column_int64(stmt, col));
}

std::string PercentEncodeFileUri(std::string_view path, std::string_view query) {
  std::string out = "file:";
  out.reserve(path.size() + query.size() + 16U);
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (unsigned char c : path) {
    if (c == '%' || c == '?' || c == '#' || c == ' ') {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0FU]);
      out.push_back(kHex[c & 0x0FU]);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  if (!query.empty()) {
    out.push_back('?');
    out.append(query);
  }
  return out;
}

bool DecompressZstdBounded(std::string_view zstd_bytes,
                           std::size_t max_bytes,
                           std::vector<unsigned char>& out,
                           std::string& error_out) {
  out.clear();
  if (zstd_bytes.empty()) {
    error_out = "zstd input is empty";
    return false;
  }
  const unsigned long long frame_size =
      ZSTD_getFrameContentSize(zstd_bytes.data(), zstd_bytes.size());
  if (frame_size == ZSTD_CONTENTSIZE_ERROR) {
    error_out = "invalid zstd frame header";
    return false;
  }
  if (frame_size != ZSTD_CONTENTSIZE_UNKNOWN) {
    if (frame_size > static_cast<unsigned long long>(max_bytes)) {
      error_out = "zstd frame uncompressed size exceeds limit (" + std::to_string(frame_size) +
                  " > " + std::to_string(max_bytes) + ")";
      return false;
    }
    out.resize(static_cast<std::size_t>(frame_size));
    const std::size_t res = ZSTD_decompress(
        out.data(), out.size(), zstd_bytes.data(), zstd_bytes.size());
    if (ZSTD_isError(res)) {
      out.clear();
      error_out = std::string("ZSTD_decompress failed: ") + ZSTD_getErrorName(res);
      return false;
    }
    out.resize(res);
    return true;
  }

  // Streaming fallback for unknown-content-size frames with strict max_bytes guard.
  std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> dstream(
      ZSTD_createDStream(), &ZSTD_freeDStream);
  if (!dstream) {
    error_out = "ZSTD_createDStream failed";
    return false;
  }
  const std::size_t init_res = ZSTD_initDStream(dstream.get());
  if (ZSTD_isError(init_res)) {
    error_out = std::string("ZSTD_initDStream failed: ") + ZSTD_getErrorName(init_res);
    return false;
  }

  ZSTD_inBuffer in_buf{zstd_bytes.data(), zstd_bytes.size(), 0U};
  const std::size_t chunk_size = ZSTD_DStreamOutSize();
  std::vector<unsigned char> scratch(chunk_size);
  while (in_buf.pos < in_buf.size) {
    ZSTD_outBuffer out_buf{scratch.data(), scratch.size(), 0U};
    const std::size_t ret = ZSTD_decompressStream(dstream.get(), &out_buf, &in_buf);
    if (ZSTD_isError(ret)) {
      out.clear();
      error_out = std::string("ZSTD_decompressStream failed: ") + ZSTD_getErrorName(ret);
      return false;
    }
    if (out.size() + out_buf.pos > max_bytes) {
      out.clear();
      error_out = "zstd stream uncompressed size exceeds limit (" + std::to_string(max_bytes) + ")";
      return false;
    }
    out.insert(out.end(), scratch.data(), scratch.data() + out_buf.pos);
    if (ret == 0U && in_buf.pos == in_buf.size) {
      break;
    }
  }
  return true;
}

bool CompressZstd(const void* data,
                  std::size_t size,
                  std::vector<std::uint8_t>& out,
                  std::string& error_out,
                  int level) {
  out.clear();
  const std::size_t bound = ZSTD_compressBound(size);
  if (ZSTD_isError(bound)) {
    error_out = std::string("ZSTD_compressBound failed: ") + ZSTD_getErrorName(bound);
    return false;
  }
  out.resize(bound);
  const std::size_t csize = ZSTD_compress(out.data(), out.size(), data, size, level);
  if (ZSTD_isError(csize)) {
    out.clear();
    error_out = std::string("ZSTD_compress failed: ") + ZSTD_getErrorName(csize);
    return false;
  }
  out.resize(csize);
  return true;
}

bool FsyncDirectory(const std::string& dir_path, std::string& error_out) {
  const std::string target = dir_path.empty() ? "." : dir_path;
  const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    error_out = "open(" + target + ") for fsync failed: " + std::strerror(errno);
    return false;
  }
  const bool ok = FsyncFd(fd, error_out, target);
  CloseFdNoThrow(fd);
  return ok;
}

std::string ParentDirectory(const std::string& path) {
  const std::size_t pos = path.rfind('/');
  if (pos == std::string::npos) {
    return ".";
  }
  if (pos == 0U) {
    return "/";
  }
  return path.substr(0U, pos);
}

bool EnsureDirectoryRecursive(const std::string& path, std::string& error_out) {
  if (path.empty() || path == ".") {
    return true;
  }
  std::string current;
  std::size_t pos = 0U;
  if (path.front() == '/') {
    current = "/";
    pos = 1U;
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
    pos = slash + 1U;
  }
  return true;
}

bool AtomicWriteFile(const std::string& dest_path,
                     const void* data,
                     std::size_t size,
                     std::string& error_out) {
  const std::string parent = ParentDirectory(dest_path);
  if (!EnsureDirectoryRecursive(parent, error_out)) {
    return false;
  }
  const std::string tmp_path =
      dest_path + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." +
      std::to_string(NextTempSeq());
  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (fd < 0) {
    error_out = "open(" + tmp_path + ") failed: " + std::strerror(errno);
    return false;
  }

  const char* ptr = static_cast<const char*>(data);
  std::size_t rem = size;
  while (rem > 0U) {
    const ssize_t n = ::write(fd, ptr, rem);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      error_out = "write(" + tmp_path + ") failed: " + std::strerror(errno);
      CloseFdNoThrow(fd);
      ::unlink(tmp_path.c_str());
      return false;
    }
    ptr += n;
    rem -= static_cast<std::size_t>(n);
  }
  if (!FsyncFd(fd, error_out, tmp_path)) {
    CloseFdNoThrow(fd);
    ::unlink(tmp_path.c_str());
    return false;
  }
  CloseFdNoThrow(fd);
  if (::rename(tmp_path.c_str(), dest_path.c_str()) != 0) {
    error_out = "rename(" + tmp_path + " -> " + dest_path + ") failed: " + std::strerror(errno);
    ::unlink(tmp_path.c_str());
    return false;
  }
  return FsyncDirectory(parent, error_out);
}

bool FsyncFileAndParent(const std::string& path, std::string& error_out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    error_out = "open(" + path + ") for fsync failed: " + std::strerror(errno);
    return false;
  }
  const bool ok = FsyncFd(fd, error_out, path);
  CloseFdNoThrow(fd);
  if (!ok) {
    return false;
  }
  return FsyncDirectory(ParentDirectory(path), error_out);
}

}  // namespace muon::conditions::v3::detail
