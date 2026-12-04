#include "muon/daq/service/control_server.hh"

#include <atomic>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <hv/EventLoop.h>
#include <hv/HttpResponseWriter.h>
#include <hv/HttpServer.h>
#include <hv/WebSocketServer.h>

namespace muon::daq {

namespace {

using Json = hv::Json;

constexpr const char* kMediaJson = "application/json";
constexpr const char* kMediaProblemJson = "application/problem+json";
constexpr const char* kMediaOpenMetrics =
    "application/openmetrics-text; version=1.0.0; charset=utf-8";

const char* HealthToString(Health h) noexcept {
  switch (h) {
    case Health::kOk:
      return "ok";
    case Health::kDegraded:
      return "degraded";
    case Health::kFault:
      return "fault";
  }
  return "fault";
}

const char* LinkStateToString(LinkState s) noexcept {
  switch (s) {
    case LinkState::kOffline:
      return "offline";
    case LinkState::kProbing:
      return "probing";
    case LinkState::kOnline:
      return "online";
    case LinkState::kDegraded:
      return "degraded";
    case LinkState::kLost:
      return "lost";
  }
  return "offline";
}

const char* StorageStateToString(StorageState s) noexcept {
  switch (s) {
    case StorageState::kDisabled:
      return "disabled";
    case StorageState::kReady:
      return "ready";
    case StorageState::kRecording:
      return "recording";
    case StorageState::kLowWatermark:
      return "low_watermark";
    case StorageState::kFull:
      return "full";
  }
  return "disabled";
}

const char* ContinuityStateToString(ContinuityState s) noexcept {
  switch (s) {
    case ContinuityState::kClean:
      return "clean";
    case ContinuityState::kGapsDetected:
      return "gaps_detected";
  }
  return "clean";
}

std::string CurrentUtcIso8601() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utc_tm{};
  ::gmtime_r(&tt, &utc_tm);
  std::ostringstream oss;
  oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

std::uint64_t NowUtcNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::uint64_t NowMonoNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

int SetJsonResponse(HttpResponse* resp,
                    int status_code,
                    const char* media_type,
                    const Json& body) {
  // Mandatory Stage-2 libhv guardrail: ALWAYS use SetHeader("Content-Type", ...)
  // (never SetContentType(const char*), which outputs "<unknown>" for RFC 9457 & OpenMetrics).
  resp->SetHeader("Content-Type", media_type);
  resp->SetBody(body.dump());
  return status_code;
}

int SetProblemResponse(HttpResponse* resp,
                       int status_code,
                       const std::string& type_uri,
                       const std::string& title,
                       const std::string& detail,
                       const std::string& instance,
                       const std::string& error_code,
                       const std::string& request_id = "") {
  Json problem = {
      {"type", type_uri},
      {"title", title},
      {"status", status_code},
      {"detail", detail},
      {"instance", instance},
      {"error_code", error_code},
  };
  if (!request_id.empty()) {
    problem["request_id"] = request_id;
  }
  return SetJsonResponse(resp, status_code, kMediaProblemJson, problem);
}

Json BuildDaqStatusJson(const ControlServerConfig& cfg,
                        const DeviceStateMachine& fsm,
                        const ControlMetricsSnapshot& metrics) {
  const auto& st = fsm.snapshot();
  return Json{
      {"service",
       {
           {"domain", "daq"},
           {"instance_id", cfg.instance_id},
           {"target_id", cfg.target_id},
           {"core_git_sha", cfg.core_git_sha},
           {"contract_version", 2},
       }},
      {"observed_at",
       {
           {"utc_ns", NowUtcNs()},
           {"mono_ns", NowMonoNs()},
           {"boot_id", "local-boot"},
           {"uncertainty_ns", 1000000},
           {"sync_state", "unsynced"},
       }},
      {"state", std::string(DeviceStateMachine::ToString(st.lifecycle))},
      {"fault_substate", std::string(DeviceStateMachine::ToString(st.fault_substate))},
      {"rearm_volatile_only", st.rearm_volatile_only},
      {"health", HealthToString(st.CompositeHealth())},
      {"link_state", LinkStateToString(st.link_state)},
      {"storage_state", StorageStateToString(st.storage_state)},
      {"continuity",
       {
           {"state", ContinuityStateToString(st.continuity.state)},
           {"valid_frames", metrics.valid_frames},
           {"dropped_frames", metrics.dropped_frames},
           {"crc_errors", metrics.crc_errors},
           {"validated_live_time_ns", st.continuity.validated_live_time_ns},
       }},
      {"consumer_degraded", st.degraded},
      {"alarms", Json::array()},
  };
}

Json WrapCloudEvent(std::uint64_t seq,
                    const std::string& source,
                    const std::string& event_type,
                    Json data) {
  return Json{
      {"specversion", "1.0"},
      {"id", "daq-evt-" + std::to_string(seq)},
      {"source", source},
      {"type", event_type},
      {"time", CurrentUtcIso8601()},
      {"datacontenttype", "application/json"},
      {"muonseqno", seq},
      {"data", std::move(data)},
  };
}

}  // namespace

struct LibhvControlServer::Impl {
  ControlServerConfig cfg;
  DeviceStateMachine& fsm;
  CommandCallback command_hook;

