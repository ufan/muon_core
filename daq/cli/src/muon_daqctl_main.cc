#include "muon/daq/cli/http_client.hh"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using muon::daq::cli::HttpClient;
using muon::daq::cli::HttpClientConfig;
using muon::daq::cli::HttpResponse;
using muon::daq::cli::ParsedEndpoint;
using muon::daq::cli::ParseHttpEndpoint;
using muon::daq::cli::SseEvent;
using muon::daq::cli::SseResult;

constexpr int kExitOk = 0;
constexpr int kExitHttpError = 1;
constexpr int kExitUsageOrTransport = 2;

volatile std::sig_atomic_t g_stop_signal = 0;

void HandleSignal(int) noexcept { g_stop_signal = 1; }

void InstallSignalHandlers() {
  struct sigaction sa {};
  sa.sa_handler = HandleSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;  // Intentionally no SA_RESTART so poll() wakes on SIGINT/SIGTERM.
  ::sigaction(SIGINT, &sa, nullptr);
  ::sigaction(SIGTERM, &sa, nullptr);
  std::signal(SIGPIPE, SIG_IGN);
}

struct GlobalOptions {
  std::string endpoint;
  int timeout_ms{15000};
  bool json_output{false};
  std::string lease_id;
};

std::string DefaultEndpoint() {
  const char* env = std::getenv("MUON_DAQ_URL");
  if (env != nullptr && env[0] != '\0') {
    return std::string(env);
  }
  return "http://127.0.0.1:8080";
}

void PrintUsage(std::ostream& out, const char* prog) {
  out << "Usage: " << prog << " [global options] <command> [command options]\n\n"
      << "Native operator CLI for muon_daqd (OpenAPI 3.1.0 + SSE CloudEvents + OpenMetrics).\n\n"
      << "Global options (accepted before or after <command>):\n"
      << "  --endpoint <url>          Base HTTP URL (default: $MUON_DAQ_URL or http://127.0.0.1:8080)\n"
      << "  --timeout-ms <ms>         HTTP connect/read timeout in ms (default: 15000)\n"
      << "  --lease-id <id>           Control lease ID sent as X-Muon-Lease-Id header\n"
      << "  --json                    Emit machine-readable JSON (or JSONL for watch)\n"
      << "  -h, --help                Show help and exit\n\n"
      << "Commands:\n"
      << "  status                    GET  /api/v1/daq/status\n"
      << "  connect                   POST /api/v1/daq/commands/connect\n"
      << "  disconnect                POST /api/v1/daq/commands/disconnect\n"
      << "  configure [options]       POST /api/v1/daq/commands/configure\n"
      << "  start                     POST /api/v1/daq/commands/start\n"
      << "  stop                      POST /api/v1/daq/commands/stop\n"
      << "  abort                     POST /api/v1/daq/commands/abort\n"
      << "  reset                     POST /api/v1/daq/commands/reset\n"
      << "  lease <acquire|renew|release|status>\n"
      << "                            GET/POST /api/v1/daq/lease\n"
      << "  runs <current|list|get>   GET  /api/v1/daq/runs[/current|/<run_id>]\n"
      << "  metrics [--summary]       GET  /metrics (raw OpenMetrics, --summary, or --json)\n"
      << "  watch [options]           GET  /api/v1/daq/events/status (SSE CloudEvents 1.0)\n\n"
      << "Shared lifecycle command options (connect|disconnect|configure|start|stop|abort|reset):\n"
      << "  --command-id <id>         Explicit request_id (alias: --request-id)\n"
      << "  --actor <name>            Operator / caller identity (default: muon_daqctl, alias: --issued-by)\n"
      << "  --reason <text>           Optional audit reason annotation\n\n"
      << "Configure options:\n"
      << "  --work-mode <mode>        baseline|cosmic|0x0F|0x0B|0x00|0x01\n"
      << "  --threshold-mode <mode>   field_relative|lab_absolute\n"
      << "  --threshold-file <path>   Per-channel threshold file path (JSON/CSV)\n"
      << "  --fired-strips <n>        Fired strips uint8 (opcode 0x05, alias: --threshold-count)\n"
      << "  --trigger-layers <n>      Trigger layers uint8 (opcode 0x81, alias: --trigger-mode)\n"
      << "  --chips-per-adm <n>       Chips per ADM board [1..255]\n"
      << "  --adm-select <mask>       ADM bitmask override (e.g. 0x07, 0 = auto)\n"
      << "  --reg0 <val>              24-bit reg0 default (dec or 0x hex)\n"
      << "  --reg1 <val>              24-bit reg1 default (dec or 0x hex)\n"
      << "  --default-threshold <n>   Default absolute ADC threshold (dec or 0x hex)\n"
      << "  --clear-thresholds        Clear cached per-channel thresholds\n"
      << "  --recording <true|false>  Enable or disable MCAP segment recording\n"
      << "  --conditions-snapshot-id <id>\n"
      << "                            Conditions snapshot provenance ID\n"
      << "  --campaign-id <id>        Campaign identifier persisted into manifest & MCAP\n"
      << "  --run-type <type>         Run type: cosmic | baseline_calib | canary\n"
      << "  --params-json <json>      JSON object merged/overlaid into parameters\n\n"
      << "Lease options:\n"
      << "  --owner <id>              Lease owner ID for acquire (default: muon_daqctl)\n"
      << "  --ttl <seconds>           Lease TTL in seconds (default: 60, alias: --ttl-seconds)\n\n"
      << "Watch options:\n"
      << "  --count <N>               Stop after receiving N CloudEvents (0 = unlimited)\n"
      << "  --timeout-s <S>           Stream timeout in seconds (alias: --timeout)\n"
      << "  --path <path>             Override SSE path (default: /api/v1/daq/events/status)\n\n"
      << "Exit codes:\n"
      << "  0  Success (HTTP 2xx / clean watch completion)\n"
      << "  1  HTTP 4xx/5xx error (RFC 9457 ProblemDetails printed to stderr)\n"
      << "  2  CLI usage error or network/transport failure\n";
}

