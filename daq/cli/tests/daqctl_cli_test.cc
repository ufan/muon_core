#include "muon/daq/cli/http_client.hh"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

namespace fs = std::filesystem;

using muon::daq::cli::HttpClient;
using muon::daq::cli::HttpClientConfig;
using muon::daq::cli::HttpResponse;
using muon::daq::cli::ParsedEndpoint;
using muon::daq::cli::ParseHttpEndpoint;
using muon::daq::cli::SseEvent;
using muon::daq::cli::SseResult;

#define CHECK(cond, msg)                                                                   \
  do {                                                                                     \
    if (!(cond)) {                                                                         \
      std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " << (msg) << std::endl; \
      return false;                                                                        \
    }                                                                                      \
  } while (0)

int PickFreeTcpPort() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return -1;
  }
  const int port = ntohs(addr.sin_port);
  ::close(fd);
  return port;
}

struct CmdResult {
  int exit_code{-1};
  std::string stdout_str;
  std::string stderr_str;
};

CmdResult RunSubprocess(const std::string& bin, const std::vector<std::string>& args) {
  CmdResult out{};
  int stdout_pipe[2]{-1, -1};
  int stderr_pipe[2]{-1, -1};
  if (::pipe(stdout_pipe) != 0 || ::pipe(stderr_pipe) != 0) {
    return out;
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(stdout_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[0]);
    ::close(stderr_pipe[1]);
    return out;
  }

  if (pid == 0) {
    ::dup2(stdout_pipe[1], STDOUT_FILENO);
    ::dup2(stderr_pipe[1], STDERR_FILENO);
    ::close(stdout_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[0]);
    ::close(stderr_pipe[1]);

    std::vector<char*> argv;
    argv.reserve(args.size() + 2U);
    argv.push_back(const_cast<char*>(bin.c_str()));
    for (const auto& a : args) {
      argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(bin.c_str(), argv.data());
    ::_exit(127);
  }

  ::close(stdout_pipe[1]);
  ::close(stderr_pipe[1]);

  // Drain both pipes via poll() to avoid pipe deadlock.
  struct pollfd pfds[2]{};
  pfds[0].fd = stdout_pipe[0];
  pfds[0].events = POLLIN;
  pfds[1].fd = stderr_pipe[0];
  pfds[1].events = POLLIN;

  int open_cnt = 2;
  char buf[4096];
  while (open_cnt > 0) {
    const int prc = ::poll(pfds, 2, 10000);
    if (prc <= 0) {
      if (prc < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    for (int i = 0; i < 2; ++i) {
      if (pfds[i].fd < 0) {
        continue;
      }
      if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
        const ssize_t n = ::read(pfds[i].fd, buf, sizeof(buf));
        if (n > 0) {
          if (i == 0) {
            out.stdout_str.append(buf, static_cast<std::size_t>(n));
          } else {
            out.stderr_str.append(buf, static_cast<std::size_t>(n));
          }
        } else {
          ::close(pfds[i].fd);
          pfds[i].fd = -1;
          --open_cnt;
        }
      }
    }
  }
  if (pfds[0].fd >= 0) ::close(pfds[0].fd);
  if (pfds[1].fd >= 0) ::close(pfds[1].fd);

  int status = 0;
  ::waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    out.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    out.exit_code = 128 + WTERMSIG(status);
  }
  return out;
}

// Tiny POSIX embedded HTTP/1.1 + Chunked + SSE server for deterministic unit testing.
class EmbeddedMockHttpServer {
 public:
  EmbeddedMockHttpServer() = default;
  ~EmbeddedMockHttpServer() { Stop(); }

  bool Start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return false;
    }
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    port_ = ntohs(addr.sin_port);
    if (::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }

    stop_.store(false);
    thread_ = std::thread([this]() { ServeLoop(); });
    return true;
  }

  void Stop() {
    stop_.store(true);
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  int port() const noexcept { return port_; }
  std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

 private:
  static void SendString(int fd, const std::string& s) {
    std::size_t off = 0;
    while (off < s.size()) {
      const ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
      if (n <= 0) {
        break;
      }
      off += static_cast<std::size_t>(n);
    }
  }

  void HandleClient(int fd) {
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos) {
      const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) {
        ::close(fd);
        return;
      }
      req.append(buf, static_cast<std::size_t>(n));
    }

    const std::size_t line_end = req.find("\r\n");
    const std::string req_line = req.substr(0, line_end);
    std::istringstream iss(req_line);
    std::string method;
    std::string path;
    iss >> method >> path;

    if (path == "/chunked") {
      const std::string resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: application/json\r\n"
          "Transfer-Encoding: chunked\r\n"
          "Connection: close\r\n\r\n"
          "a;ext=1\r\n"
          "{\"hello\":\"\r\n"
          "7\r\n"
          "world\"}\r\n"
          "0\r\n\r\n";
      SendString(fd, resp);
    } else if (path == "/conflict") {
      const std::string body =
          R"({"type":"https://muon.local/problems/invalid-state-transition","title":"Command rejected in current state","status":409,"detail":"cannot start while disconnected","error_code":"FSM_REJECTED","request_id":"req-mock-409"})";
      const std::string resp =
          "HTTP/1.1 409 Conflict\r\n"
          "Content-Type: application/problem+json\r\n"
          "Content-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      SendString(fd, resp);
    } else if (path == "/sse") {
      const std::string hdr =
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/event-stream\r\n"
          "Cache-Control: no-cache\r\n"
          "Connection: keep-alive\r\n\r\n";
      SendString(fd, hdr);
      SendString(fd, ": keep-alive comment\n\n");
      SendString(fd, "id: 1\nevent: status\ndata: {\"specversion\":\"1.0\",\"muonseqno\":1}\n\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      SendString(fd, "id: 2\nevent: status\ndata: line1\ndata: line2\n\n");
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      SendString(fd, "id: 3\nevent: status\ndata: {\"specversion\":\"1.0\",\"muonseqno\":3}\n\n");
    } else if (path == "/sse-chunked") {
      const std::string hdr =
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/event-stream\r\n"
          "Transfer-Encoding: chunked\r\n\r\n";
      SendString(fd, hdr);
      const std::string ev1 = "event: status\ndata: {\"seq\":10}\n\n";
      const std::string ev2 = "event: status\ndata: {\"seq\":11}\n\n";
      std::ostringstream oss;
      oss << std::hex << ev1.size() << "\r\n" << ev1 << "\r\n";
      oss << std::hex << ev2.size() << "\r\n" << ev2 << "\r\n";
      oss << "0\r\n\r\n";
      SendString(fd, oss.str());
    } else if (path == "/sse-slow") {
      const std::string hdr =
          "HTTP/1.1 200 OK\r\n"
          "Content-Type: text/event-stream\r\n\r\n";
      SendString(fd, hdr);
      // Hold open briefly without sending events to test timeout_ms.
      for (int i = 0; i < 20 && !stop_.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    } else if (path == "/api/v1/daq/runs") {
      const std::string body = R"(["run-20260101T000000Z-0001","run-20260101T010000Z-0002"])";
      const std::string resp =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      SendString(fd, resp);
    } else if (path == "/api/v1/daq/runs/run-20260101T000000Z-0001") {
      const std::string body =
          R"({"schema_version":1,"run_id":"run-20260101T000000Z-0001","target":"fx3-mock","device_id":"dev-1","storage_profile":"emmc_only","segments":[]})";
      const std::string resp =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      SendString(fd, resp);
    } else {
      const std::string body =
          R"({"type":"https://muon.local/problems/not-found","title":"Not Found","status":404,"detail":"unknown route","error_code":"NOT_FOUND"})";
      const std::string resp =
          "HTTP/1.1 404 Not Found\r\nContent-Type: application/problem+json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      SendString(fd, resp);
    }
    ::close(fd);
  }

  void ServeLoop() {
    while (!stop_.load()) {
      struct pollfd pfd {};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      const int prc = ::poll(&pfd, 1, 100);
      if (prc <= 0) {
        continue;
      }
      int cfd = ::accept(listen_fd_, nullptr, nullptr);
      if (cfd >= 0) {
        HandleClient(cfd);
      }
    }
  }

  int listen_fd_{-1};
  int port_{0};
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

bool TestEndpointParsing() {
  ParsedEndpoint ep{};
  std::string err;

  CHECK(ParseHttpEndpoint("http://127.0.0.1:8080", ep, err), err);
  CHECK(ep.host == "127.0.0.1" && ep.port == 8080 && ep.base_path.empty(),
        "parsed IPv4 + explicit port");

  CHECK(ParseHttpEndpoint("http://localhost", ep, err), err);
  CHECK(ep.host == "localhost" && ep.port == 80 && ep.base_path.empty(),
        "default port 80");

  CHECK(ParseHttpEndpoint("http://[::1]:9090/prefix/", ep, err), err);
  CHECK(ep.host == "::1" && ep.port == 9090 && ep.base_path == "/prefix",
        "IPv6 + base_path");

  CHECK(!ParseHttpEndpoint("https://127.0.0.1:8080", ep, err), "reject https");
  CHECK(!ParseHttpEndpoint("http://127.0.0.1:70000", ep, err), "reject port > 65535");
  CHECK(!ParseHttpEndpoint("http://:8080", ep, err), "reject empty host");
  return true;
}

bool TestHttpClientUnit(const std::string& cli_bin) {
  EmbeddedMockHttpServer mock;
  CHECK(mock.Start(), "start embedded mock HTTP server");

  HttpClientConfig cfg{};
  cfg.endpoint = mock.endpoint();
  cfg.connect_timeout_ms = 2000;
  cfg.read_timeout_ms = 2000;
  HttpClient client(cfg);

  // 1. Chunked transfer encoding decoding.
  {
    const HttpResponse r = client.Request("GET", "/chunked");
    CHECK(r.ok(), "chunked GET 200: " + r.transport_error);
    const auto j = nlohmann::json::parse(r.body);
    CHECK(j.at("hello") == "world", "chunked body reassembled cleanly");
  }

  // 2. 409 Conflict RFC 9457 ProblemDetails.
  {
    const HttpResponse r = client.Request("POST", "/conflict", "{}", "application/json");
    CHECK(r.transport_error.empty() && r.status_code == 409, "409 status code");
    CHECK(r.Header("Content-Type") == "application/problem+json", "problem+json header");
    const auto j = nlohmann::json::parse(r.body);
    CHECK(j.at("error_code") == "FSM_REJECTED", "problem error_code");
  }

  // 3. Unchunked SSE + comments + multi-line data + max_events.
  {
    std::vector<SseEvent> events;
    const SseResult sr = client.StreamSse(
        "/sse",
        [&](const SseEvent& ev) {
          events.push_back(ev);
          return true;
        },
        3000,
        2);
    CHECK(sr.transport_error.empty() && sr.status_code == 200, "SSE status 200");
    CHECK(sr.reached_max_events && events.size() == 2U, "SSE max_events == 2");
    CHECK(events[0].id == "1" && events[0].event == "status", "SSE event 1 metadata");
    CHECK(events[1].id == "2" && events[1].data == "line1\nline2",
          "SSE multi-line data concatenation");
  }

  // 4. Chunked SSE stream.
  {
    std::vector<SseEvent> events;
    const SseResult sr = client.StreamSse(
        "/sse-chunked",
        [&](const SseEvent& ev) {
          events.push_back(ev);
          return true;
        },
        3000,
        0);
    CHECK(sr.transport_error.empty() && sr.eof && events.size() == 2U, "chunked SSE 2 events");
    CHECK(nlohmann::json::parse(events[1].data).at("seq") == 11, "chunked SSE payload");
  }

  // 5. SSE timeout handling.
  {
    const SseResult sr = client.StreamSse(
        "/sse-slow", [](const SseEvent&) { return true; }, 120, 0);
    CHECK(sr.transport_error.empty() && sr.timed_out && sr.events_received == 0U,
          "SSE stream timeout");
  }

  // 6. CLI runs list & runs get against mock server.
  {
    const CmdResult rlist =
        RunSubprocess(cli_bin, {"--endpoint", mock.endpoint(), "runs", "list", "--json"});
    CHECK(rlist.exit_code == 0, "runs list exit 0: " + rlist.stderr_str);
    const auto arr = nlohmann::json::parse(rlist.stdout_str);
    CHECK(arr.is_array() && arr.size() == 2U, "runs list JSON array");

    const CmdResult rget = RunSubprocess(
        cli_bin,
        {"--endpoint", mock.endpoint(), "runs", "get", "run-20260101T000000Z-0001", "--json"});
    CHECK(rget.exit_code == 0, "runs get exit 0: " + rget.stderr_str);
    CHECK(nlohmann::json::parse(rget.stdout_str).at("run_id") == "run-20260101T000000Z-0001",
          "runs get run_id");
  }

  // 7. CLI usage error & transport error -> exit code 2.
  {
    const CmdResult bad_cli = RunSubprocess(cli_bin, {"unknown-subcmd"});
    CHECK(bad_cli.exit_code == 2, "unknown subcmd exit 2");

    const int dead_port = PickFreeTcpPort();
    const CmdResult unreach = RunSubprocess(
        cli_bin,
        {"--endpoint",
         "http://127.0.0.1:" + std::to_string(dead_port),
         "--timeout-ms",
         "500",
         "status"});
    CHECK(unreach.exit_code == 2, "unreachable endpoint exit 2");
  }

  // 8. CLI watch cleanly handles SIGINT and exits 0.
  {
    const pid_t wpid = ::fork();
    CHECK(wpid >= 0, "fork watch SIGINT test");
    if (wpid == 0) {
      int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
        ::close(devnull);
      }
      std::vector<std::string> wargs = {
          "--endpoint", mock.endpoint(), "watch", "--path", "/sse-slow", "--timeout-s", "5"};
      std::vector<char*> argv;
      argv.push_back(const_cast<char*>(cli_bin.c_str()));
      for (auto& a : wargs) {
        argv.push_back(const_cast<char*>(a.c_str()));
      }
      argv.push_back(nullptr);
      ::execv(cli_bin.c_str(), argv.data());
      ::_exit(127);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ::kill(wpid, SIGINT);
    int status = 0;
    ::waitpid(wpid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "watch exits 0 cleanly on SIGINT");
  }

  mock.Stop();
  return true;
}

std::string ResolveDaemonBinary() {
  if (const char* env = std::getenv("MUON_DAQD_BIN")) {
    if (env[0] != '\0' && ::access(env, X_OK) == 0) {
      return std::string(env);
    }
  }
#ifdef MUON_DAQD_BIN_DEFAULT
  if (::access(MUON_DAQD_BIN_DEFAULT, X_OK) == 0) {
    return std::string(MUON_DAQD_BIN_DEFAULT);
  }
#endif
  return {};
}

class ScopedChildProcess {
 public:
  ScopedChildProcess() = default;
  explicit ScopedChildProcess(pid_t pid) noexcept : pid_(pid) {}
  ~ScopedChildProcess() { Stop(); }

  ScopedChildProcess(const ScopedChildProcess&) = delete;
  ScopedChildProcess& operator=(const ScopedChildProcess&) = delete;

  void Stop() noexcept {
    if (pid_ <= 0) {
      return;
    }
    ::kill(pid_, SIGTERM);
    for (int i = 0; i < 40; ++i) {
      int status = 0;
      const pid_t r = ::waitpid(pid_, &status, WNOHANG);
      if (r == pid_) {
        pid_ = -1;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(pid_, SIGKILL);
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
  }

  pid_t pid() const noexcept { return pid_; }

 private:
  pid_t pid_{-1};
};

bool TestLiveDaemonE2E(const std::string& cli_bin, const std::string& daqd_bin) {
  const std::string fixture = MUON_DAQ_FIXTURE_COSMIC;
  CHECK(fs::exists(fixture), "cosmic fixture exists at " + fixture);

  const int port = PickFreeTcpPort();
  CHECK(port > 0, "picked free TCP port");

  const std::string tag = std::to_string(static_cast<long>(::getpid()));
  const fs::path temp_dir = fs::temp_directory_path() / ("muon_daqctl_e2e_" + tag);
  const std::string zmq_path = "/tmp/muon_daqctl_e2e_" + tag + ".ipc";
  std::error_code ec;
  fs::remove_all(temp_dir, ec);
  fs::create_directories(temp_dir, ec);
  fs::remove(zmq_path, ec);

  const std::string endpoint = "http://127.0.0.1:" + std::to_string(port);

  // Spawn muon_daqd --mode=mock.
  const pid_t daemon_pid = ::fork();
  CHECK(daemon_pid >= 0, "fork muon_daqd");
  if (daemon_pid == 0) {
    int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    std::vector<std::string> dargs = {
        "--mode=mock",
        "--mock-file=" + fixture,
        "--http-host=127.0.0.1",
        "--http-port=" + std::to_string(port),
        "--zmq-endpoint=ipc://" + zmq_path,
        "--output-dir=" + temp_dir.string(),
        "--mock-loop",
        "--mock-chunk-interval-ms=5",
    };
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(daqd_bin.c_str()));
    for (auto& a : dargs) {
      argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(daqd_bin.c_str(), argv.data());
    ::_exit(127);
  }

  ScopedChildProcess daemon_guard(daemon_pid);

  auto cleanup_files = [&]() {
    daemon_guard.Stop();
    std::error_code rm_ec;
    fs::remove_all(temp_dir, rm_ec);
    fs::remove(zmq_path, rm_ec);
  };

  // Wait for muon_daqd HTTP listener readiness.
  bool ready = false;
  for (int i = 0; i < 60; ++i) {
    const CmdResult r =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "--timeout-ms", "1000", "status", "--json"});
    if (r.exit_code == 0) {
      ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (!ready) {
    cleanup_files();
    CHECK(false, "muon_daqd did not become ready on " + endpoint);
  }

  // 1. status (human + json).
  {
    const CmdResult r_human = RunSubprocess(cli_bin, {"--endpoint", endpoint, "status"});
    CHECK(r_human.exit_code == 0 && r_human.stdout_str.find("disconnected") != std::string::npos,
          "initial status human output");

    const CmdResult r_json = RunSubprocess(cli_bin, {"--endpoint", endpoint, "status", "--json"});
    CHECK(r_json.exit_code == 0, "initial status --json");
    const auto j = nlohmann::json::parse(r_json.stdout_str);
    CHECK(j.at("state") == "disconnected" && j.at("health") == "ok", "initial state disconnected");
  }

  // 2. 409 Conflict RFC 9457 error handling (start while disconnected).
  {
    const CmdResult r = RunSubprocess(cli_bin, {"--endpoint", endpoint, "start", "--json"});
    CHECK(r.exit_code == 1, "409 Conflict must return exit code 1");
    CHECK(r.stderr_str.find("409") != std::string::npos &&
              r.stderr_str.find("FSM_REJECTED") != std::string::npos,
          "stderr prints RFC 9457 409 + FSM_REJECTED: " + r.stderr_str);
    const auto prob = nlohmann::json::parse(r.stdout_str);
    CHECK(prob.at("status") == 409 && prob.at("error_code") == "FSM_REJECTED",
          "stdout emits RFC 9457 JSON when --json is set");
  }

  // 3. runs current before any run -> 404 RFC 9457 exit code 1.
  {
    const CmdResult r = RunSubprocess(cli_bin, {"--endpoint", endpoint, "runs", "current", "--json"});
    CHECK(r.exit_code == 1, "runs current before run returns exit 1");
    const auto prob = nlohmann::json::parse(r.stdout_str);
    CHECK(prob.at("status") == 404 && prob.at("error_code") == "NO_ACTIVE_RUN",
          "runs current 404 NO_ACTIVE_RUN");
  }

  // 4. connect -> standby.
  {
    const CmdResult r = RunSubprocess(
        cli_bin,
        {"--endpoint",
         endpoint,
         "connect",
         "--command-id",
         "req-cli-connect-1",
         "--actor",
         "operator-test",
         "--reason",
         "e2e-test",
         "--json"});
    CHECK(r.exit_code == 0, "connect exit 0: " + r.stderr_str);
    const auto j = nlohmann::json::parse(r.stdout_str);
    CHECK(j.at("accepted").get<bool>() && j.at("request_id") == "req-cli-connect-1" &&
              j.at("state") == "standby",
          "connect transitions to standby: " + r.stdout_str);
  }

  // 5. Exercise control lease (acquire, 423 Locked rejection without --lease-id,
  //    configure with --lease-id + --fired-strips + --trigger-layers + --campaign-id + --run-type,
  //    start, renew, release).
  std::string cli_lease_id;
  {
    const CmdResult r_st0 =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "lease", "status", "--json"});
    CHECK(r_st0.exit_code == 0, "lease status exit 0: " + r_st0.stderr_str);
    CHECK(!nlohmann::json::parse(r_st0.stdout_str).at("active").get<bool>(),
          "lease initially inactive");

    const CmdResult r_acq = RunSubprocess(
        cli_bin,
        {"--endpoint", endpoint, "lease", "acquire", "--owner", "cli-e2e", "--ttl", "60", "--json"});
    CHECK(r_acq.exit_code == 0, "lease acquire exit 0: " + r_acq.stderr_str);
    const auto aj = nlohmann::json::parse(r_acq.stdout_str);
    CHECK(aj.at("active").get<bool>() && aj.at("owner") == "cli-e2e", "lease acquired");
    cli_lease_id = aj.at("lease_id").get<std::string>();
    CHECK(!cli_lease_id.empty(), "lease_id non-empty");

    // Without --lease-id, configure must be rejected with HTTP 423 CONTROL_LEASE_LOCKED.
    const CmdResult r_locked = RunSubprocess(
        cli_bin, {"--endpoint", endpoint, "configure", "--fired-strips", "2", "--json"});
    CHECK(r_locked.exit_code == 1, "locked configure returns exit 1");
    const auto prob = nlohmann::json::parse(r_locked.stdout_str);
    CHECK(prob.at("status") == 423 && prob.at("error_code") == "CONTROL_LEASE_LOCKED",
          "locked configure emits 423 CONTROL_LEASE_LOCKED: " + r_locked.stdout_str);

    // With --lease-id, configure with --fired-strips, --trigger-layers, --campaign-id, --run-type succeeds.
    const CmdResult r = RunSubprocess(
        cli_bin,
        {"--endpoint",
         endpoint,
         "--lease-id",
         cli_lease_id,
         "configure",
         "--work-mode",
         "cosmic",
         "--fired-strips",
         "2",
         "--trigger-layers",
         "3",
         "--default-threshold",
         "0x4A00",
         "--recording",
         "true",
         "--campaign-id",
         "camp-cli-test",
         "--run-type",
         "cosmic",
         "--params-json",
         R"({"chips_per_adm":6})",
         "--json"});
    CHECK(r.exit_code == 0, "configure exit 0: " + r.stderr_str);
    const auto j = nlohmann::json::parse(r.stdout_str);
    CHECK(j.at("accepted").get<bool>() && j.at("state") == "ready",
          "configure transitions to ready: " + r.stdout_str);
  }

  // 6. start (with --lease-id) -> running, then renew & release lease.
  {
    const CmdResult r = RunSubprocess(
        cli_bin, {"--endpoint", endpoint, "--lease-id", cli_lease_id, "start", "--json"});
    CHECK(r.exit_code == 0, "start exit 0: " + r.stderr_str);
    const auto j = nlohmann::json::parse(r.stdout_str);
    CHECK(j.at("accepted").get<bool>() && j.at("state") == "running",
          "start transitions to running: " + r.stdout_str);

    const CmdResult r_ren = RunSubprocess(
        cli_bin,
        {"--endpoint", endpoint, "--lease-id", cli_lease_id, "lease", "renew", "--ttl", "30",
         "--json"});
    CHECK(r_ren.exit_code == 0 && nlohmann::json::parse(r_ren.stdout_str).at("active").get<bool>(),
          "lease renew exit 0");

    const CmdResult r_rel = RunSubprocess(
        cli_bin, {"--endpoint", endpoint, "--lease-id", cli_lease_id, "lease", "release", "--json"});
    CHECK(r_rel.exit_code == 0 && !nlohmann::json::parse(r_rel.stdout_str).at("active").get<bool>(),
          "lease release exit 0");
  }

  // Allow mock loop to emit a few frames.
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  // 7. runs current (human + json) verifies configured conditions landed in RunManifest.
  {
    const CmdResult r_human =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "runs", "current"});
    CHECK(r_human.exit_code == 0 && r_human.stdout_str.find("Run Manifest") != std::string::npos,
          "runs current human output");

    const CmdResult r_json =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "runs", "current", "--json"});
    CHECK(r_json.exit_code == 0, "runs current --json: " + r_json.stderr_str);
    const auto m = nlohmann::json::parse(r_json.stdout_str);
    CHECK(!m.at("run_id").get<std::string>().empty(), "run_id populated");
    const auto& rc = m.at("provenance").at("resolved_conditions");
    CHECK(rc.at("acquisition_mode") == "cosmic", "resolved acquisition_mode == cosmic");
    CHECK(rc.at("fired_strips") == 2, "resolved fired_strips == 2");
    CHECK(rc.at("threshold_count") == 2, "resolved threshold_count == 2");
    CHECK(rc.at("trigger_layers") == 3, "resolved trigger_layers == 3");
    CHECK(rc.at("campaign_id") == "camp-cli-test", "resolved campaign_id == camp-cli-test");
    CHECK(rc.at("run_type") == "cosmic", "resolved run_type == cosmic");
    CHECK(m.at("provenance").at("campaign_id") == "camp-cli-test",
          "provenance campaign_id == camp-cli-test");
    CHECK(m.at("provenance").at("run_type") == "cosmic", "provenance run_type == cosmic");
    CHECK(rc.at("default_absolute_threshold") == 0x4A00,
          "resolved default_absolute_threshold == 0x4A00");
    CHECK(rc.at("chips_per_adm") == 6, "resolved chips_per_adm == 6");
    CHECK(rc.at("recording_enabled") == true, "resolved recording_enabled == true");
  }

  // 8. metrics (raw OpenMetrics, --summary, --json).
  {
    const CmdResult r_raw = RunSubprocess(cli_bin, {"--endpoint", endpoint, "metrics"});
    CHECK(r_raw.exit_code == 0 && r_raw.stdout_str.find("# EOF") != std::string::npos,
          "raw OpenMetrics output contains # EOF");

    const CmdResult r_sum =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "metrics", "--summary"});
    CHECK(r_sum.exit_code == 0 &&
              r_sum.stdout_str.find("muon_daq_valid_frames_total") != std::string::npos,
          "metrics --summary output");

    const CmdResult r_json = RunSubprocess(cli_bin, {"--endpoint", endpoint, "metrics", "--json"});
    CHECK(r_json.exit_code == 0, "metrics --json exit 0: " + r_json.stderr_str);
    const auto mj = nlohmann::json::parse(r_json.stdout_str);
    CHECK(mj.at("state_info").at("state") == "running", "metrics state_info.state == running");
    CHECK(mj.at("metrics").contains("muon_daq_valid_frames_total"),
          "metrics JSON has muon_daq_valid_frames_total");
    CHECK(mj.contains("valid_frames"), "metrics JSON has valid_frames alias");
  }

  // 9. Live SSE watch --count 2 --timeout-s 5 --json concurrent with `stop`.
  {
    CmdResult watch_res{};
    std::thread watch_thread([&]() {
      watch_res = RunSubprocess(
          cli_bin,
          {"--endpoint", endpoint, "watch", "--count", "2", "--timeout-s", "5", "--json"});
    });

    // Wait briefly so watch receives initial CloudEvent (#1), then issue stop (#2).
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const CmdResult stop_res = RunSubprocess(cli_bin, {"--endpoint", endpoint, "stop", "--json"});
    CHECK(stop_res.exit_code == 0, "stop exit 0: " + stop_res.stderr_str);
    CHECK(nlohmann::json::parse(stop_res.stdout_str).at("state") == "ready",
          "stop transitions to ready");

    watch_thread.join();
    CHECK(watch_res.exit_code == 0, "watch --count 2 exit 0: " + watch_res.stderr_str);

    std::vector<nlohmann::json> lines;
    std::istringstream iss(watch_res.stdout_str);
    std::string line;
    while (std::getline(iss, line)) {
      if (!line.empty()) {
        lines.push_back(nlohmann::json::parse(line));
      }
    }
    CHECK(lines.size() == 2U, "watch emitted exactly 2 JSONL CloudEvents");
    CHECK(lines[0].at("specversion") == "1.0" &&
              lines[0].at("type") == "org.muon.daq.status.v1",
          "CloudEvent #1 schema");
    CHECK(lines[1].at("specversion") == "1.0" &&
              lines[1].at("type") == "org.muon.daq.status.v1",
          "CloudEvent #2 schema");
  }

  // 10. reset -> standby, disconnect -> disconnected.
  {
    const CmdResult r_reset = RunSubprocess(cli_bin, {"--endpoint", endpoint, "reset", "--json"});
    CHECK(r_reset.exit_code == 0 && nlohmann::json::parse(r_reset.stdout_str).at("state") == "standby",
          "reset transitions to standby");

    const CmdResult r_disc =
        RunSubprocess(cli_bin, {"--endpoint", endpoint, "disconnect", "--json"});
    CHECK(r_disc.exit_code == 0 &&
              nlohmann::json::parse(r_disc.stdout_str).at("state") == "disconnected",
          "disconnect transitions to disconnected");
  }

  cleanup_files();
  return true;
}

}  // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  const std::string cli_bin = MUON_DAQCTL_BIN;
  if (::access(cli_bin.c_str(), X_OK) != 0) {
    std::cerr << "FAIL: muon_daqctl binary not executable at " << cli_bin << "\n";
    return EXIT_FAILURE;
  }

  if (!TestEndpointParsing()) {
    return EXIT_FAILURE;
  }
  if (!TestHttpClientUnit(cli_bin)) {
    return EXIT_FAILURE;
  }

  const std::string daqd_bin = ResolveDaemonBinary();
  if (!daqd_bin.empty()) {
    std::cout << "Running live E2E test against muon_daqd: " << daqd_bin << std::endl;
    if (!TestLiveDaemonE2E(cli_bin, daqd_bin)) {
      return EXIT_FAILURE;
    }
    std::cout << "daqctl_cli_test ok (unit + live muon_daqd E2E)" << std::endl;
  } else {
    std::cout << "daqctl_cli_test ok (unit + embedded mock server; set MUON_DAQD_BIN for live E2E)"
              << std::endl;
  }

  return EXIT_SUCCESS;
}