  mutable std::mutex state_mu;
  ControlMetricsSnapshot metrics{};

  // Leaf lock for active/latest RunManifest JSON (kept separate from state_mu so
  // command hooks and pipeline threads can update it without deadlock).
  mutable std::mutex manifest_mu;
  std::string current_run_manifest_json{};

  std::mutex watch_mu;
  std::unordered_set<WebSocketChannelPtr> ws_status_clients;
  std::unordered_set<WebSocketChannelPtr> ws_metrics_clients;
  std::unordered_set<HttpResponseWriterPtr> sse_status_clients;
  std::atomic<std::uint64_t> event_seq{0};

  hv::HttpService router;
  hv::WebSocketService ws_service;
  hv::WebSocketServer server;
  bool running{false};

  Impl(ControlServerConfig c, DeviceStateMachine& f, CommandCallback hook)
      : cfg(std::move(c)), fsm(f), command_hook(std::move(hook)) {}

  Json SnapshotStatusJson() {
    std::lock_guard<std::mutex> lk(state_mu);
    return BuildDaqStatusJson(cfg, fsm, metrics);
  }

  Json SnapshotMetricsJson() {
    std::lock_guard<std::mutex> lk(state_mu);
    return Json{
        {"valid_frames", metrics.valid_frames},
        {"dropped_frames", metrics.dropped_frames},
        {"crc_errors", metrics.crc_errors},
        {"bytes_recorded", metrics.bytes_recorded},
        {"slab_active_slots", metrics.slab_active_slots},
        {"tap_published_chunks", metrics.tap_published_chunks},
        {"tap_dropped_chunks", metrics.tap_dropped_chunks},
    };
  }

  std::string BuildOpenMetricsText() {
    std::lock_guard<std::mutex> lk(state_mu);
    const auto& st = fsm.snapshot();
    std::ostringstream oss;
    oss << "# TYPE muon_daq_state_info info\n"
        << "# HELP muon_daq_state_info Current board-independent DAQ FSM state.\n"
        << "muon_daq_state_info{instance=\"" << cfg.instance_id << "\",state=\""
        << DeviceStateMachine::ToString(st.lifecycle) << "\",health=\""
        << HealthToString(st.CompositeHealth()) << "\"} 1\n"
        << "# TYPE muon_daq_valid_frames counter\n"
        << "muon_daq_valid_frames_total " << metrics.valid_frames << "\n"
        << "# TYPE muon_daq_dropped_frames counter\n"
        << "muon_daq_dropped_frames_total " << metrics.dropped_frames << "\n"
        << "# TYPE muon_daq_crc_errors counter\n"
        << "muon_daq_crc_errors_total " << metrics.crc_errors << "\n"
        << "# TYPE muon_daq_slab_active_slots gauge\n"
        << "muon_daq_slab_active_slots " << metrics.slab_active_slots << "\n"
        << "# TYPE muon_daq_tap_published_chunks counter\n"
        << "muon_daq_tap_published_chunks_total " << metrics.tap_published_chunks << "\n"
        << "# EOF\n";
    return oss.str();
  }