bool MatchesFlag(std::string_view arg, std::string_view flag) {
  if (arg == flag) {
    return true;
  }
  return arg.size() > flag.size() && arg.substr(0, flag.size()) == flag &&
         arg[flag.size()] == '=';
}

bool TakeFlagValue(const std::vector<std::string>& args,
                   std::size_t& idx,
                   std::string_view flag,
                   std::string& value_out) {
  const std::string_view arg(args[idx]);
  if (arg == flag) {
    if (idx + 1U >= args.size()) {
      std::cerr << "error: missing value for " << flag << "\n";
      return false;
    }
    value_out = args[++idx];
    return true;
  }
  const std::string prefix = std::string(flag) + "=";
  if (arg.size() >= prefix.size() && arg.substr(0, prefix.size()) == prefix) {
    value_out = std::string(arg.substr(prefix.size()));
    return true;
  }
  return false;
}

bool ParseUint64(const std::string& s, std::uint64_t& out) {
  if (s.empty() || s[0] == '-' || s[0] == '+') {
    return false;
  }
  char* endptr = nullptr;
  errno = 0;
  const unsigned long long val = std::strtoull(s.c_str(), &endptr, 0);
  if (errno != 0 || endptr == nullptr || *endptr != '\0') {
    return false;
  }
  out = static_cast<std::uint64_t>(val);
  return true;
}

bool ParsePositiveInt(const std::string& s, int& out) {
  std::uint64_t val = 0;
  if (!ParseUint64(s, val) || val == 0U || val > 2147483647ULL) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

bool ParseBoolString(const std::string& s, bool& out) {
  std::string lower = s;
  for (char& c : lower) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (lower == "true" || lower == "1" || lower == "yes" || lower == "on") {
    out = true;
    return true;
  }
  if (lower == "false" || lower == "0" || lower == "no" || lower == "off") {
    out = false;
    return true;
  }
  return false;
}

std::string GenerateRequestId() {
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  std::ostringstream oss;
  oss << "daqctl-" << now_ms << "-" << static_cast<long>(::getpid());
  return oss.str();
}

std::string UrlEncodePathSegment(const std::string& s) {
  std::ostringstream oss;
  oss << std::hex << std::uppercase;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      oss << static_cast<char>(c);
    } else {
      oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
    }
  }
  return oss.str();
}

void PrintHttpProblem(int status_code,
                      const std::string& body,
                      bool json_output) {
  nlohmann::json parsed;
  bool is_json = false;
  if (!body.empty()) {
    try {
      parsed = nlohmann::json::parse(body);
      is_json = parsed.is_object();
    } catch (...) {
      is_json = false;
    }
  }

  if (is_json) {
    const int st = parsed.value("status", status_code);
    const std::string title = parsed.value("title", std::string("HTTP Error"));
    const std::string detail = parsed.value("detail", std::string());
    const std::string error_code = parsed.value("error_code", std::string());
    const std::string req_id = parsed.value("request_id", std::string());

    std::cerr << "error: HTTP " << st << " " << title;
    if (!error_code.empty()) {
      std::cerr << " [" << error_code << "]";
    }
    if (!detail.empty()) {
      std::cerr << ": " << detail;
    }
    if (!req_id.empty()) {
      std::cerr << " (request_id=" << req_id << ")";
    }
    std::cerr << "\n";

    if (json_output) {
      std::cout << parsed.dump() << "\n";
    }
  } else {
    std::cerr << "error: HTTP " << status_code;
    if (!body.empty()) {
      std::cerr << ": " << body;
    }
    std::cerr << "\n";
    if (json_output) {
      nlohmann::json fallback = {
          {"status", status_code},
          {"title", "HTTP Error"},
          {"detail", body},
      };
      std::cout << fallback.dump() << "\n";
    }
  }
}

int CheckHttpResponse(const HttpResponse& resp, bool json_output) {
  if (!resp.transport_error.empty()) {
    std::cerr << "error: transport failure: " << resp.transport_error << "\n";
    return kExitUsageOrTransport;
  }
  if (!resp.ok()) {
    PrintHttpProblem(resp.status_code, resp.body, json_output);
    return kExitHttpError;
  }
  return kExitOk;
}

HttpClient MakeClient(const GlobalOptions& opts) {
  HttpClientConfig cfg{};
  cfg.endpoint = opts.endpoint;
  cfg.read_timeout_ms = opts.timeout_ms;
  cfg.connect_timeout_ms = std::min(opts.timeout_ms, 5000);
  return HttpClient(std::move(cfg));
}

