#include "muon/monitoring/dqm_server.hh"

#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include <hv/EventLoop.h>
#include <hv/HttpResponseWriter.h>
#include <hv/HttpServer.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "muon/monitoring/metrics_registry.hh"

namespace muon::monitoring {

namespace {

using Json = hv::Json;

constexpr const char* kMediaJson = "application/json";
constexpr const char* kMediaProblemJson = "application/problem+json";
constexpr const char* kMediaOpenMetrics = muon::mon::MetricsRegistry::kOpenMetricsContentType;

std::string CurrentUtcIso8601() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utc_tm{};
  ::gmtime_r(&tt, &utc_tm);
  std::ostringstream oss;
  oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
  return oss.str();
}

std::int64_t NowUtcNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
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
                       const std::string& error_code) {
  const Json problem = {
      {"type", type_uri},
      {"title", title},
      {"status", status_code},
      {"detail", detail},
      {"instance", instance},
      {"error_code", error_code},
  };
  return SetJsonResponse(resp, status_code, kMediaProblemJson, problem);
}

Json StatusToJson(const DqmServerConfig& cfg, const DqmStatusSnapshot& st) {
  Json hot_arr = Json::array();
  for (const auto& hs : st.hot_strips) {
    hot_arr.push_back(Json{
        {"adm", hs.adm},
        {"chip", hs.chip},
        {"ch", hs.ch},
        {"layer", hs.layer},
        {"axis", std::string(1U, hs.axis)},
        {"strip", hs.strip},
        {"occupancy", hs.occupancy},
        {"hold_seconds", hs.hold_seconds},
    });
  }

  Json alert_arr = Json::array();
  for (const auto& a : st.active_alerts) {
    Json detail = Json::object();
    try {
      detail = Json::parse(a.detail_json);
    } catch (...) {
      detail = Json::object();
    }
    alert_arr.push_back(Json{
        {"alarm_type", a.alarm_type},
        {"severity", a.severity},
        {"message", a.message},
        {"ts_utc_ns", a.ts_utc_ns},
        {"detail", std::move(detail)},
    });
  }

  return Json{
      {"service",
       {
           {"domain", "monitoring"},
           {"instance_id", st.instance_id.empty() ? cfg.instance_id : st.instance_id},
           {"core_git_sha", cfg.core_git_sha},
           {"contract_version", 1},
           {"read_only", true},
       }},
      {"mode", st.mode},
      {"health", st.health},
      {"observed_utc_ns", st.observed_utc_ns},
      {"observed_mono_ns", st.observed_mono_ns},
      {"regime", ToString(st.regime)},
      {"regime_since_utc_ns", st.regime_since_utc_ns},
      {"regime_source", st.regime_source},
      {"daq",
       {
           {"frames", st.frames},
           {"valid_frames", st.valid_frames},
           {"invalid_frames", st.invalid_frames},
           {"bytes", st.bytes},
           {"crc_errors", st.crc_errors},
           {"sync_mismatches", st.sync_mismatches},
           {"index_gaps", st.index_gaps},
           {"dropped_chunks", st.dropped_chunks},
       }},
      {"event",
       {
           {"triggers", st.triggers},
           {"coincidence_0p", st.coincidence_0p},
           {"coincidence_1p", st.coincidence_1p},
           {"coincidence_2p", st.coincidence_2p},
           {"coincidence_3p", st.coincidence_3p},
           {"trigger_rate_1s_hz", st.trigger_rate_1s_hz},
           {"trigger_rate_10s_hz", st.trigger_rate_10s_hz},
           {"baseline_rate_quiet_hz", st.baseline_rate_quiet_hz},
           {"baseline_rate_excavating_hz", st.baseline_rate_excavating_hz},
           {"burst_count", st.burst_count},
           {"coherent_burst_count", st.coherent_burst_count},
       }},
      {"external_telemetry",
       {
           {"present", st.has_external_telemetry},
           {"tbm_excavating", st.last_external_telemetry.tbm_excavating},
           {"vibration_rms_g", st.last_external_telemetry.vibration_rms_g},
           {"source", st.last_external_telemetry.source},
           {"received_utc_ns", st.last_external_telemetry.received_utc_ns},
       }},
      {"hot_strips", std::move(hot_arr)},
      {"active_alerts", std::move(alert_arr)},
      {"total_alerts_emitted", st.total_alerts_emitted},
  };
}

