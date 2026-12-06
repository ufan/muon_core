#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "muon/daq/core/device_state_machine.hh"
#include "muon/daq/service/control_server.hh"

namespace {

using muon::daq::ControlMetricsSnapshot;
using muon::daq::ControlServerConfig;
using muon::daq::DeviceStateMachine;
using muon::daq::LibhvControlServer;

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

int ConnectLoopback(int port) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval tv{2, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<std::uint16_t>(port));
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

std::string HttpExchange(int port, const std::string& raw_req) {
  int fd = ConnectLoopback(port);
  if (fd < 0) {
    return {};
  }
  if (::send(fd, raw_req.data(), raw_req.size(), 0) < 0) {
    ::close(fd);
    return {};
  }
  std::string out;
  char buf[4096];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      break;
    }
    out.append(buf, static_cast<std::size_t>(n));
  }
  ::close(fd);
  return out;
}

std::string HttpBody(const std::string& raw_resp) {
  const auto pos = raw_resp.find("\r\n\r\n");
  if (pos == std::string::npos) {
    return {};
  }
  return raw_resp.substr(pos + 4);
}

}  // namespace

int main() {
  const int port = PickFreeTcpPort();
  if (port <= 0) {
    std::cerr << "failed to pick free TCP port\n";
    return EXIT_FAILURE;
  }

  DeviceStateMachine fsm;
  ControlServerConfig cfg{};
  cfg.bind_host = "127.0.0.1";
  cfg.port = port;
  cfg.worker_threads = 2;
  cfg.instance_id = "daq-smoke-0";

  LibhvControlServer server(cfg, fsm);
  ControlMetricsSnapshot m{};
  m.valid_frames = 148234;
  m.slab_active_slots = 4;
  m.tap_published_chunks = 99;
  server.UpdateMetrics(m);

  if (!server.Start()) {
    std::cerr << "LibhvControlServer::Start failed on port " << port << "\n";
    return EXIT_FAILURE;
  }

  // Wait briefly for listener socket readiness.
  bool ready = false;
  for (int i = 0; i < 40; ++i) {
    int fd = ConnectLoopback(port);
    if (fd >= 0) {
      ::close(fd);
      ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  if (!ready) {
    std::cerr << "server did not accept TCP connections in time\n";
    return EXIT_FAILURE;
  }

  // 1. GET /api/v1/daq/status -> 200 OK + application/json + state == "disconnected".
  const std::string status_resp = HttpExchange(
      port, "GET /api/v1/daq/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  if (status_resp.find("200 OK") == std::string::npos ||
      status_resp.find("application/json") == std::string::npos) {
    std::cerr << "GET /api/v1/daq/status failed:\n" << status_resp << "\n";
    return EXIT_FAILURE;
  }
  const auto status_json = nlohmann::json::parse(HttpBody(status_resp));
  if (status_json.at("state") != "disconnected" || status_json.at("health") != "ok") {
    std::cerr << "unexpected initial DaqStatus JSON: " << status_json.dump() << "\n";
    return EXIT_FAILURE;
  }

  // 2. POST /api/v1/daq/commands/start in disconnected -> 409 Conflict + RFC 9457 application/problem+json!
  const std::string bad_cmd_body = R"({"request_id":"req-1","command":"start_req"})";
  const std::string conflict_resp = HttpExchange(
      port,
      "POST /api/v1/daq/commands/start HTTP/1.1\r\nHost: localhost\r\nContent-Type: "
      "application/json\r\nContent-Length: " +
          std::to_string(bad_cmd_body.size()) + "\r\nConnection: close\r\n\r\n" + bad_cmd_body);
  if (conflict_resp.find("409 Conflict") == std::string::npos ||
      conflict_resp.find("application/problem+json") == std::string::npos ||
      conflict_resp.find("<unknown>") != std::string::npos) {
    std::cerr << "RFC 9457 409 response check failed:\n" << conflict_resp << "\n";
    return EXIT_FAILURE;
  }
  const auto prob_json = nlohmann::json::parse(HttpBody(conflict_resp));
  if (prob_json.at("status") != 409 || prob_json.at("error_code") != "FSM_REJECTED" ||
      prob_json.at("request_id") != "req-1") {
    std::cerr << "RFC 9457 ProblemDetails payload invalid: " << prob_json.dump() << "\n";
    return EXIT_FAILURE;
  }

  // 3. POST /api/v1/daq/commands/connect -> 200 OK, disconnected -> initializing.
  const std::string conn_body = R"({"request_id":"req-2","command":"connect_req"})";
  const std::string conn_resp = HttpExchange(
      port,
      "POST /api/v1/daq/commands/connect HTTP/1.1\r\nHost: localhost\r\nContent-Type: "
      "application/json\r\nContent-Length: " +
          std::to_string(conn_body.size()) + "\r\nConnection: close\r\n\r\n" + conn_body);
  if (conn_resp.find("200 OK") == std::string::npos) {
    std::cerr << "POST connect failed:\n" << conn_resp << "\n";
    return EXIT_FAILURE;
  }
  const auto conn_json = nlohmann::json::parse(HttpBody(conn_resp));
  if (!conn_json.at("accepted").get<bool>() || conn_json.at("previous_state") != "disconnected" ||
      conn_json.at("state") != "initializing") {
    std::cerr << "connect CommandResponse invalid: " << conn_json.dump() << "\n";
    return EXIT_FAILURE;
  }

  // 4. GET /metrics -> OpenMetrics 1.0 media type + # EOF terminator.
  const std::string metrics_resp = HttpExchange(
      port, "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  if (metrics_resp.find("200 OK") == std::string::npos ||
      metrics_resp.find("application/openmetrics-text; version=1.0.0; charset=utf-8") ==
          std::string::npos ||
      metrics_resp.find("muon_daq_valid_frames_total 148234") == std::string::npos ||
      metrics_resp.find("# EOF\n") == std::string::npos) {
    std::cerr << "OpenMetrics /metrics check failed:\n" << metrics_resp << "\n";
    return EXIT_FAILURE;
  }

  // 5. SSE /api/v1/daq/events/status -> text/event-stream + initial + cross-thread pushed CloudEvent 1.0!
  {
    int sse_fd = ConnectLoopback(port);
    if (sse_fd < 0) {
      std::cerr << "SSE connect failed\n";
      return EXIT_FAILURE;
    }
    const std::string sse_req =
        "GET /api/v1/daq/events/status HTTP/1.1\r\nHost: localhost\r\nAccept: "
        "text/event-stream\r\n\r\n";
    (void)::send(sse_fd, sse_req.data(), sse_req.size(), 0);

    std::string sse_buf;
    char tmp[2048];
    // Read initial event.
    for (int i = 0; i < 20 && sse_buf.find("org.muon.daq.status.v1") == std::string::npos; ++i) {
      const ssize_t n = ::recv(sse_fd, tmp, sizeof(tmp), 0);
      if (n > 0) {
        sse_buf.append(tmp, static_cast<std::size_t>(n));
      }
    }
    // Trigger a cross-thread PublishStatusUpdate() via queueInLoop and verify second event arrives!
    server.PublishStatusUpdate();
    const std::size_t first_pos = sse_buf.find("org.muon.daq.status.v1");
    for (int i = 0; i < 20 && (first_pos == std::string::npos ||
                               sse_buf.find("org.muon.daq.status.v1", first_pos + 1) ==
                                   std::string::npos);
         ++i) {
      const ssize_t n = ::recv(sse_fd, tmp, sizeof(tmp), 0);
      if (n > 0) {
        sse_buf.append(tmp, static_cast<std::size_t>(n));
      }
    }
    ::close(sse_fd);

    if (sse_buf.find("text/event-stream") == std::string::npos ||
        sse_buf.find("\"specversion\":\"1.0\"") == std::string::npos ||
        first_pos == std::string::npos ||
        sse_buf.find("org.muon.daq.status.v1", first_pos + 1) == std::string::npos) {
      std::cerr << "SSE CloudEvents 1.0 stream check failed:\n" << sse_buf << "\n";
      return EXIT_FAILURE;
    }
  }

  // 6. WebSocket /ws/v1/daq/status upgrade + live CloudEvent text frame, and bogus WS path rejection!
  {
    int ws_fd = ConnectLoopback(port);
    const std::string ws_req =
        "GET /ws/v1/daq/status HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    (void)::send(ws_fd, ws_req.data(), ws_req.size(), 0);
    std::string ws_buf;
    char tmp[4096];
    for (int i = 0; i < 10 && ws_buf.find("org.muon.daq.status.v1") == std::string::npos; ++i) {
      const ssize_t n = ::recv(ws_fd, tmp, sizeof(tmp), 0);
      if (n > 0) {
        ws_buf.append(tmp, static_cast<std::size_t>(n));
      }
    }
    ::close(ws_fd);
    if (ws_buf.find("101 Switching Protocols") == std::string::npos ||
        ws_buf.find("org.muon.daq.status.v1") == std::string::npos) {
      std::cerr << "WebSocket /ws/v1/daq/status check failed:\n" << ws_buf << "\n";
      return EXIT_FAILURE;
    }

    // Verify invalid WS path is closed cleanly without pushing status payload.
    int bad_ws_fd = ConnectLoopback(port);
    const std::string bad_ws_req =
        "GET /ws/v1/daq/bogus HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    (void)::send(bad_ws_fd, bad_ws_req.data(), bad_ws_req.size(), 0);
    std::string bad_ws_buf;
    for (;;) {
      const ssize_t n = ::recv(bad_ws_fd, tmp, sizeof(tmp), 0);
      if (n <= 0) {
        break;
      }
      bad_ws_buf.append(tmp, static_cast<std::size_t>(n));
    }
    ::close(bad_ws_fd);
    if (bad_ws_buf.find("org.muon.daq.status.v1") != std::string::npos) {
      std::cerr << "invalid WebSocket path leaked status event!\n";
      return EXIT_FAILURE;
    }
  }

  server.Stop();

  // 7. P1-8 auth guard: non-loopback bind without auth_token is rejected; mutating POSTs require
  //    Bearer token when auth_token is configured.
  {
    DeviceStateMachine auth_fsm;
    ControlServerConfig bad_cfg{};
    bad_cfg.bind_host = "0.0.0.0";
    bad_cfg.port = PickFreeTcpPort();
    LibhvControlServer bad_srv(bad_cfg, auth_fsm);
    if (bad_srv.Start()) {
      std::cerr << "non-loopback bind without auth_token should have failed\n";
      bad_srv.Stop();
      return EXIT_FAILURE;
    }

    // Empty bind_host maps to INADDR_ANY in libhv and must also be refused without auth_token.
    ControlServerConfig empty_host_cfg{};
    empty_host_cfg.bind_host = "";
    empty_host_cfg.port = PickFreeTcpPort();
    LibhvControlServer empty_host_srv(empty_host_cfg, auth_fsm);
    if (empty_host_srv.Start()) {
      std::cerr << "empty bind_host without auth_token should have failed\n";
      empty_host_srv.Stop();
      return EXIT_FAILURE;
    }

    ControlServerConfig auth_cfg{};
    auth_cfg.bind_host = "127.0.0.1";
    auth_cfg.port = PickFreeTcpPort();
    auth_cfg.worker_threads = 1;
    auth_cfg.auth_token = "daq-secret-token";
    LibhvControlServer auth_srv(auth_cfg, auth_fsm);
    if (!auth_srv.Start()) {
      std::cerr << "auth LibhvControlServer failed to start\n";
      return EXIT_FAILURE;
    }
    const int aport = auth_cfg.port;
    const std::string st_r = HttpExchange(
        aport, "GET /api/v1/daq/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    if (st_r.find("200 OK") == std::string::npos) {
      std::cerr << "GET /status failed under auth_token:\n" << st_r << "\n";
      auth_srv.Stop();
      return EXIT_FAILURE;
    }
    // Non-UTF-8 bytes in X-Muon-Caller-Id must not crash the audit logger / event loop.
    const std::string bad_utf8_r = HttpExchange(
        aport,
        std::string("POST /api/v1/daq/commands/connect HTTP/1.1\r\nHost: localhost\r\n"
                    "X-Muon-Caller-Id: bad-\xFF\xFE-caller\r\nContent-Type: "
                    "application/json\r\nContent-Length: ") +
            std::to_string(conn_body.size()) + "\r\nConnection: close\r\n\r\n" + conn_body);
    if (bad_utf8_r.find("401 Unauthorized") == std::string::npos) {
      std::cerr << "expected 401 with invalid UTF-8 caller header:\n" << bad_utf8_r << "\n";
      auth_srv.Stop();
      return EXIT_FAILURE;
    }
    const std::string unauth_r = HttpExchange(
        aport,
        "POST /api/v1/daq/commands/connect HTTP/1.1\r\nHost: localhost\r\nContent-Type: "
        "application/json\r\nContent-Length: " +
            std::to_string(conn_body.size()) + "\r\nConnection: close\r\n\r\n" + conn_body);
    if (unauth_r.find("401 Unauthorized") == std::string::npos) {
      std::cerr << "expected 401 without Bearer token:\n" << unauth_r << "\n";
      auth_srv.Stop();
      return EXIT_FAILURE;
    }
    const std::string ok_r = HttpExchange(
        aport,
        "POST /api/v1/daq/commands/connect HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer "
        "daq-secret-token\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(conn_body.size()) + "\r\nConnection: close\r\n\r\n" + conn_body);
    if (ok_r.find("200 OK") == std::string::npos) {
      std::cerr << "expected 200 with valid Bearer token:\n" << ok_r << "\n";
      auth_srv.Stop();
      return EXIT_FAILURE;
    }
    auth_srv.Stop();
  }

  std::cout << "control_server_smoke ok (port=" << port << ")\n";
  return EXIT_SUCCESS;
}