  static void PostToLoop(hio_t* io, std::function<void()> fn) {
    if (io == nullptr) {
      return;
    }
    hloop_t* loop = hevent_loop(io);
    if (loop == nullptr) {
      return;
    }
    auto* heap_fn = new std::function<void()>(std::move(fn));
    hevent_t ev{};
    ev.cb = [](hevent_t* e) {
      auto* f = static_cast<std::function<void()>*>(e->userdata);
      if (f != nullptr) {
        (*f)();
        delete f;
      }
    };
    ev.userdata = heap_fn;
    hloop_post_event(loop, &ev);
  }

  void BroadcastStatus() {
    const std::uint64_t seq = ++event_seq;
    const std::string payload = WrapCloudEvent(
        seq, "/muon/daq/" + cfg.instance_id, "org.muon.daq.status.v1", SnapshotStatusJson())
                                    .dump();

    std::vector<WebSocketChannelPtr> ws_copy;
    std::vector<HttpResponseWriterPtr> sse_copy;
    {
      std::lock_guard<std::mutex> lk(watch_mu);
      ws_copy.assign(ws_status_clients.begin(), ws_status_clients.end());
      sse_copy.assign(sse_status_clients.begin(), sse_status_clients.end());
    }

    // Mandatory Stage-2 libhv guardrail: marshal cross-thread writes onto each socket's owner loop.
    for (const auto& ch : ws_copy) {
      if (ch && ch->isConnected()) {
        PostToLoop(ch->io(), [ch, payload]() {
          if (ch->isConnected()) {
            ch->send(payload);
          }
        });
      }
    }
    for (const auto& writer : sse_copy) {
      if (writer && writer->isConnected()) {
        PostToLoop(writer->io(), [writer, payload]() {
          if (writer->isConnected()) {
            writer->SSEvent(payload, "status");
          }
        });
      }
    }
  }