Json PlanesToJson(const std::vector<PlaneMetricsSnapshot>& planes) {
  Json arr = Json::array();
  for (const auto& p : planes) {
    arr.push_back(Json{
        {"layer", p.layer},
        {"axis", std::string(1U, p.axis)},
        {"mapped_strips", p.mapped_strips},
        {"hits", p.hits},
        {"triggers_seen", p.triggers_seen},
        {"occupancy", p.occupancy},
        {"strip_multiplicity_mean", p.strip_multiplicity_mean},
        {"strip_multiplicity_std", p.strip_multiplicity_std},
        {"strip_multiplicity_max", p.strip_multiplicity_max},
        {"coherent_burst_count", p.coherent_burst_count},
        {"hot_strip_count", p.hot_strip_count},
    });
  }
  return Json{{"planes", std::move(arr)}};
}

Json ChipsToJson(const std::vector<ChipMetricsSnapshot>& chips) {
  Json arr = Json::array();
  for (const auto& c : chips) {
    arr.push_back(Json{
        {"adm", c.adm},
        {"chip", c.chip},
        {"frames", c.frames},
        {"hits", c.hits},
        {"underflow_hits", c.underflow_hits},
        {"error_frames", c.error_frames},
        {"temp_count", c.temp_count},
        {"temp_mean", c.temp_mean},
        {"temp_std", c.temp_std},
        {"vt_count", c.vt_count},
        {"vt_mean", c.vt_mean},
        {"vt_std", c.vt_std},
        {"last_sr_raw", c.last_sr_raw},
        {"last_cr0_raw", c.last_cr0_raw},
        {"last_cr1_raw", c.last_cr1_raw},
        {"seu_cr0_mismatches", c.seu_cr0_mismatches},
        {"seu_cr1_mismatches", c.seu_cr1_mismatches},
        {"drift_flagged", c.drift_flagged},
    });
  }
  return Json{{"chips", std::move(arr)}};
}

Json CloudEventToJson(const DqmServerConfig& cfg,
                      std::uint64_t fallback_seq,
                      const DqmCloudEvent& ev) {
  Json data_obj = Json::object();
  if (!ev.data_json.empty()) {
    try {
      Json parsed = Json::parse(ev.data_json);
      if (parsed.is_object()) {
        data_obj = std::move(parsed);
      } else {
        data_obj = Json{{"value", std::move(parsed)}};
      }
    } catch (...) {
      data_obj = Json{{"raw", ev.data_json}};
    }
  }

  const std::uint64_t seq = (ev.seq > 0U) ? ev.seq : fallback_seq;
  Json out = {
      {"specversion", "1.0"},
      {"id", ev.id.empty() ? ("dqm-evt-" + std::to_string(seq)) : ev.id},
      {"source", ev.source.empty() ? ("/muon/monitoring/" + cfg.instance_id) : ev.source},
      {"type", ev.type.empty() ? "muon.dqm.event" : ev.type},
      {"time", ev.time_iso8601.empty() ? CurrentUtcIso8601() : ev.time_iso8601},
      {"datacontenttype", "application/json"},
      {"muonseqno", seq},
      {"data", std::move(data_obj)},
  };
  if (!ev.subject.empty()) {
    out["subject"] = ev.subject;
  }
  return out;
}

}  // namespace

struct LibhvDqmServer::Impl {
  DqmServerConfig cfg;
  DqmServerCallbacks cbs;

  std::mutex sse_mu;
  std::unordered_set<HttpResponseWriterPtr> sse_clients;
  std::atomic<std::uint64_t> sse_seq{0};

  hv::HttpService router;
  hv::HttpServer server;
  bool running{false};

  Impl(DqmServerConfig c, DqmServerCallbacks callbacks)
      : cfg(std::move(c)), cbs(std::move(callbacks)) {}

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

  void BroadcastEvent(const DqmCloudEvent& ev) {
    const std::uint64_t seq = ++sse_seq;
    const std::string payload = CloudEventToJson(cfg, seq, ev).dump();
    const std::string ev_name = ev.type.empty() ? "dqm" : ev.type;

    std::vector<HttpResponseWriterPtr> clients_copy;
    {
      std::lock_guard<std::mutex> lk(sse_mu);
      clients_copy.assign(sse_clients.begin(), sse_clients.end());
    }

    // Mandatory Stage-2 libhv guardrail: marshal cross-thread SSE writes onto owner loop.
    for (const auto& writer : clients_copy) {
      if (writer && writer->isConnected()) {
        PostToLoop(writer->io(), [writer, payload, ev_name]() {
          if (writer->isConnected()) {
            writer->SSEvent(payload, ev_name.c_str());
          }
        });
      }
    }
  }

