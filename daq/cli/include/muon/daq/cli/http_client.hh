#ifndef MUON_DAQ_CLI_HTTP_CLIENT_HH
#define MUON_DAQ_CLI_HTTP_CLIENT_HH

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace muon::daq::cli {

struct ParsedEndpoint {
  std::string host;
  std::uint16_t port{80};
  std::string base_path;
};

// Parses an http:// URL into host, port (default 80), and optional base_path
// (without trailing slash). Returns false and populates `error` on invalid URL
// or unsupported scheme.
bool ParseHttpEndpoint(const std::string& url, ParsedEndpoint& out, std::string& error);

struct HttpClientConfig {
  std::string endpoint{"http://127.0.0.1:8080"};
  int connect_timeout_ms{5000};
  int read_timeout_ms{15000};
};

struct HttpResponse {
  int status_code{0};
  std::string reason;
  std::map<std::string, std::string> headers;  // Lowercase header names.
  std::string body;
  std::string transport_error;

  bool ok() const noexcept {
    return transport_error.empty() && status_code >= 200 && status_code < 300;
  }

  std::string Header(const std::string& name) const;
};

struct SseEvent {
  std::string id;
  std::string event;
  std::string data;
};

struct SseResult {
  int status_code{0};
  std::map<std::string, std::string> headers;  // Lowercase header names.
  std::string error_body;
  std::string transport_error;
  std::size_t events_received{0};
  bool stopped_by_signal{false};
  bool stopped_by_callback{false};
  bool reached_max_events{false};
  bool timed_out{false};
  bool eof{false};
};

// Minimal zero-dependency POSIX HTTP/1.1 + Server-Sent Events (SSE) client.
// Supports IPv4/IPv6/localhost, poll()-based connect/read timeouts,
// Content-Length and Transfer-Encoding: chunked responses, and streaming
// text/event-stream consumption.
class HttpClient {
 public:
  explicit HttpClient(HttpClientConfig config = {});

  const HttpClientConfig& config() const noexcept { return config_; }

  HttpResponse Request(const std::string& method,
                       const std::string& path,
                       const std::string& body = {},
                       const std::string& content_type = {},
                       const std::map<std::string, std::string>& extra_headers = {}) const;

  // Streams text/event-stream from `path`, invoking `on_event` for each
  // complete SSE event. Returning false from `on_event` stops the stream.
  // - `timeout_ms`: total stream timeout in ms (<= 0 means unlimited).
  // - `max_events`: stop after N events (0 means unlimited).
  // - `stop_flag`: optional volatile sig_atomic_t set by a signal handler.
  SseResult StreamSse(const std::string& path,
                      const std::function<bool(const SseEvent&)>& on_event,
                      int timeout_ms = 0,
                      std::size_t max_events = 0,
                      const volatile std::sig_atomic_t* stop_flag = nullptr) const;

 private:
  HttpClientConfig config_;
};

}  // namespace muon::daq::cli

#endif  // MUON_DAQ_CLI_HTTP_CLIENT_HH