  int HandleCommandEndpoint(HttpRequest* req,
                            HttpResponse* resp,
                            Event cmd_event,
                            const char* endpoint_path) {
    std::string request_id = "req-auto";
    std::string parameters_json;
    if (!req->body.empty()) {
      try {
        const auto body_json = Json::parse(req->body);
        if (!body_json.is_object()) {
          return SetProblemResponse(resp,
                                    400,
                                    "https://muon.local/problems/bad-request",
                                    "Invalid command payload",
                                    "Command body must be a JSON object.",
                                    endpoint_path,
                                    "BAD_REQUEST");
        }
        request_id = body_json.value("request_id", std::string("req-auto"));
        if (body_json.contains("parameters")) {
          if (!body_json["parameters"].is_object()) {
            return SetProblemResponse(resp,
                                      400,
                                      "https://muon.local/problems/bad-request",
                                      "Invalid command parameters",
                                      "Field 'parameters' must be a JSON object.",
                                      endpoint_path,
                                      "INVALID_PARAMETERS",
                                      request_id);
          }
          parameters_json = body_json["parameters"].dump();
        }
      } catch (const std::exception& e) {
        return SetProblemResponse(resp,
                                  400,
                                  "https://muon.local/problems/bad-request",
                                  "Malformed JSON",
                                  e.what(),
                                  endpoint_path,
                                  "MALFORMED_JSON");
      }
    }

    CommandHookResult hook_res{};
    Health health_after{Health::kOk};
    {
      std::lock_guard<std::mutex> lk(state_mu);
      if (command_hook) {
        hook_res = command_hook(cmd_event, request_id, parameters_json);
      } else {
        hook_res.transition = fsm.Handle(cmd_event);
      }
      health_after = fsm.snapshot().CompositeHealth();
    }

    if (hook_res.invalid_parameters) {
      return SetProblemResponse(resp,
                                400,
                                "https://muon.local/problems/bad-request",
                                "Invalid command parameters",
                                hook_res.error_detail.empty()
                                    ? "One or more command parameters failed validation."
                                    : hook_res.error_detail,
                                endpoint_path,
                                hook_res.error_code.empty() ? "INVALID_PARAMETERS"
                                                            : hook_res.error_code,
                                request_id);
    }

    const TransitionResult& res = hook_res.transition;
    if (!res.accepted) {
      return SetProblemResponse(resp,
                                409,
                                "https://muon.local/problems/invalid-state-transition",
                                "Command rejected in current state",
                                res.action_summary.empty()
                                    ? "Command not permitted in current DAQ state."
                                    : res.action_summary,
                                endpoint_path,
                                "FSM_REJECTED",
                                request_id);
    }

    BroadcastStatus();

    const Json reply = {
        {"request_id", request_id},
        {"accepted", true},
        {"previous_state", std::string(DeviceStateMachine::ToString(res.previous))},
        {"state", std::string(DeviceStateMachine::ToString(res.next))},
        {"health", HealthToString(health_after)},
        {"action_summary", res.action_summary},
    };
    return SetJsonResponse(resp, 200, kMediaJson, reply);
  }
};

LibhvControlServer::LibhvControlServer(ControlServerConfig config,
                                       DeviceStateMachine& fsm,
                                       CommandCallback command_hook)
    : config_(config),
      impl_(std::make_unique<Impl>(std::move(config), fsm, std::move(command_hook))) {
  auto* self = impl_.get();

  // Control command endpoints (1-to-1 with core/contracts/science/api/openapi.yaml).
  self->router.POST("/api/v1/daq/commands/connect",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kConnectRequested, "/api/v1/daq/commands/connect");
                    });
  self->router.POST("/api/v1/daq/commands/disconnect",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(req,
                                                         resp,
                                                         Event::kDisconnectRequested,
                                                         "/api/v1/daq/commands/disconnect");
                    });
  self->router.POST("/api/v1/daq/commands/configure",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kConfigRequested, "/api/v1/daq/commands/configure");
                    });
  self->router.POST("/api/v1/daq/commands/start",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kStartRequested, "/api/v1/daq/commands/start");
                    });
  self->router.POST("/api/v1/daq/commands/stop",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kStopRequested, "/api/v1/daq/commands/stop");
                    });
  self->router.POST("/api/v1/daq/commands/abort",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kAbortRequested, "/api/v1/daq/commands/abort");
                    });
  self->router.POST("/api/v1/daq/commands/reset",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandleCommandEndpoint(
                          req, resp, Event::kResetRequested, "/api/v1/daq/commands/reset");
                    });

  // Query & observability endpoints.
  self->router.GET("/api/v1/daq/status",
                   [self](HttpRequest*, HttpResponse* resp) {
                     return SetJsonResponse(resp, 200, kMediaJson, self->SnapshotStatusJson());
                   });
  self->router.GET("/api/v1/daq/metrics",
                   [self](HttpRequest*, HttpResponse* resp) {
                     return SetJsonResponse(resp, 200, kMediaJson, self->SnapshotMetricsJson());
                   });
  self->router.GET("/api/v1/daq/runs/current",
                   [self](HttpRequest*, HttpResponse* resp) {
                     std::string manifest_json;
                     {
                       std::lock_guard<std::mutex> lk(self->manifest_mu);
                       manifest_json = self->current_run_manifest_json;
                     }
                     if (manifest_json.empty()) {
                       return SetProblemResponse(resp,
                                                 404,
                                                 "https://muon.local/problems/not-found",
                                                 "No active run",
                                                 "No run manifest is currently active.",
                                                 "/api/v1/daq/runs/current",
                                                 "NO_ACTIVE_RUN");
                     }
                     resp->SetHeader("Content-Type", kMediaJson);
                     resp->SetBody(manifest_json);
                     return 200;
                   });
  self->router.GET("/metrics", [self](HttpRequest*, HttpResponse* resp) {
    resp->SetHeader("Content-Type", kMediaOpenMetrics);
    resp->SetBody(self->BuildOpenMetricsText());
    return 200;
  });

  // SSE stream (/api/v1/daq/events/status) emitting CNCF CloudEvents 1.0 envelopes.
  self->router.GET("/api/v1/daq/events/status",
                   [self](const HttpRequestPtr&, const HttpResponseWriterPtr& writer) {
                     writer->Begin();
                     writer->WriteStatus(HTTP_STATUS_OK);
                     writer->WriteHeader("Content-Type", "text/event-stream");
                     writer->WriteHeader("Cache-Control", "no-cache");
                     writer->WriteHeader("Connection", "keep-alive");
                     writer->EndHeaders();

                     const std::uint64_t seq = ++self->event_seq;
                     const std::string initial = WrapCloudEvent(
                         seq,
                         "/muon/daq/" + self->cfg.instance_id,
                         "org.muon.daq.status.v1",
                         self->SnapshotStatusJson())
                                                     .dump();
                     writer->SSEvent(initial, "status");

                     {
                       std::lock_guard<std::mutex> lk(self->watch_mu);
                       self->sse_status_clients.insert(writer);
                     }
                     writer->onclose = [self, weak_writer = std::weak_ptr<hv::HttpResponseWriter>(
                                                  writer)]() {
                       if (auto locked = weak_writer.lock()) {
                         std::lock_guard<std::mutex> lk(self->watch_mu);
                         self->sse_status_clients.erase(locked);
                       }
                     };
                   });

  // WebSocket service with mandatory Stage-2 guardrail: validate req->Path() in onopen!
  self->ws_service.onopen = [self](const WebSocketChannelPtr& channel, const HttpRequestPtr& req) {
    const std::string path = req ? req->Path() : std::string();
    if (path == "/ws/v1/daq/status") {
      {
        std::lock_guard<std::mutex> lk(self->watch_mu);
        self->ws_status_clients.insert(channel);
      }
      const std::uint64_t seq = ++self->event_seq;
      const std::string initial = WrapCloudEvent(seq,
                                                 "/muon/daq/" + self->cfg.instance_id,
                                                 "org.muon.daq.status.v1",
                                                 self->SnapshotStatusJson())
                                      .dump();
      channel->send(initial);
    } else if (path == "/ws/v1/daq/metrics") {
      {
        std::lock_guard<std::mutex> lk(self->watch_mu);
        self->ws_metrics_clients.insert(channel);
      }
      const std::uint64_t seq = ++self->event_seq;
      const std::string initial = WrapCloudEvent(seq,
                                                 "/muon/daq/" + self->cfg.instance_id,
                                                 "org.muon.daq.metrics.v1",
                                                 self->SnapshotMetricsJson())
                                      .dump();
      channel->send(initial);
    } else {
      channel->close();
    }
  };

  self->ws_service.onmessage = [](const WebSocketChannelPtr&, const std::string&) {};

  self->ws_service.onclose = [self](const WebSocketChannelPtr& channel) {
    std::lock_guard<std::mutex> lk(self->watch_mu);
    self->ws_status_clients.erase(channel);
    self->ws_metrics_clients.erase(channel);
  };

  self->server.registerHttpService(&self->router);
  self->server.registerWebSocketService(&self->ws_service);
}