  int HandlePostExternalTelemetry(HttpRequest* req, HttpResponse* resp) {
    if (req == nullptr || req->body.empty()) {
      return SetProblemResponse(resp,
                                400,
                                "https://muon.local/problems/bad-request",
                                "Empty external telemetry payload",
                                "Request body must be a non-empty JSON object.",
                                "/api/v1/dqm/external-telemetry",
                                "EMPTY_BODY");
    }

    Json body_json;
    try {
      body_json = Json::parse(req->body);
    } catch (const std::exception& e) {
      return SetProblemResponse(resp,
                                400,
                                "https://muon.local/problems/bad-request",
                                "Malformed JSON",
                                e.what(),
                                "/api/v1/dqm/external-telemetry",
                                "MALFORMED_JSON");
    }

    if (!body_json.is_object()) {
      return SetProblemResponse(resp,
                                400,
                                "https://muon.local/problems/bad-request",
                                "Invalid external telemetry payload",
                                "Payload must be a JSON object.",
                                "/api/v1/dqm/external-telemetry",
                                "BAD_REQUEST");
    }

    if (!body_json.contains("tbm_excavating") && !body_json.contains("vibration_rms_g")) {
      return SetProblemResponse(
          resp,
          400,
          "https://muon.local/problems/bad-request",
          "Missing telemetry fields",
          "Payload must specify 'tbm_excavating' (boolean) and/or 'vibration_rms_g' (number).",
          "/api/v1/dqm/external-telemetry",
          "INVALID_PARAMETERS");
    }

    ExternalTelemetryHint hint{};
    hint.received_utc_ns = NowUtcNs();

    if (body_json.contains("tbm_excavating")) {
      if (!body_json["tbm_excavating"].is_boolean()) {
        return SetProblemResponse(resp,
                                  400,
                                  "https://muon.local/problems/bad-request",
                                  "Invalid tbm_excavating",
                                  "Field 'tbm_excavating' must be a boolean.",
                                  "/api/v1/dqm/external-telemetry",
                                  "INVALID_PARAMETERS");
      }
      hint.tbm_excavating = body_json["tbm_excavating"].get<bool>();
    }

    if (body_json.contains("vibration_rms_g")) {
      if (!body_json["vibration_rms_g"].is_number()) {
        return SetProblemResponse(resp,
                                  400,
                                  "https://muon.local/problems/bad-request",
                                  "Invalid vibration_rms_g",
                                  "Field 'vibration_rms_g' must be a non-negative finite number.",
                                  "/api/v1/dqm/external-telemetry",
                                  "INVALID_PARAMETERS");
      }
      hint.vibration_rms_g = body_json["vibration_rms_g"].get<double>();
      if (!std::isfinite(hint.vibration_rms_g) || hint.vibration_rms_g < 0.0) {
        return SetProblemResponse(resp,
                                  400,
                                  "https://muon.local/problems/bad-request",
                                  "Invalid vibration_rms_g",
                                  "Field 'vibration_rms_g' must be >= 0 and finite.",
                                  "/api/v1/dqm/external-telemetry",
                                  "INVALID_PARAMETERS");
      }
    }

    if (body_json.contains("source")) {
      if (!body_json["source"].is_string()) {
        return SetProblemResponse(resp,
                                  400,
                                  "https://muon.local/problems/bad-request",
                                  "Invalid source",
                                  "Field 'source' must be a string.",
                                  "/api/v1/dqm/external-telemetry",
                                  "INVALID_PARAMETERS");
      }
      hint.source = body_json["source"].get<std::string>();
    }

    if (cbs.on_external_telemetry) {
      cbs.on_external_telemetry(hint);
    }

    std::string current_regime = "QUIET";
    if (cbs.get_status) {
      current_regime = ToString(cbs.get_status().regime);
    }

    const Json reply = {
        {"accepted", true},
        {"tbm_excavating", hint.tbm_excavating},
        {"vibration_rms_g", hint.vibration_rms_g},
        {"source", hint.source},
        {"regime", current_regime},
    };
    return SetJsonResponse(resp, 200, kMediaJson, reply);
  }
};