int HandleStatus(const GlobalOptions& opts, const std::vector<std::string>& args) {
  if (!args.empty()) {
    std::cerr << "error: unexpected argument for 'status': " << args[0] << "\n";
    return kExitUsageOrTransport;
  }
  const HttpClient client = MakeClient(opts);
  const HttpResponse resp = client.Request("GET", "/api/v1/daq/status");
  const int rc = CheckHttpResponse(resp, opts.json_output);
  if (rc != kExitOk) {
    return rc;
  }
  if (opts.json_output) {
    std::cout << resp.body << "\n";
    return kExitOk;
  }

  try {
    const auto j = nlohmann::json::parse(resp.body);
    std::cout << "DAQ Status\n";
    if (j.contains("service") && j["service"].is_object()) {
      const auto& svc = j["service"];
      std::cout << "  instance        : " << svc.value("instance_id", "") << " ("
                << svc.value("domain", "daq") << ", sha=" << svc.value("core_git_sha", "")
                << ")\n";
      if (svc.contains("target_id") && !svc["target_id"].get<std::string>().empty()) {
        std::cout << "  target          : " << svc.value("target_id", "") << "\n";
      }
    }
    std::cout << "  state           : " << j.value("state", "unknown");
    const std::string sub = j.value("fault_substate", "none");
    if (sub != "none" && !sub.empty()) {
      std::cout << " (" << sub << ")";
    }
    std::cout << "\n";
    std::cout << "  health          : " << j.value("health", "unknown") << "\n";
    std::cout << "  link_state      : " << j.value("link_state", "unknown") << "\n";
    std::cout << "  storage_state   : " << j.value("storage_state", "unknown") << "\n";
    std::cout << "  consumer_degr   : "
              << (j.value("consumer_degraded", false) ? "true" : "false") << "\n";
    std::cout << "  rearm_volatile  : "
              << (j.value("rearm_volatile_only", false) ? "true" : "false") << "\n";
    if (j.contains("active_run_id") && j["active_run_id"].is_string()) {
      std::cout << "  active_run_id   : " << j["active_run_id"].get<std::string>() << "\n";
    }
    if (j.contains("continuity") && j["continuity"].is_object()) {
      const auto& c = j["continuity"];
      std::cout << "  continuity      : " << c.value("state", "unknown")
                << " (valid_frames=" << c.value("valid_frames", 0ULL)
                << ", dropped_frames=" << c.value("dropped_frames", 0ULL)
                << ", crc_errors=" << c.value("crc_errors", 0ULL) << ")\n";
    }
    if (j.contains("alarms") && j["alarms"].is_array()) {
      std::cout << "  alarms          : " << j["alarms"].size() << "\n";
    }
  } catch (const std::exception& e) {
    std::cerr << "error: failed to parse status JSON: " << e.what() << "\n";
    return kExitUsageOrTransport;
  }
  return kExitOk;
}