LibhvControlServer::~LibhvControlServer() { Stop(); }

bool LibhvControlServer::Start() {
  if (impl_->running) {
    return true;
  }
  impl_->server.setHost(config_.bind_host.c_str());
  impl_->server.setPort(config_.port);
  impl_->server.setThreadNum(config_.worker_threads);
  const int rc = impl_->server.start();
  if (rc != 0) {
    return false;
  }
  impl_->running = true;
  return true;
}

void LibhvControlServer::Stop() noexcept {
  if (!impl_->running) {
    return;
  }
  {
    std::lock_guard<std::mutex> lk(impl_->watch_mu);
    impl_->ws_status_clients.clear();
    impl_->ws_metrics_clients.clear();
    impl_->sse_status_clients.clear();
  }
  impl_->server.stop();
  impl_->running = false;
}

void LibhvControlServer::PublishStatusUpdate() {
  if (impl_->running) {
    impl_->BroadcastStatus();
  }
}

void LibhvControlServer::UpdateMetrics(const ControlMetricsSnapshot& metrics) {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  impl_->metrics = metrics;
}

void LibhvControlServer::SetCurrentRunManifest(std::string manifest_json) {
  std::lock_guard<std::mutex> lk(impl_->manifest_mu);
  impl_->current_run_manifest_json = std::move(manifest_json);
}

int LibhvControlServer::bound_port() const noexcept { return config_.port; }

}  // namespace muon::daq