LibhvDqmServer::LibhvDqmServer(DqmServerConfig config, DqmServerCallbacks callbacks)
    : config_(config),
      impl_(std::make_unique<Impl>(std::move(config), std::move(callbacks))) {
  auto* self = impl_.get();

  // Strictly read-only DQM endpoints matching core/contracts/science/api/dqm_openapi.yaml.
  self->router.GET("/api/v1/dqm/status", [self](HttpRequest*, HttpResponse* resp) {
    const DqmStatusSnapshot st = self->cbs.get_status ? self->cbs.get_status() : DqmStatusSnapshot{};
    return SetJsonResponse(resp, 200, kMediaJson, StatusToJson(self->cfg, st));
  });

  self->router.GET("/api/v1/dqm/planes", [self](HttpRequest*, HttpResponse* resp) {
    const auto planes =
        self->cbs.get_planes ? self->cbs.get_planes() : std::vector<PlaneMetricsSnapshot>{};
    return SetJsonResponse(resp, 200, kMediaJson, PlanesToJson(planes));
  });

  self->router.GET("/api/v1/dqm/chips", [self](HttpRequest*, HttpResponse* resp) {
    const auto chips =
        self->cbs.get_chips ? self->cbs.get_chips() : std::vector<ChipMetricsSnapshot>{};
    return SetJsonResponse(resp, 200, kMediaJson, ChipsToJson(chips));
  });

  self->router.POST("/api/v1/dqm/external-telemetry",
                    [self](HttpRequest* req, HttpResponse* resp) {
                      return self->HandlePostExternalTelemetry(req, resp);
                    });

  self->router.GET("/metrics", [self](HttpRequest*, HttpResponse* resp) {
    resp->SetHeader("Content-Type", kMediaOpenMetrics);
    const std::string body =
        self->cbs.render_openmetrics ? self->cbs.render_openmetrics() : std::string("# EOF\n");
    resp->SetBody(body);
    return 200;
  });

  // SSE stream (/api/v1/dqm/events) emitting CNCF CloudEvents 1.0 envelopes (dqm_asyncapi.yaml).
  self->router.GET("/api/v1/dqm/events",
                   [self](const HttpRequestPtr&, const HttpResponseWriterPtr& writer) {
                     writer->Begin();
                     writer->WriteStatus(HTTP_STATUS_OK);
                     writer->WriteHeader("Content-Type", "text/event-stream");
                     writer->WriteHeader("Cache-Control", "no-cache");
                     writer->WriteHeader("Connection", "keep-alive");
                     writer->EndHeaders();

                     // Emit initial snapshot handshake CloudEvent so subscribers confirm readiness.
                     const DqmStatusSnapshot st =
                         self->cbs.get_status ? self->cbs.get_status() : DqmStatusSnapshot{};
                     DqmCloudEvent hello{};
                     hello.seq = ++self->sse_seq;
                     hello.id = "dqm-stream-" + std::to_string(hello.seq);
                     hello.source = "/muon/monitoring/" + self->cfg.instance_id;
                     hello.type = "muon.dqm.status.snapshot";
                     hello.time_iso8601 = CurrentUtcIso8601();
                     hello.data_json = StatusToJson(self->cfg, st).dump();
                     writer->SSEvent(CloudEventToJson(self->cfg, hello.seq, hello).dump(),
                                     hello.type.c_str());

                     {
                       std::lock_guard<std::mutex> lk(self->sse_mu);
                       self->sse_clients.insert(writer);
                     }
                     writer->onclose = [self, weak_writer = std::weak_ptr<hv::HttpResponseWriter>(
                                                  writer)]() {
                       if (auto locked = weak_writer.lock()) {
                         std::lock_guard<std::mutex> lk(self->sse_mu);
                         self->sse_clients.erase(locked);
                       }
                     };
                   });

  self->server.registerHttpService(&self->router);
}

LibhvDqmServer::~LibhvDqmServer() { Stop(); }

bool LibhvDqmServer::Start() {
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

void LibhvDqmServer::Stop() noexcept {
  if (!impl_->running) {
    return;
  }
  {
    std::lock_guard<std::mutex> lk(impl_->sse_mu);
    impl_->sse_clients.clear();
  }
  impl_->server.stop();
  impl_->running = false;
}

void LibhvDqmServer::PublishEvent(const DqmCloudEvent& event) {
  if (impl_->running) {
    impl_->BroadcastEvent(event);
  }
}

int LibhvDqmServer::bound_port() const noexcept { return config_.port; }

}  // namespace muon::monitoring