int HandleLifecycleCommand(const GlobalOptions& opts,
                           const std::string& subcmd,
                           const std::string& fsm_command,
                           const std::vector<std::string>& args) {
  std::string command_id;
  std::string actor = "muon_daqctl";
  std::string reason;
  nlohmann::json params = nlohmann::json::object();
  std::string params_json_str;

  const bool is_configure = (subcmd == "configure");

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg(args[i]);
    std::string val;
    if (MatchesFlag(arg, "--command-id") || MatchesFlag(arg, "--request-id")) {
      const std::string_view flag =
          MatchesFlag(arg, "--command-id") ? std::string_view("--command-id")
                                           : std::string_view("--request-id");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      command_id = val;
    } else if (MatchesFlag(arg, "--actor") || MatchesFlag(arg, "--issued-by")) {
      const std::string_view flag = MatchesFlag(arg, "--actor") ? std::string_view("--actor")
                                                                : std::string_view("--issued-by");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      actor = val;
    } else if (MatchesFlag(arg, "--reason")) {
      if (!TakeFlagValue(args, i, "--reason", val)) return kExitUsageOrTransport;
      reason = val;
    } else if (is_configure && MatchesFlag(arg, "--work-mode")) {
      if (!TakeFlagValue(args, i, "--work-mode", val)) return kExitUsageOrTransport;
      params["work_mode"] = val;
    } else if (is_configure && MatchesFlag(arg, "--threshold-mode")) {
      if (!TakeFlagValue(args, i, "--threshold-mode", val)) return kExitUsageOrTransport;
      params["threshold_mode"] = val;
    } else if (is_configure && MatchesFlag(arg, "--threshold-file")) {
      if (!TakeFlagValue(args, i, "--threshold-file", val)) return kExitUsageOrTransport;
      params["threshold_file"] = val;
    } else if (is_configure &&
               (MatchesFlag(arg, "--fired-strips") || MatchesFlag(arg, "--threshold-count"))) {
      const std::string_view flag = MatchesFlag(arg, "--fired-strips")
                                        ? std::string_view("--fired-strips")
                                        : std::string_view("--threshold-count");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 255ULL) {
        std::cerr << "error: invalid " << flag << " '" << val << "' (expected 0..255)\n";
        return kExitUsageOrTransport;
      }
      params["fired_strips"] = static_cast<std::uint32_t>(n);
    } else if (is_configure &&
               (MatchesFlag(arg, "--trigger-mode") || MatchesFlag(arg, "--trigger-layers"))) {
      const std::string_view flag = MatchesFlag(arg, "--trigger-mode")
                                        ? std::string_view("--trigger-mode")
                                        : std::string_view("--trigger-layers");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 255ULL) {
        std::cerr << "error: invalid " << flag << " '" << val << "' (expected 0..255)\n";
        return kExitUsageOrTransport;
      }
      params["trigger_layers"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && MatchesFlag(arg, "--chips-per-adm")) {
      if (!TakeFlagValue(args, i, "--chips-per-adm", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n == 0ULL || n > 255ULL) {
        std::cerr << "error: invalid --chips-per-adm '" << val << "' (expected 1..255)\n";
        return kExitUsageOrTransport;
      }
      params["chips_per_adm"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && MatchesFlag(arg, "--adm-select")) {
      if (!TakeFlagValue(args, i, "--adm-select", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 255ULL) {
        std::cerr << "error: invalid --adm-select '" << val << "' (expected 0..255)\n";
        return kExitUsageOrTransport;
      }
      params["adm_select"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && MatchesFlag(arg, "--reg0")) {
      if (!TakeFlagValue(args, i, "--reg0", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 0xFFFFFFULL) {
        std::cerr << "error: invalid --reg0 '" << val << "' (expected 24-bit unsigned)\n";
        return kExitUsageOrTransport;
      }
      params["reg0"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && MatchesFlag(arg, "--reg1")) {
      if (!TakeFlagValue(args, i, "--reg1", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 0xFFFFFFULL) {
        std::cerr << "error: invalid --reg1 '" << val << "' (expected 24-bit unsigned)\n";
        return kExitUsageOrTransport;
      }
      params["reg1"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && MatchesFlag(arg, "--default-threshold")) {
      if (!TakeFlagValue(args, i, "--default-threshold", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n) || n > 0xFFFFFFFFULL) {
        std::cerr << "error: invalid --default-threshold '" << val << "'\n";
        return kExitUsageOrTransport;
      }
      params["default_absolute_threshold"] = static_cast<std::uint32_t>(n);
    } else if (is_configure && arg == "--clear-thresholds") {
      params["clear_chip_thresholds"] = true;
    } else if (is_configure && MatchesFlag(arg, "--recording")) {
      if (!TakeFlagValue(args, i, "--recording", val)) return kExitUsageOrTransport;
      bool b = false;
      if (!ParseBoolString(val, b)) {
        std::cerr << "error: invalid --recording '" << val << "' (expected true or false)\n";
        return kExitUsageOrTransport;
      }
      params["recording_enabled"] = b;
    } else if (is_configure && MatchesFlag(arg, "--conditions-snapshot-id")) {
      if (!TakeFlagValue(args, i, "--conditions-snapshot-id", val)) return kExitUsageOrTransport;
      params["conditions_snapshot_id"] = val;
    } else if (is_configure && MatchesFlag(arg, "--campaign-id")) {
      if (!TakeFlagValue(args, i, "--campaign-id", val)) return kExitUsageOrTransport;
      params["campaign_id"] = val;
    } else if (is_configure && MatchesFlag(arg, "--run-type")) {
      if (!TakeFlagValue(args, i, "--run-type", val)) return kExitUsageOrTransport;
      params["run_type"] = val;
    } else if (is_configure && MatchesFlag(arg, "--params-json")) {
      if (!TakeFlagValue(args, i, "--params-json", val)) return kExitUsageOrTransport;
      params_json_str = val;
    } else {
      std::cerr << "error: unknown option '" << arg << "' for command '" << subcmd << "'\n";
      return kExitUsageOrTransport;
    }
  }

  if (!params_json_str.empty()) {
    try {
      const auto extra = nlohmann::json::parse(params_json_str);
      if (!extra.is_object()) {
        std::cerr << "error: --params-json must be a JSON object\n";
        return kExitUsageOrTransport;
      }
      for (auto it = extra.begin(); it != extra.end(); ++it) {
        params[it.key()] = it.value();
      }
    } catch (const std::exception& e) {
      std::cerr << "error: invalid --params-json: " << e.what() << "\n";
      return kExitUsageOrTransport;
    }
  }

  if (command_id.empty()) {
    command_id = GenerateRequestId();
  }

  std::string issued_by = actor;
  if (!reason.empty()) {
    issued_by += " (reason: " + reason + ")";
  }

  nlohmann::json body = {
      {"request_id", command_id},
      {"command", fsm_command},
      {"issued_by", issued_by},
  };
  if (!params.empty()) {
    body["parameters"] = std::move(params);
  }

  const HttpClient client = MakeClient(opts);
  const std::string path = "/api/v1/daq/commands/" + subcmd;
  std::map<std::string, std::string> headers;
  if (!opts.lease_id.empty()) {
    headers["X-Muon-Lease-Id"] = opts.lease_id;
  }
  const HttpResponse resp =
      client.Request("POST", path, body.dump(), "application/json", headers);
  const int rc = CheckHttpResponse(resp, opts.json_output);
  if (rc != kExitOk) {
    return rc;
  }

  if (opts.json_output) {
    std::cout << resp.body << "\n";
    return kExitOk;
  }

  try {
    const auto j = nlohmann::json::parse(resp.body);
    std::cout << "Command " << subcmd << " accepted\n"
              << "  request_id      : " << j.value("request_id", command_id) << "\n"
              << "  transition      : " << j.value("previous_state", "?") << " -> "
              << j.value("state", "?") << "\n"
              << "  health          : " << j.value("health", "unknown") << "\n"
              << "  action_summary  : " << j.value("action_summary", "") << "\n";
  } catch (const std::exception& e) {
    std::cerr << "error: failed to parse command response JSON: " << e.what() << "\n";
    return kExitUsageOrTransport;
  }
  return kExitOk;
}

int HandleLease(const GlobalOptions& opts, const std::vector<std::string>& args) {
  if (args.empty()) {
    std::cerr << "error: 'lease' requires a subcommand: acquire | renew | release | status\n";
    return kExitUsageOrTransport;
  }
  const std::string& action = args[0];
  const HttpClient client = MakeClient(opts);

  if (action == "status") {
    if (args.size() > 1U) {
      std::cerr << "error: unexpected argument for 'lease status': " << args[1] << "\n";
      return kExitUsageOrTransport;
    }
    const HttpResponse resp = client.Request("GET", "/api/v1/daq/lease");
    const int rc = CheckHttpResponse(resp, opts.json_output);
    if (rc != kExitOk) {
      return rc;
    }
    if (opts.json_output) {
      std::cout << resp.body << "\n";
      return kExitOk;
    }
    try {
      const auto j = nlohmann::json::parse(resp.body);
      std::cout << "Control Lease\n"
                << "  active            : " << (j.value("active", false) ? "true" : "false") << "\n"
                << "  owner             : " << j.value("owner", "") << "\n"
                << "  lease_id          : " << j.value("lease_id", "") << "\n"
                << "  remaining_seconds : " << j.value("remaining_seconds", 0ULL) << "\n";
    } catch (const std::exception& e) {
      std::cerr << "error: failed to parse lease JSON: " << e.what() << "\n";
      return kExitUsageOrTransport;
    }
    return kExitOk;
  }

  if (action != "acquire" && action != "renew" && action != "release") {
    std::cerr << "error: unknown 'lease' subcommand '" << action
              << "' (expected acquire, renew, release, or status)\n";
    return kExitUsageOrTransport;
  }

  std::string owner = "muon_daqctl";
  double ttl_seconds = 60.0;
  bool has_ttl = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string_view arg(args[i]);
    std::string val;
    if (MatchesFlag(arg, "--owner")) {
      if (!TakeFlagValue(args, i, "--owner", val)) return kExitUsageOrTransport;
      owner = val;
    } else if (MatchesFlag(arg, "--ttl") || MatchesFlag(arg, "--ttl-seconds")) {
      const std::string_view flag = MatchesFlag(arg, "--ttl") ? std::string_view("--ttl")
                                                              : std::string_view("--ttl-seconds");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      char* endptr = nullptr;
      errno = 0;
      const double secs = std::strtod(val.c_str(), &endptr);
      if (errno != 0 || val.empty() || endptr == nullptr || *endptr != '\0' ||
          !std::isfinite(secs) || secs <= 0.0 || secs > 86400.0) {
        std::cerr << "error: invalid " << flag << " '" << val << "'\n";
        return kExitUsageOrTransport;
      }
      ttl_seconds = secs;
      has_ttl = true;
    } else {
      std::cerr << "error: unknown option '" << arg << "' for command 'lease " << action << "'\n";
      return kExitUsageOrTransport;
    }
  }

  nlohmann::json body = {
      {"action", action},
  };
  if (action == "acquire") {
    body["owner"] = owner;
    body["ttl_seconds"] = ttl_seconds;
  } else if (action == "renew") {
    body["ttl_seconds"] = has_ttl ? ttl_seconds : 60.0;
  }
  if (!opts.lease_id.empty()) {
    body["lease_id"] = opts.lease_id;
  }

  std::map<std::string, std::string> headers;
  if (!opts.lease_id.empty()) {
    headers["X-Muon-Lease-Id"] = opts.lease_id;
  }
  const HttpResponse resp =
      client.Request("POST", "/api/v1/daq/lease", body.dump(), "application/json", headers);
  const int rc = CheckHttpResponse(resp, opts.json_output);
  if (rc != kExitOk) {
    return rc;
  }
  if (opts.json_output) {
    std::cout << resp.body << "\n";
    return kExitOk;
  }
  try {
    const auto j = nlohmann::json::parse(resp.body);
    std::cout << "Lease " << action << " ok\n"
              << "  active            : " << (j.value("active", false) ? "true" : "false") << "\n"
              << "  owner             : " << j.value("owner", "") << "\n"
              << "  lease_id          : " << j.value("lease_id", "") << "\n"
              << "  remaining_seconds : " << j.value("remaining_seconds", 0ULL) << "\n";
  } catch (const std::exception& e) {
    std::cerr << "error: failed to parse lease response JSON: " << e.what() << "\n";
    return kExitUsageOrTransport;
  }
  return kExitOk;
}

void PrintRunManifestSummary(const nlohmann::json& j) {
  std::cout << "Run Manifest\n"
            << "  run_id          : " << j.value("run_id", "") << "\n"
            << "  target          : " << j.value("target", "") << "\n"
            << "  device_id       : " << j.value("device_id", "") << "\n"
            << "  storage_profile : " << j.value("storage_profile", "") << "\n";
  if (j.contains("started_at") && j["started_at"].is_object()) {
    std::cout << "  started_utc_ns  : " << j["started_at"].value("utc_ns", 0ULL) << "\n";
  }
  if (j.contains("ended_at") && j["ended_at"].is_object()) {
    std::cout << "  ended_utc_ns    : " << j["ended_at"].value("utc_ns", 0ULL) << "\n";
  } else {
    std::cout << "  ended_utc_ns    : <active>\n";
  }
  if (j.contains("provenance") && j["provenance"].is_object()) {
    const auto& p = j["provenance"];
    std::cout << "  conditions_id   : " << p.value("conditions_snapshot_id", "") << "\n";
    if (p.contains("resolved_conditions") && p["resolved_conditions"].is_object()) {
      const auto& rc = p["resolved_conditions"];
      std::cout << "  acq_mode        : " << rc.value("acquisition_mode", "") << "\n"
                << "  threshold_mode  : " << rc.value("threshold_convention", "") << "\n"
                << "  recording       : " << (rc.value("recording_enabled", false) ? "true" : "false")
                << "\n";
    }
  }
  if (j.contains("segments") && j["segments"].is_array()) {
    std::uint64_t raw_bytes = 0;
    std::uint64_t stored_bytes = 0;
    for (const auto& s : j["segments"]) {
      if (s.is_object()) {
        raw_bytes += s.value("raw_data_bytes", 0ULL);
        stored_bytes += s.value("stored_bytes", 0ULL);
      }
    }
    std::cout << "  segments        : " << j["segments"].size()
              << " (raw_bytes=" << raw_bytes << ", stored_bytes=" << stored_bytes << ")\n";
  }
}

int HandleRuns(const GlobalOptions& opts, const std::vector<std::string>& args) {
  if (args.empty()) {
    std::cerr << "error: 'runs' requires a subcommand: current | list | get <run_id>\n";
    return kExitUsageOrTransport;
  }

  const std::string& action = args[0];
  std::string path;
  if (action == "current") {
    if (args.size() > 1U) {
      std::cerr << "error: unexpected argument for 'runs current': " << args[1] << "\n";
      return kExitUsageOrTransport;
    }
    path = "/api/v1/daq/runs/current";
  } else if (action == "list") {
    if (args.size() > 1U) {
      std::cerr << "error: unexpected argument for 'runs list': " << args[1] << "\n";
      return kExitUsageOrTransport;
    }
    path = "/api/v1/daq/runs";
  } else if (action == "get") {
    if (args.size() != 2U || args[1].empty()) {
      std::cerr << "error: 'runs get' requires <run_id>\n";
      return kExitUsageOrTransport;
    }
    path = "/api/v1/daq/runs/" + UrlEncodePathSegment(args[1]);
  } else {
    std::cerr << "error: unknown 'runs' subcommand '" << action
              << "' (expected current, list, or get)\n";
    return kExitUsageOrTransport;
  }

  const HttpClient client = MakeClient(opts);
  const HttpResponse resp = client.Request("GET", path);
  const int rc = CheckHttpResponse(resp, opts.json_output);
  if (rc != kExitOk) {
    return rc;
  }

  if (opts.json_output) {
    std::cout << resp.body << "\n";
    return kExitOk;
  }

  try {
    const auto j = nlohmann::json::parse(resp.body);
    if (action == "list") {
      if (j.is_array()) {
        std::cout << "Runs (" << j.size() << ")\n";
        for (const auto& item : j) {
          if (item.is_string()) {
            std::cout << "  - " << item.get<std::string>() << "\n";
          } else if (item.is_object()) {
            std::cout << "  - " << item.value("run_id", item.dump()) << "\n";
          }
        }
      } else {
        std::cout << j.dump(2) << "\n";
      }
    } else {
      PrintRunManifestSummary(j);
    }
  } catch (const std::exception& e) {
    std::cerr << "error: failed to parse runs JSON: " << e.what() << "\n";
    return kExitUsageOrTransport;
  }
  return kExitOk;
}

struct ParsedOpenMetrics {
  std::map<std::string, std::string> state_info;
  std::map<std::string, nlohmann::json> metrics;
};

std::map<std::string, std::string> ParseOpenMetricsLabels(const std::string& label_str) {
  std::map<std::string, std::string> labels;
  std::size_t pos = 0;
  while (pos < label_str.size()) {
    while (pos < label_str.size() && (label_str[pos] == ' ' || label_str[pos] == ',')) {
      ++pos;
    }
    const std::size_t eq = label_str.find('=', pos);
    if (eq == std::string::npos) {
      break;
    }
    std::string key = label_str.substr(pos, eq - pos);
    while (!key.empty() && key.back() == ' ') {
      key.pop_back();
    }
    pos = eq + 1U;
    if (pos >= label_str.size() || label_str[pos] != '"') {
      break;
    }
    ++pos;
    std::string val;
    while (pos < label_str.size() && label_str[pos] != '"') {
      if (label_str[pos] == '\\' && pos + 1U < label_str.size()) {
        ++pos;
      }
      val.push_back(label_str[pos++]);
    }
    if (pos < label_str.size() && label_str[pos] == '"') {
      ++pos;
    }
    if (!key.empty()) {
      labels[key] = val;
    }
  }
  return labels;
}

ParsedOpenMetrics ParseOpenMetricsText(const std::string& text) {
  ParsedOpenMetrics out;
  std::istringstream iss(text);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#') {
      continue;
    }

    std::string name;
    std::string labels_raw;
    std::size_t val_pos = std::string::npos;

    const std::size_t brace_open = line.find('{');
    if (brace_open != std::string::npos) {
      name = line.substr(0, brace_open);
      const std::size_t brace_close = line.find('}', brace_open + 1U);
      if (brace_close == std::string::npos) {
        continue;
      }
      labels_raw = line.substr(brace_open + 1U, brace_close - brace_open - 1U);
      val_pos = brace_close + 1U;
    } else {
      const std::size_t sp = line.find_first_of(" \t");
      if (sp == std::string::npos) {
        continue;
      }
      name = line.substr(0, sp);
      val_pos = sp;
    }

    while (val_pos < line.size() && (line[val_pos] == ' ' || line[val_pos] == '\t')) {
      ++val_pos;
    }
    if (val_pos >= line.size()) {
      continue;
    }
    const std::size_t val_end = line.find_first_of(" \t", val_pos);
    const std::string val_str =
        (val_end == std::string::npos) ? line.substr(val_pos)
                                       : line.substr(val_pos, val_end - val_pos);

    if (name == "muon_daq_state_info") {
      out.state_info = ParseOpenMetricsLabels(labels_raw);
    }

    // Parse numeric value as integer when exact, otherwise double.
    char* end_u = nullptr;
    errno = 0;
    const unsigned long long uval = std::strtoull(val_str.c_str(), &end_u, 10);
    if (errno == 0 && !val_str.empty() && val_str[0] != '-' && end_u != nullptr &&
        *end_u == '\0') {
      out.metrics[name] = static_cast<std::uint64_t>(uval);
    } else {
      char* end_d = nullptr;
      errno = 0;
      const double dval = std::strtod(val_str.c_str(), &end_d);
      if (errno == 0 && end_d != nullptr && *end_d == '\0' && std::isfinite(dval)) {
        out.metrics[name] = dval;
      }
    }
  }
  return out;
}

int HandleMetrics(const GlobalOptions& opts, const std::vector<std::string>& args) {
  bool summary = false;
  for (const auto& arg : args) {
    if (arg == "--summary") {
      summary = true;
    } else {
      std::cerr << "error: unknown option '" << arg << "' for command 'metrics'\n";
      return kExitUsageOrTransport;
    }
  }

  const HttpClient client = MakeClient(opts);
  const HttpResponse resp = client.Request("GET", "/metrics");
  const int rc = CheckHttpResponse(resp, opts.json_output);
  if (rc != kExitOk) {
    return rc;
  }

  if (!summary && !opts.json_output) {
    std::cout << resp.body;
    if (!resp.body.empty() && resp.body.back() != '\n') {
      std::cout << "\n";
    }
    return kExitOk;
  }

  const ParsedOpenMetrics parsed = ParseOpenMetricsText(resp.body);
  if (opts.json_output) {
    nlohmann::json out = {
        {"state_info", nlohmann::json::object()},
        {"metrics", nlohmann::json::object()},
    };
    for (const auto& kv : parsed.state_info) {
      out["state_info"][kv.first] = kv.second;
    }
    for (const auto& kv : parsed.metrics) {
      out["metrics"][kv.first] = kv.second;
    }
    auto copy_alias = [&](const char* metric_key, const char* short_key) {
      const auto it = parsed.metrics.find(metric_key);
      if (it != parsed.metrics.end()) {
        out[short_key] = it->second;
      }
    };
    copy_alias("muon_daq_valid_frames_total", "valid_frames");
    copy_alias("muon_daq_dropped_frames_total", "dropped_frames");
    copy_alias("muon_daq_crc_errors_total", "crc_errors");
    copy_alias("muon_daq_slab_active_slots", "slab_active_slots");
    copy_alias("muon_daq_tap_published_chunks_total", "tap_published_chunks");
    std::cout << out.dump() << "\n";
    return kExitOk;
  }

  std::cout << "DAQ Metrics Summary\n";
  if (!parsed.state_info.empty()) {
    std::cout << "  state_info      :";
    for (const auto& kv : parsed.state_info) {
      std::cout << " " << kv.first << "=" << kv.second;
    }
    std::cout << "\n";
  }
  for (const auto& kv : parsed.metrics) {
    if (kv.first == "muon_daq_state_info") {
      continue;
    }
    std::cout << "  " << std::left << std::setw(36) << kv.first << ": " << kv.second.dump()
              << "\n";
  }
  return kExitOk;
}

int HandleWatch(const GlobalOptions& opts, const std::vector<std::string>& args) {
  std::size_t max_events = 0;
  int stream_timeout_ms = 0;
  std::string sse_path = "/api/v1/daq/events/status";

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg(args[i]);
    std::string val;
    if (MatchesFlag(arg, "--count")) {
      if (!TakeFlagValue(args, i, "--count", val)) return kExitUsageOrTransport;
      std::uint64_t n = 0;
      if (!ParseUint64(val, n)) {
        std::cerr << "error: invalid --count '" << val << "'\n";
        return kExitUsageOrTransport;
      }
      max_events = static_cast<std::size_t>(n);
    } else if (MatchesFlag(arg, "--timeout-s") || MatchesFlag(arg, "--timeout")) {
      const std::string_view flag = MatchesFlag(arg, "--timeout-s")
                                        ? std::string_view("--timeout-s")
                                        : std::string_view("--timeout");
      if (!TakeFlagValue(args, i, flag, val)) return kExitUsageOrTransport;
      char* endptr = nullptr;
      errno = 0;
      const double secs = std::strtod(val.c_str(), &endptr);
      if (errno != 0 || val.empty() || endptr == nullptr || *endptr != '\0' || !std::isfinite(secs) ||
          secs < 0.0 || secs > 86400.0) {
        std::cerr << "error: invalid " << flag << " '" << val << "'\n";
        return kExitUsageOrTransport;
      }
      stream_timeout_ms = static_cast<int>(std::llround(secs * 1000.0));
    } else if (MatchesFlag(arg, "--path")) {
      if (!TakeFlagValue(args, i, "--path", val)) return kExitUsageOrTransport;
      sse_path = val;
    } else {
      std::cerr << "error: unknown option '" << arg << "' for command 'watch'\n";
      return kExitUsageOrTransport;
    }
  }

  g_stop_signal = 0;
  InstallSignalHandlers();

  const HttpClient client = MakeClient(opts);
  const SseResult res = client.StreamSse(
      sse_path,
      [&](const SseEvent& ev) -> bool {
        if (opts.json_output) {
          // Emit compact JSONL CloudEvent line.
          try {
            const auto parsed = nlohmann::json::parse(ev.data);
            std::cout << parsed.dump() << std::endl;
          } catch (...) {
            nlohmann::json raw = {
                {"event", ev.event},
                {"id", ev.id},
                {"data", ev.data},
            };
            std::cout << raw.dump() << std::endl;
          }
          return true;
        }

        try {
          const auto ce = nlohmann::json::parse(ev.data);
          const std::string ts = ce.value("time", "");
          const std::string type = ce.value("type", ev.event);
          const std::uint64_t seq = ce.value("muonseqno", 0ULL);
          std::cout << "[" << ts << "] #" << seq << " " << type;
          if (ce.contains("data") && ce["data"].is_object()) {
            const auto& d = ce["data"];
            std::cout << " state=" << d.value("state", "?")
                      << " health=" << d.value("health", "?")
                      << " link=" << d.value("link_state", "?")
                      << " storage=" << d.value("storage_state", "?");
            if (d.contains("continuity") && d["continuity"].is_object()) {
              const auto& c = d["continuity"];
              std::cout << " frames=" << c.value("valid_frames", 0ULL)
                        << " drops=" << c.value("dropped_frames", 0ULL)
                        << " crc_err=" << c.value("crc_errors", 0ULL);
            }
          }
          std::cout << std::endl;
        } catch (...) {
          std::cout << "[" << ev.event << "] " << ev.data << std::endl;
        }
        return true;
      },
      stream_timeout_ms,
      max_events,
      &g_stop_signal);

  if (!res.transport_error.empty()) {
    std::cerr << "error: transport failure: " << res.transport_error << "\n";
    return kExitUsageOrTransport;
  }
  if (res.status_code != 0 && (res.status_code < 200 || res.status_code >= 300)) {
    PrintHttpProblem(res.status_code, res.error_body, opts.json_output);
    return kExitHttpError;
  }
  if (res.stopped_by_signal || res.reached_max_events || res.stopped_by_callback) {
    return kExitOk;
  }
  if (res.timed_out) {
    if (max_events > 0U && res.events_received < max_events) {
      std::cerr << "error: watch timed out after receiving " << res.events_received << "/"
                << max_events << " events\n";
      return kExitUsageOrTransport;
    }
    return kExitOk;
  }
  if (res.eof) {
    if (max_events > 0U && res.events_received < max_events) {
      std::cerr << "error: SSE stream closed after " << res.events_received << "/" << max_events
                << " events\n";
      return kExitUsageOrTransport;
    }
    return kExitOk;
  }
  return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);

  GlobalOptions global{};
  global.endpoint = DefaultEndpoint();

  std::vector<std::string> raw_args;
  raw_args.reserve(static_cast<std::size_t>(std::max(0, argc - 1)));
  for (int i = 1; i < argc; ++i) {
    raw_args.emplace_back(argv[i]);
  }

  // Extract global options regardless of whether they appear before or after the subcommand.
  std::string subcommand;
  std::vector<std::string> sub_args;
  for (std::size_t i = 0; i < raw_args.size(); ++i) {
    const std::string_view arg(raw_args[i]);
    if (arg == "-h" || arg == "--help") {
      PrintUsage(std::cout, argv[0]);
      return kExitOk;
    }
    if (arg == "--json") {
      global.json_output = true;
      continue;
    }
    std::string val;
    if (MatchesFlag(arg, "--endpoint")) {
      if (!TakeFlagValue(raw_args, i, "--endpoint", val)) {
        return kExitUsageOrTransport;
      }
      global.endpoint = val;
      continue;
    }
    if (MatchesFlag(arg, "--timeout-ms")) {
      if (!TakeFlagValue(raw_args, i, "--timeout-ms", val)) {
        return kExitUsageOrTransport;
      }
      if (!ParsePositiveInt(val, global.timeout_ms)) {
        std::cerr << "error: invalid --timeout-ms '" << val << "'\n";
        return kExitUsageOrTransport;
      }
      continue;
    }
    if (MatchesFlag(arg, "--lease-id")) {
      if (!TakeFlagValue(raw_args, i, "--lease-id", val)) {
        return kExitUsageOrTransport;
      }
      global.lease_id = val;
      continue;
    }

    if (subcommand.empty() && !arg.empty() && arg[0] != '-') {
      subcommand = std::string(arg);
    } else {
      sub_args.push_back(raw_args[i]);
    }
  }

  if (subcommand.empty()) {
    std::cerr << "error: missing command\n\n";
    PrintUsage(std::cerr, argv[0]);
    return kExitUsageOrTransport;
  }

  ParsedEndpoint ep_check{};
  std::string ep_err;
  if (!ParseHttpEndpoint(global.endpoint, ep_check, ep_err)) {
    std::cerr << "error: " << ep_err << "\n";
    return kExitUsageOrTransport;
  }

  if (subcommand == "status") {
    return HandleStatus(global, sub_args);
  }
  if (subcommand == "connect") {
    return HandleLifecycleCommand(global, "connect", "connect_req", sub_args);
  }
  if (subcommand == "disconnect") {
    return HandleLifecycleCommand(global, "disconnect", "disconnect_req", sub_args);
  }
  if (subcommand == "configure") {
    return HandleLifecycleCommand(global, "configure", "config_req", sub_args);
  }
  if (subcommand == "start") {
    return HandleLifecycleCommand(global, "start", "start_req", sub_args);
  }
  if (subcommand == "stop") {
    return HandleLifecycleCommand(global, "stop", "stop_req", sub_args);
  }
  if (subcommand == "abort") {
    return HandleLifecycleCommand(global, "abort", "abort_req", sub_args);
  }
  if (subcommand == "reset") {
    return HandleLifecycleCommand(global, "reset", "reset_req", sub_args);
  }
  if (subcommand == "lease") {
    return HandleLease(global, sub_args);
  }
  if (subcommand == "runs") {
    return HandleRuns(global, sub_args);
  }
  if (subcommand == "metrics") {
    return HandleMetrics(global, sub_args);
  }
  if (subcommand == "watch") {
    return HandleWatch(global, sub_args);
  }

  std::cerr << "error: unknown command '" << subcommand << "'\n\n";
  PrintUsage(std::cerr, argv[0]);
  return kExitUsageOrTransport;
}
