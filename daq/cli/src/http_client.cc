#include "muon/daq/cli/http_client.hh"

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

namespace muon::daq::cli {

namespace {

using SteadyClock = std::chrono::steady_clock;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

std::string ToLowerAscii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

std::string TrimAscii(const std::string& s) {
  std::size_t start = 0;
  while (start < s.size() &&
         (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
    ++start;
  }
  std::size_t end = s.size();
  while (end > start &&
         (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
    --end;
  }
  return s.substr(start, end - start);
}

bool ContainsTokenCaseInsensitive(const std::string& haystack, const std::string& needle_lower) {
  return ToLowerAscii(haystack).find(needle_lower) != std::string::npos;
}

class ScopedFd {
 public:
  ScopedFd() = default;
  explicit ScopedFd(int fd) noexcept : fd_(fd) {}
  ~ScopedFd() { Reset(); }

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  ScopedFd(ScopedFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  ScopedFd& operator=(ScopedFd&& other) noexcept {
    if (this != &other) {
      Reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  void Reset(int new_fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = new_fd;
  }

  int get() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }

 private:
  int fd_{-1};
};

int RemainingMs(bool has_deadline, SteadyClock::time_point deadline) {
  if (!has_deadline) {
    return -1;
  }
  const auto now = SteadyClock::now();
  if (now >= deadline) {
    return 0;
  }
  const auto diff =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
  if (diff <= 0) {
    return 1;
  }
  if (diff > std::numeric_limits<int>::max()) {
    return std::numeric_limits<int>::max();
  }
  return static_cast<int>(diff);
}

bool IsStopped(const volatile std::sig_atomic_t* stop_flag) noexcept {
  return stop_flag != nullptr && (*stop_flag != 0);
}

ScopedFd ConnectTcp(const ParsedEndpoint& ep,
                    int timeout_ms,
                    const volatile std::sig_atomic_t* stop_flag,
                    std::string& error) {
  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  const std::string port_str = std::to_string(ep.port);
  struct addrinfo* res = nullptr;
  const int gai_rc = ::getaddrinfo(ep.host.c_str(), port_str.c_str(), &hints, &res);
  if (gai_rc != 0 || res == nullptr) {
    error = "failed to resolve host '" + ep.host + "': " + ::gai_strerror(gai_rc);
    return {};
  }

  const bool has_deadline = timeout_ms > 0;
  const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
  std::string last_err = "connection failed";

  for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    if (IsStopped(stop_flag)) {
      last_err = "interrupted by signal";
      break;
    }
    ScopedFd sock(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
    if (!sock.valid()) {
      last_err = std::string("socket(): ") + std::strerror(errno);
      continue;
    }

    const int flags = ::fcntl(sock.get(), F_GETFL, 0);
    if (flags < 0 || ::fcntl(sock.get(), F_SETFL, flags | O_NONBLOCK) != 0) {
      last_err = std::string("fcntl(O_NONBLOCK): ") + std::strerror(errno);
      continue;
    }

    const int rc = ::connect(sock.get(), ai->ai_addr, ai->ai_addrlen);
    if (rc == 0) {
      ::freeaddrinfo(res);
      return sock;
    }
    if (errno != EINPROGRESS) {
      last_err = std::string("connect(") + ep.host + ":" + port_str +
                 "): " + std::strerror(errno);
      continue;
    }

    for (;;) {
      if (IsStopped(stop_flag)) {
        last_err = "interrupted by signal";
        sock.Reset();
        break;
      }
      const int wait_ms = RemainingMs(has_deadline, deadline);
      if (has_deadline && wait_ms == 0) {
        last_err = "connect timeout after " + std::to_string(timeout_ms) + " ms";
        sock.Reset();
        break;
      }
      struct pollfd pfd {};
      pfd.fd = sock.get();
      pfd.events = POLLOUT;
      const int prc = ::poll(&pfd, 1, wait_ms);
      if (prc < 0) {
        if (errno == EINTR) {
          continue;
        }
        last_err = std::string("poll(connect): ") + std::strerror(errno);
        sock.Reset();
        break;
      }
      if (prc == 0) {
        last_err = "connect timeout after " + std::to_string(timeout_ms) + " ms";
        sock.Reset();
        break;
      }
      int so_err = 0;
      socklen_t so_len = sizeof(so_err);
      if (::getsockopt(sock.get(), SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0) {
        last_err = std::string("getsockopt(SO_ERROR): ") + std::strerror(errno);
        sock.Reset();
        break;
      }
      if (so_err != 0) {
        last_err = std::string("connect(") + ep.host + ":" + port_str +
                   "): " + std::strerror(so_err);
        sock.Reset();
        break;
      }
      ::freeaddrinfo(res);
      return sock;
    }
  }

  ::freeaddrinfo(res);
  error = last_err;
  return {};
}

bool SendAll(int fd,
             const std::string& data,
             int timeout_ms,
             const volatile std::sig_atomic_t* stop_flag,
             std::string& error) {
  const bool has_deadline = timeout_ms > 0;
  const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
  std::size_t sent = 0;

  while (sent < data.size()) {
    if (IsStopped(stop_flag)) {
      error = "interrupted by signal";
      return false;
    }
    const int wait_ms = RemainingMs(has_deadline, deadline);
    if (has_deadline && wait_ms == 0) {
      error = "send timeout";
      return false;
    }

    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int prc = ::poll(&pfd, 1, wait_ms);
    if (prc < 0) {
      if (errno == EINTR) {
        continue;
      }
      error = std::string("poll(send): ") + std::strerror(errno);
      return false;
    }
    if (prc == 0) {
      error = "send timeout";
      return false;
    }

    const ssize_t n =
        ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      error = std::string("send(): ") + std::strerror(errno);
      return false;
    }
    if (n == 0) {
      error = "connection closed during send";
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

enum class RecvStatus { kData, kEof, kTimeout, kSignal, kError };

RecvStatus RecvChunk(int fd,
                     char* buf,
                     std::size_t cap,
                     bool has_deadline,
                     SteadyClock::time_point deadline,
                     const volatile std::sig_atomic_t* stop_flag,
                     std::size_t& out_bytes,
                     std::string& error) {
  out_bytes = 0;
  for (;;) {
    if (IsStopped(stop_flag)) {
      return RecvStatus::kSignal;
    }
    int wait_ms = RemainingMs(has_deadline, deadline);
    if (has_deadline && wait_ms == 0) {
      return RecvStatus::kTimeout;
    }
    // Cap indefinite poll wait slightly when stop_flag is supplied so signals
    // delivered right before poll() are still observed promptly.
    if (!has_deadline && stop_flag != nullptr) {
      wait_ms = 200;
    }

    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int prc = ::poll(&pfd, 1, wait_ms);
    if (prc < 0) {
      if (errno == EINTR) {
        if (IsStopped(stop_flag)) {
          return RecvStatus::kSignal;
        }
        continue;
      }
      error = std::string("poll(recv): ") + std::strerror(errno);
      return RecvStatus::kError;
    }
    if (prc == 0) {
      if (has_deadline && SteadyClock::now() >= deadline) {
        return RecvStatus::kTimeout;
      }
      continue;
    }

    const ssize_t n = ::recv(fd, buf, cap, 0);
    if (n < 0) {
      if (errno == EINTR) {
        if (IsStopped(stop_flag)) {
          return RecvStatus::kSignal;
        }
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      error = std::string("recv(): ") + std::strerror(errno);
      return RecvStatus::kError;
    }
    if (n == 0) {
      return RecvStatus::kEof;
    }
    out_bytes = static_cast<std::size_t>(n);
    return RecvStatus::kData;
  }
}

std::string NormalizeRequestTarget(const ParsedEndpoint& ep, const std::string& path) {
  std::string target;
  if (!ep.base_path.empty()) {
    target = ep.base_path;
  }
  if (path.empty()) {
    if (target.empty()) {
      target = "/";
    }
  } else if (path[0] == '/') {
    target += path;
  } else {
    target.push_back('/');
    target += path;
  }
  return target;
}

std::string FormatHostHeader(const ParsedEndpoint& ep) {
  const bool is_ipv6 = ep.host.find(':') != std::string::npos;
  std::string host = is_ipv6 ? ("[" + ep.host + "]") : ep.host;
  if (ep.port != 80U) {
    host += ":" + std::to_string(ep.port);
  }
  return host;
}

bool ParseResponseHeaders(const std::string& header_block,
                          int& status_code,
                          std::string& reason,
                          std::map<std::string, std::string>& headers,
                          std::string& error) {
  std::size_t line_end = header_block.find("\r\n");
  std::size_t step = 2;
  if (line_end == std::string::npos) {
    line_end = header_block.find('\n');
    step = 1;
  }
  const std::string status_line =
      (line_end == std::string::npos) ? header_block : header_block.substr(0, line_end);

  // Expect: HTTP/1.1 200 OK
  if (status_line.rfind("HTTP/", 0) != 0) {
    error = "malformed HTTP status line: " + status_line;
    return false;
  }
  const std::size_t sp1 = status_line.find(' ');
  if (sp1 == std::string::npos) {
    error = "malformed HTTP status line: " + status_line;
    return false;
  }
  std::size_t code_start = sp1;
  while (code_start < status_line.size() && status_line[code_start] == ' ') {
    ++code_start;
  }
  const std::size_t sp2 = status_line.find(' ', code_start);
  const std::string code_str =
      (sp2 == std::string::npos) ? status_line.substr(code_start)
                                 : status_line.substr(code_start, sp2 - code_start);
  char* endptr = nullptr;
  const long code_val = std::strtol(code_str.c_str(), &endptr, 10);
  if (code_str.empty() || endptr == nullptr || *endptr != '\0' || code_val < 100 ||
      code_val > 599) {
    error = "invalid HTTP status code: " + code_str;
    return false;
  }
  status_code = static_cast<int>(code_val);
  reason = (sp2 == std::string::npos) ? std::string() : TrimAscii(status_line.substr(sp2 + 1));

  if (line_end == std::string::npos) {
    return true;
  }

  std::size_t pos = line_end + step;
  while (pos < header_block.size()) {
    std::size_t next = header_block.find("\r\n", pos);
    std::size_t cur_step = 2;
    if (next == std::string::npos) {
      next = header_block.find('\n', pos);
      cur_step = 1;
    }
    const std::string line =
        (next == std::string::npos) ? header_block.substr(pos)
                                    : header_block.substr(pos, next - pos);
    if (!line.empty()) {
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
        const std::string val = TrimAscii(line.substr(colon + 1));
        if (!key.empty()) {
          auto it = headers.find(key);
          if (it == headers.end()) {
            headers.emplace(key, val);
          } else {
            it->second += ", " + val;
          }
        }
      }
    }
    if (next == std::string::npos) {
      break;
    }
    pos = next + cur_step;
  }
  return true;
}

bool ReadHeaders(int fd,
                 bool has_deadline,
                 SteadyClock::time_point deadline,
                 const volatile std::sig_atomic_t* stop_flag,
                 std::string& header_block,
                 std::string& leftover,
                 std::string& error,
                 bool& stopped_by_signal,
                 bool& timed_out) {
  constexpr std::size_t kMaxHeaderBytes = 64U * 1024U;
  std::string raw;
  char buf[4096];

  for (;;) {
    std::size_t delim_pos = raw.find("\r\n\r\n");
    std::size_t delim_len = 4;
    if (delim_pos == std::string::npos) {
      delim_pos = raw.find("\n\n");
      delim_len = 2;
    }
    if (delim_pos != std::string::npos) {
      header_block = raw.substr(0, delim_pos);
      leftover = raw.substr(delim_pos + delim_len);
      return true;
    }
    if (raw.size() >= kMaxHeaderBytes) {
      error = "HTTP response headers exceed 64 KiB limit";
      return false;
    }

    std::size_t n = 0;
    const RecvStatus st =
        RecvChunk(fd, buf, sizeof(buf), has_deadline, deadline, stop_flag, n, error);
    if (st == RecvStatus::kData) {
      raw.append(buf, n);
      continue;
    }
    if (st == RecvStatus::kSignal) {
      stopped_by_signal = true;
      error = "interrupted by signal";
      return false;
    }
    if (st == RecvStatus::kTimeout) {
      timed_out = true;
      error = "timeout reading HTTP response headers";
      return false;
    }
    if (st == RecvStatus::kEof) {
      error = "connection closed before HTTP response headers completed";
      return false;
    }
    return false;
  }
}

// Incremental RFC 9112 chunked transfer-coding decoder.
class IncrementalChunkedDecoder {
 public:
  // Feeds raw bytes and appends decoded payload bytes to `out`.
  // Returns false on protocol syntax error (setting `error`).
  bool Feed(const char* data, std::size_t len, std::string& out, std::string& error) {
    buf_.append(data, len);
    for (;;) {
      if (state_ == State::kDone) {
        return true;
      }
      if (state_ == State::kChunkSize) {
        const std::size_t crlf = buf_.find("\r\n");
        if (crlf == std::string::npos) {
          if (buf_.size() > 1024U) {
            error = "chunk size line too long";
            return false;
          }
          return true;
        }
        std::string size_line = buf_.substr(0, crlf);
        buf_.erase(0, crlf + 2U);
        const std::size_t semi = size_line.find(';');
        if (semi != std::string::npos) {
          size_line.resize(semi);
        }
        size_line = TrimAscii(size_line);
        if (size_line.empty()) {
          error = "empty chunk size";
          return false;
        }
        char* endptr = nullptr;
        errno = 0;
        const unsigned long long sz = std::strtoull(size_line.c_str(), &endptr, 16);
        if (errno != 0 || endptr == nullptr || *endptr != '\0') {
          error = "invalid hex chunk size: " + size_line;
          return false;
        }
        remaining_chunk_bytes_ = static_cast<std::size_t>(sz);
        if (remaining_chunk_bytes_ == 0U) {
          state_ = State::kTrailer;
        } else {
          state_ = State::kChunkData;
        }
      } else if (state_ == State::kChunkData) {
        if (buf_.empty()) {
          return true;
        }
        const std::size_t take = std::min(remaining_chunk_bytes_, buf_.size());
        out.append(buf_.data(), take);
        buf_.erase(0, take);
        remaining_chunk_bytes_ -= take;
        if (remaining_chunk_bytes_ == 0U) {
          state_ = State::kChunkCrlf;
        }
      } else if (state_ == State::kChunkCrlf) {
        if (buf_.size() < 2U) {
          return true;
        }
        if (buf_[0] != '\r' || buf_[1] != '\n') {
          error = "missing CRLF after chunk payload";
          return false;
        }
        buf_.erase(0, 2U);
        state_ = State::kChunkSize;
      } else if (state_ == State::kTrailer) {
        // Consume optional trailer header lines until an empty CRLF line.
        if (buf_.size() >= 2U && buf_[0] == '\r' && buf_[1] == '\n') {
          buf_.erase(0, 2U);
          state_ = State::kDone;
          return true;
        }
        const std::size_t end_trailers = buf_.find("\r\n\r\n");
        if (end_trailers != std::string::npos) {
          buf_.erase(0, end_trailers + 4U);
          state_ = State::kDone;
          return true;
        }
        return true;
      }
    }
  }

  bool done() const noexcept { return state_ == State::kDone; }

 private:
  enum class State { kChunkSize, kChunkData, kChunkCrlf, kTrailer, kDone };
  State state_{State::kChunkSize};
  std::size_t remaining_chunk_bytes_{0};
  std::string buf_;
};

bool ReadFullBody(int fd,
                  const std::string& method,
                  int status_code,
                  const std::map<std::string, std::string>& headers,
                  std::string leftover,
                  bool has_deadline,
                  SteadyClock::time_point deadline,
                  const volatile std::sig_atomic_t* stop_flag,
                  std::string& out_body,
                  std::string& error) {
  out_body.clear();
  if (method == "HEAD" || status_code == 204 || status_code == 304) {
    return true;
  }

  const auto te_it = headers.find("transfer-encoding");
  const bool is_chunked =
      (te_it != headers.end() && ContainsTokenCaseInsensitive(te_it->second, "chunked"));

  char buf[8192];
  if (is_chunked) {
    IncrementalChunkedDecoder decoder;
    if (!leftover.empty() && !decoder.Feed(leftover.data(), leftover.size(), out_body, error)) {
      return false;
    }
    while (!decoder.done()) {
      std::size_t n = 0;
      const RecvStatus st =
          RecvChunk(fd, buf, sizeof(buf), has_deadline, deadline, stop_flag, n, error);
      if (st == RecvStatus::kData) {
        if (!decoder.Feed(buf, n, out_body, error)) {
          return false;
        }
        continue;
      }
      if (st == RecvStatus::kEof) {
        if (decoder.done()) {
          return true;
        }
        error = "unexpected EOF in chunked HTTP response";
        return false;
      }
      if (st == RecvStatus::kTimeout) {
        error = "timeout reading chunked HTTP response body";
        return false;
      }
      if (st == RecvStatus::kSignal) {
        error = "interrupted by signal";
        return false;
      }
      return false;
    }
    return true;
  }

  const auto cl_it = headers.find("content-length");
  if (cl_it != headers.end()) {
    char* endptr = nullptr;
    errno = 0;
    const unsigned long long expected = std::strtoull(cl_it->second.c_str(), &endptr, 10);
    if (errno != 0 || cl_it->second.empty() || endptr == nullptr || *endptr != '\0') {
      error = "invalid Content-Length header: " + cl_it->second;
      return false;
    }
    const std::size_t want = static_cast<std::size_t>(expected);
    out_body.reserve(want);
    if (leftover.size() >= want) {
      out_body.assign(leftover.data(), want);
      return true;
    }
    out_body.append(leftover);
    while (out_body.size() < want) {
      const std::size_t to_read = std::min(sizeof(buf), want - out_body.size());
      std::size_t n = 0;
      const RecvStatus st =
          RecvChunk(fd, buf, to_read, has_deadline, deadline, stop_flag, n, error);
      if (st == RecvStatus::kData) {
        out_body.append(buf, n);
        continue;
      }
      if (st == RecvStatus::kEof) {
        error = "unexpected EOF before Content-Length bytes received";
        return false;
      }
      if (st == RecvStatus::kTimeout) {
        error = "timeout reading HTTP response body";
        return false;
      }
      if (st == RecvStatus::kSignal) {
        error = "interrupted by signal";
        return false;
      }
      return false;
    }
    return true;
  }

  // Connection: close EOF-delimited body.
  out_body.append(leftover);
  for (;;) {
    std::size_t n = 0;
    const RecvStatus st =
        RecvChunk(fd, buf, sizeof(buf), has_deadline, deadline, stop_flag, n, error);
    if (st == RecvStatus::kData) {
      out_body.append(buf, n);
      continue;
    }
    if (st == RecvStatus::kEof) {
      return true;
    }
    if (st == RecvStatus::kTimeout) {
      error = "timeout reading HTTP response body";
      return false;
    }
    if (st == RecvStatus::kSignal) {
      error = "interrupted by signal";
      return false;
    }
    return false;
  }
}

class SseParser {
 public:
  // Feeds decoded bytes. Invokes `on_event` on each complete event.
  // Returns false if `on_event` requested early termination.
  bool Feed(const char* data,
            std::size_t len,
            const std::function<bool(const SseEvent&)>& on_event) {
    for (std::size_t i = 0; i < len; ++i) {
      const char c = data[i];
      if (skip_lf_) {
        skip_lf_ = false;
        if (c == '\n') {
          continue;
        }
      }
      if (c == '\r') {
        skip_lf_ = true;
        if (!ProcessLine(on_event)) {
          return false;
        }
        line_.clear();
      } else if (c == '\n') {
        if (!ProcessLine(on_event)) {
          return false;
        }
        line_.clear();
      } else {
        line_.push_back(c);
      }
    }
    return true;
  }

 private:
  bool ProcessLine(const std::function<bool(const SseEvent&)>& on_event) {
    if (line_.empty()) {
      if (has_data_) {
        if (!current_.data.empty() && current_.data.back() == '\n') {
          current_.data.pop_back();
        }
        SseEvent emitted;
        emitted.id = last_event_id_;
        emitted.event = current_.event.empty() ? std::string("message") : current_.event;
        emitted.data = std::move(current_.data);
        current_ = SseEvent{};
        has_data_ = false;
        if (on_event && !on_event(emitted)) {
          return false;
        }
      } else {
        current_.event.clear();
      }
      return true;
    }

    if (line_[0] == ':') {
      // SSE comment / keep-alive line.
      return true;
    }

    std::string field;
    std::string value;
    const std::size_t colon = line_.find(':');
    if (colon == std::string::npos) {
      field = line_;
    } else {
      field = line_.substr(0, colon);
      std::size_t val_start = colon + 1U;
      if (val_start < line_.size() && line_[val_start] == ' ') {
        ++val_start;
      }
      value = line_.substr(val_start);
    }

    if (field == "data") {
      current_.data += value;
      current_.data.push_back('\n');
      has_data_ = true;
    } else if (field == "event") {
      current_.event = value;
    } else if (field == "id") {
      if (value.find('\0') == std::string::npos) {
        last_event_id_ = value;
      }
    }
    return true;
  }

  std::string line_;
  bool skip_lf_{false};
  std::string last_event_id_;
  SseEvent current_;
  bool has_data_{false};
};

}  // namespace

bool ParseHttpEndpoint(const std::string& url, ParsedEndpoint& out, std::string& error) {
  out = ParsedEndpoint{};
  error.clear();

  const std::string scheme_sep = "://";
  const std::size_t sep_pos = url.find(scheme_sep);
  if (sep_pos == std::string::npos) {
    error = "invalid endpoint URL (expected http://host[:port]): " + url;
    return false;
  }
  const std::string scheme = ToLowerAscii(url.substr(0, sep_pos));
  if (scheme != "http") {
    error = "unsupported URL scheme '" + scheme + "' (only http:// is supported)";
    return false;
  }

  const std::size_t auth_start = sep_pos + scheme_sep.size();
  const std::size_t path_pos = url.find('/', auth_start);
  const std::string authority =
      (path_pos == std::string::npos) ? url.substr(auth_start)
                                      : url.substr(auth_start, path_pos - auth_start);
  std::string base_path = (path_pos == std::string::npos) ? std::string() : url.substr(path_pos);

  while (base_path.size() > 1U && base_path.back() == '/') {
    base_path.pop_back();
  }
  if (base_path == "/") {
    base_path.clear();
  }

  if (authority.empty()) {
    error = "empty host in endpoint URL: " + url;
    return false;
  }

  std::string host;
  std::string port_str;
  if (authority[0] == '[') {
    const std::size_t close_bracket = authority.find(']');
    if (close_bracket == std::string::npos) {
      error = "unterminated IPv6 literal in endpoint URL: " + url;
      return false;
    }
    host = authority.substr(1, close_bracket - 1);
    if (close_bracket + 1U < authority.size()) {
      if (authority[close_bracket + 1U] != ':') {
        error = "invalid authority in endpoint URL: " + url;
        return false;
      }
      port_str = authority.substr(close_bracket + 2U);
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
      host = authority.substr(0, colon);
      port_str = authority.substr(colon + 1U);
    } else {
      host = authority;
    }
  }

  if (host.empty()) {
    error = "empty host in endpoint URL: " + url;
    return false;
  }

  std::uint16_t port = 80U;
  if (!port_str.empty()) {
    char* endptr = nullptr;
    errno = 0;
    const unsigned long val = std::strtoul(port_str.c_str(), &endptr, 10);
    if (errno != 0 || endptr == nullptr || *endptr != '\0' || val == 0UL || val > 65535UL) {
      error = "invalid port '" + port_str + "' in endpoint URL: " + url;
      return false;
    }
    port = static_cast<std::uint16_t>(val);
  }

  out.host = std::move(host);
  out.port = port;
  out.base_path = std::move(base_path);
  return true;
}

std::string HttpResponse::Header(const std::string& name) const {
  const auto it = headers.find(ToLowerAscii(name));
  return (it == headers.end()) ? std::string() : it->second;
}

HttpClient::HttpClient(HttpClientConfig config) : config_(std::move(config)) {}

HttpResponse HttpClient::Request(const std::string& method,
                                 const std::string& path,
                                 const std::string& body,
                                 const std::string& content_type,
                                 const std::map<std::string, std::string>& extra_headers) const {
  HttpResponse resp{};
  ParsedEndpoint ep{};
  if (!ParseHttpEndpoint(config_.endpoint, ep, resp.transport_error)) {
    return resp;
  }

  ScopedFd sock = ConnectTcp(ep, config_.connect_timeout_ms, nullptr, resp.transport_error);
  if (!sock.valid()) {
    return resp;
  }

  std::ostringstream req;
  req << method << " " << NormalizeRequestTarget(ep, path) << " HTTP/1.1\r\n"
      << "Host: " << FormatHostHeader(ep) << "\r\n"
      << "User-Agent: muon_daqctl/0.2\r\n"
      << "Accept: */*\r\n"
      << "Connection: close\r\n";
  for (const auto& kv : extra_headers) {
    if (!kv.first.empty()) {
      req << kv.first << ": " << kv.second << "\r\n";
    }
  }
  if (!content_type.empty()) {
    req << "Content-Type: " << content_type << "\r\n";
  }
  if (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
    req << "Content-Length: " << body.size() << "\r\n";
  }
  req << "\r\n" << body;

  if (!SendAll(sock.get(), req.str(), config_.read_timeout_ms, nullptr, resp.transport_error)) {
    return resp;
  }

  const bool has_deadline = config_.read_timeout_ms > 0;
  const auto deadline = SteadyClock::now() + std::chrono::milliseconds(config_.read_timeout_ms);

  std::string header_block;
  std::string leftover;
  bool stopped_by_signal = false;
  bool timed_out = false;
  if (!ReadHeaders(sock.get(),
                   has_deadline,
                   deadline,
                   nullptr,
                   header_block,
                   leftover,
                   resp.transport_error,
                   stopped_by_signal,
                   timed_out)) {
    return resp;
  }

  if (!ParseResponseHeaders(
          header_block, resp.status_code, resp.reason, resp.headers, resp.transport_error)) {
    return resp;
  }

  if (!ReadFullBody(sock.get(),
                    method,
                    resp.status_code,
                    resp.headers,
                    std::move(leftover),
                    has_deadline,
                    deadline,
                    nullptr,
                    resp.body,
                    resp.transport_error)) {
    return resp;
  }

  return resp;
}

SseResult HttpClient::StreamSse(const std::string& path,
                                const std::function<bool(const SseEvent&)>& on_event,
                                int timeout_ms,
                                std::size_t max_events,
                                const volatile std::sig_atomic_t* stop_flag) const {
  SseResult result{};
  ParsedEndpoint ep{};
  if (!ParseHttpEndpoint(config_.endpoint, ep, result.transport_error)) {
    return result;
  }

  const bool has_stream_deadline = timeout_ms > 0;
  const auto stream_deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);

  int connect_budget = config_.connect_timeout_ms;
  if (has_stream_deadline && (connect_budget <= 0 || timeout_ms < connect_budget)) {
    connect_budget = timeout_ms;
  }

  ScopedFd sock = ConnectTcp(ep, connect_budget, stop_flag, result.transport_error);
  if (!sock.valid()) {
    if (IsStopped(stop_flag)) {
      result.stopped_by_signal = true;
      result.transport_error.clear();
    }
    return result;
  }

  std::ostringstream req;
  req << "GET " << NormalizeRequestTarget(ep, path) << " HTTP/1.1\r\n"
      << "Host: " << FormatHostHeader(ep) << "\r\n"
      << "User-Agent: muon_daqctl/0.2\r\n"
      << "Accept: text/event-stream\r\n"
      << "Cache-Control: no-cache\r\n"
      << "Connection: keep-alive\r\n\r\n";

  int send_budget = config_.read_timeout_ms;
  if (has_stream_deadline) {
    const int rem = RemainingMs(true, stream_deadline);
    if (rem <= 0) {
      result.timed_out = true;
      return result;
    }
    if (send_budget <= 0 || rem < send_budget) {
      send_budget = rem;
    }
  }
  if (!SendAll(sock.get(), req.str(), send_budget, stop_flag, result.transport_error)) {
    if (IsStopped(stop_flag)) {
      result.stopped_by_signal = true;
      result.transport_error.clear();
    }
    return result;
  }

  // Wait for response headers with bounded timeout.
  const bool has_hdr_deadline = has_stream_deadline || (config_.read_timeout_ms > 0);
  SteadyClock::time_point hdr_deadline = stream_deadline;
  if (config_.read_timeout_ms > 0) {
    const auto read_dl = SteadyClock::now() + std::chrono::milliseconds(config_.read_timeout_ms);
    if (!has_stream_deadline || read_dl < hdr_deadline) {
      hdr_deadline = read_dl;
    }
  }

  std::string header_block;
  std::string leftover;
  bool hdr_sig = false;
  bool hdr_timeout = false;
  if (!ReadHeaders(sock.get(),
                   has_hdr_deadline,
                   hdr_deadline,
                   stop_flag,
                   header_block,
                   leftover,
                   result.transport_error,
                   hdr_sig,
                   hdr_timeout)) {
    if (hdr_sig) {
      result.stopped_by_signal = true;
      result.transport_error.clear();
    } else if (hdr_timeout && has_stream_deadline && SteadyClock::now() >= stream_deadline) {
      result.timed_out = true;
      result.transport_error.clear();
    }
    return result;
  }

  std::string reason;
  if (!ParseResponseHeaders(
          header_block, result.status_code, reason, result.headers, result.transport_error)) {
    return result;
  }

  if (result.status_code < 200 || result.status_code >= 300) {
    std::string body_err;
    (void)ReadFullBody(sock.get(),
                       "GET",
                       result.status_code,
                       result.headers,
                       std::move(leftover),
                       has_hdr_deadline,
                       hdr_deadline,
                       stop_flag,
                       result.error_body,
                       body_err);
    return result;
  }

  const auto te_it = result.headers.find("transfer-encoding");
  const bool is_chunked =
      (te_it != result.headers.end() && ContainsTokenCaseInsensitive(te_it->second, "chunked"));

  IncrementalChunkedDecoder chunk_decoder;
  SseParser parser;

  auto dispatch = [&](const SseEvent& ev) -> bool {
    ++result.events_received;
    const bool keep_going = on_event ? on_event(ev) : true;
    if (!keep_going) {
      result.stopped_by_callback = true;
      return false;
    }
    if (max_events > 0U && result.events_received >= max_events) {
      result.reached_max_events = true;
      return false;
    }
    return true;
  };

  auto feed_wire_bytes = [&](const char* data, std::size_t len) -> bool {
    if (len == 0U) {
      return true;
    }
    if (is_chunked) {
      std::string decoded;
      if (!chunk_decoder.Feed(data, len, decoded, result.transport_error)) {
        return false;
      }
      if (!decoded.empty() && !parser.Feed(decoded.data(), decoded.size(), dispatch)) {
        return false;
      }
      if (chunk_decoder.done()) {
        result.eof = true;
        return false;
      }
      return true;
    }
    return parser.Feed(data, len, dispatch);
  };

  if (!leftover.empty()) {
    if (!feed_wire_bytes(leftover.data(), leftover.size())) {
      return result;
    }
  }

  char buf[4096];
  for (;;) {
    std::size_t n = 0;
    const RecvStatus st = RecvChunk(sock.get(),
                                    buf,
                                    sizeof(buf),
                                    has_stream_deadline,
                                    stream_deadline,
                                    stop_flag,
                                    n,
                                    result.transport_error);
    if (st == RecvStatus::kData) {
      if (!feed_wire_bytes(buf, n)) {
        return result;
      }
      continue;
    }
    if (st == RecvStatus::kSignal) {
      result.stopped_by_signal = true;
      return result;
    }
    if (st == RecvStatus::kTimeout) {
      result.timed_out = true;
      return result;
    }
    if (st == RecvStatus::kEof) {
      result.eof = true;
      return result;
    }
    return result;
  }
}

}  // namespace muon::daq::cli
