#include "muon/conditions/v3/inspector_editor.hh"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>
#include <nlohmann/json.hpp>
#include <toml.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

namespace muon::conditions::v3 {
namespace {

constexpr std::string_view kCondUriPrefix = "https://muon.local/contracts/system/conditions/";
std::atomic<std::uint64_t> g_id_counter{0U};

std::int64_t NowUtcNs() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::string MakeUniqueId(std::string_view prefix) {
  std::random_device rd;
  const std::uint64_t r1 = (static_cast<std::uint64_t>(rd()) << 32U) ^ rd();
  const std::uint64_t seq = g_id_counter.fetch_add(1U, std::memory_order_relaxed);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%016llx%08llx",
                static_cast<unsigned long long>(r1),
                static_cast<unsigned long long>(seq & 0xFFFFFFFFULL));
  return std::string(prefix) + buf;
}

bool IsValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64U) {
    return false;
  }
  for (char c : s) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) {
      return false;
    }
  }
  return true;
}

// Howard Hinnant's civil-to-days algorithm (Gregorian proleptic calendar, UTC).
std::int64_t DaysFromCivil(std::int64_t y, unsigned m, unsigned d) noexcept {
  y -= (m <= 2U) ? 1 : 0;
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153U * (m + (m > 2U ? static_cast<unsigned>(-3) : 9U)) + 2U) / 5U + d - 1U;
  const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
  return era * 146097LL + static_cast<std::int64_t>(doe) - 719468LL;
}

void CivilFromDays(std::int64_t z, std::int64_t& y_out, unsigned& m_out, unsigned& d_out) noexcept {
  z += 719468LL;
  const std::int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
  const unsigned doe = static_cast<unsigned>(z - era * 146097LL);
  const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
  std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400LL;
  const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
  const unsigned mp = (5U * doy + 2U) / 153U;
  const unsigned d = doy - (153U * mp + 2U) / 5U + 1U;
  const unsigned m = mp + (mp < 10U ? 3U : static_cast<unsigned>(-9));
  y += (m <= 2U) ? 1 : 0;
  y_out = y;
  m_out = m;
  d_out = d;
}

bool ParseRfc3339UtcZNs(std::string_view text, std::int64_t& utc_ns_out, std::string& error_out) {
  if (text.size() < 20U || text.back() != 'Z') {
    error_out = "timestamp must be RFC 3339 trailing 'Z': '" + std::string(text) + "'";
    return false;
  }
  if (text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':') {
    error_out = "malformed RFC 3339 UTC timestamp: '" + std::string(text) + "'";
    return false;
  }
  auto parse_digits = [&](std::size_t pos, std::size_t len, unsigned& out) -> bool {
    unsigned val = 0U;
    for (std::size_t i = 0; i < len; ++i) {
      const char ch = text[pos + i];
      if (ch < '0' || ch > '9') {
        return false;
      }
      val = val * 10U + static_cast<unsigned>(ch - '0');
    }
    out = val;
    return true;
  };

  unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  if (!parse_digits(0, 4, year) || !parse_digits(5, 2, month) || !parse_digits(8, 2, day) ||
      !parse_digits(11, 2, hour) || !parse_digits(14, 2, minute) || !parse_digits(17, 2, second)) {
    error_out = "non-numeric date/time component in '" + std::string(text) + "'";
    return false;
  }
  if (month < 1U || month > 12U || day < 1U || day > 31U || hour > 23U || minute > 59U ||
      second > 59U) {
    error_out = "out-of-range date/time component in '" + std::string(text) + "'";
    return false;
  }

  std::int64_t subsec_ns = 0;
  if (text.size() > 20U) {
    if (text[19] != '.' || text.size() < 22U || text.size() > 30U) {
      error_out = "invalid fractional seconds in '" + std::string(text) + "'";
      return false;
    }
    std::int64_t scale = 100'000'000LL;
    for (std::size_t i = 20U; i + 1U < text.size(); ++i) {
      const char ch = text[i];
      if (ch < '0' || ch > '9') {
        error_out = "non-numeric fractional seconds in '" + std::string(text) + "'";
        return false;
      }
      subsec_ns += static_cast<std::int64_t>(ch - '0') * scale;
      scale /= 10LL;
    }
  }

  const std::int64_t days = DaysFromCivil(static_cast<std::int64_t>(year), month, day);
  if (days < 0) {
    error_out = "pre-1970 timestamp unsupported for validity window: '" + std::string(text) + "'";
    return false;
  }
  const std::int64_t secs =
      days * 86400LL + static_cast<std::int64_t>(hour) * 3600LL +
      static_cast<std::int64_t>(minute) * 60LL + static_cast<std::int64_t>(second);
  utc_ns_out = secs * 1'000'000'000LL + subsec_ns;
  return true;
}

bool ParseValidToSpec(std::string_view text,
                      std::optional<std::int64_t>& out,
                      std::string& error_out) {
  if (text.empty() || text == "inf") {
    out = std::nullopt;
    return true;
  }
  std::int64_t ns = 0;
  if (!ParseRfc3339UtcZNs(text, ns, error_out)) {
    return false;
  }
  out = ns;
  return true;
}

std::string FormatUtcNs(std::int64_t utc_ns) {
  if (utc_ns <= 0) {
    return "1970-01-01T00:00:00Z";
  }
  const std::int64_t total_sec = utc_ns / 1'000'000'000LL;
  const std::int64_t sub_ns = utc_ns % 1'000'000'000LL;
  const std::int64_t days = total_sec / 86400LL;
  const std::int64_t rem = total_sec % 86400LL;
  std::int64_t y = 1970;
  unsigned m = 1, d = 1;
  CivilFromDays(days, y, m, d);
  const unsigned hh = static_cast<unsigned>(rem / 3600LL);
  const unsigned mm = static_cast<unsigned>((rem % 3600LL) / 60LL);
  const unsigned ss = static_cast<unsigned>(rem % 60LL);
  char buf[48];
  if (sub_ns == 0) {
    std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02uT%02u:%02u:%02uZ",
                  static_cast<long long>(y), m, d, hh, mm, ss);
  } else {
    std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02uT%02u:%02u:%02u.%09lldZ",
                  static_cast<long long>(y), m, d, hh, mm, ss,
                  static_cast<long long>(sub_ns));
  }
  return std::string(buf);
}

bool TomlNodeToJsoncons(const toml::node& node, jsoncons::ojson& out, std::string& error_out) {
  if (node.is_table()) {
    jsoncons::ojson obj(jsoncons::json_object_arg);
    for (const auto& [k, v] : *node.as_table()) {
      jsoncons::ojson child;
      if (!TomlNodeToJsoncons(v, child, error_out)) {
        return false;
      }
      obj.insert_or_assign(std::string(k.str()), std::move(child));
    }
    out = std::move(obj);
    return true;
  }
  if (node.is_array()) {
    jsoncons::ojson arr(jsoncons::json_array_arg);
    for (const auto& elem : *node.as_array()) {
      jsoncons::ojson child;
      if (!TomlNodeToJsoncons(elem, child, error_out)) {
        return false;
      }
      arr.push_back(std::move(child));
    }
    out = std::move(arr);
    return true;
  }
  if (node.is_string()) {
    out = jsoncons::ojson(node.as_string()->get());
    return true;
  }
  if (node.is_integer()) {
    const std::int64_t val = node.as_integer()->get();
    constexpr std::int64_t kMaxSafe = 9007199254740991LL;
    if (val < -kMaxSafe || val > kMaxSafe) {
      error_out = "integer exceeds IEEE-754 safe range";
      return false;
    }
    out = jsoncons::ojson(val);
    return true;
  }
  if (node.is_floating_point()) {
    const double val = node.as_floating_point()->get();
    if (!std::isfinite(val)) {
      error_out = "non-finite floating point value in TOML";
      return false;
    }
    out = jsoncons::ojson(val);
    return true;
  }
  if (node.is_boolean()) {
    out = jsoncons::ojson(node.as_boolean()->get());
    return true;
  }
  error_out = "unsupported TOML node type";
  return false;
}

bool ValidateAgainstEmbeddedSchema(std::string_view rel_schema_path,
                                   const jsoncons::ojson& instance,
                                   std::string& error_out) {
  const auto schema_sv = LookupEmbeddedSchema(rel_schema_path);
  if (!schema_sv.has_value()) {
    error_out = "missing embedded schema: " + std::string(rel_schema_path);
    return false;
  }
  try {
    jsoncons::ojson root_schema = jsoncons::ojson::parse(*schema_sv);
    const std::string retrieval_uri = std::string(kCondUriPrefix) + std::string(rel_schema_path);
    auto resolver = [](const jsoncons::uri& uri) -> jsoncons::ojson {
      const std::string uri_str = uri.base().string();
      if (uri_str.rfind(kCondUriPrefix.data(), 0, kCondUriPrefix.size()) != 0) {
        throw jsoncons::jsonschema::schema_error("rejected external schema URI: " + uri_str);
      }
      const std::string rel = uri_str.substr(kCondUriPrefix.size());
      const auto ref_sv = LookupEmbeddedSchema(rel);
      if (!ref_sv.has_value()) {
        throw jsoncons::jsonschema::schema_error("missing embedded $ref schema: " + rel);
      }
      return jsoncons::ojson::parse(*ref_sv);
    };
    jsoncons::jsonschema::evaluation_options opts;
    opts.default_version(jsoncons::jsonschema::schema_version::draft202012());
    auto compiled =
        jsoncons::jsonschema::make_json_schema(std::move(root_schema), retrieval_uri, resolver, opts);
    std::vector<std::string> violations;
    compiled.validate(instance,
                      [&](const jsoncons::jsonschema::validation_message& msg)
                          -> jsoncons::jsonschema::walk_state {
                        std::string loc = msg.instance_location().string();
                        if (loc.empty()) {
                          loc = "/";
                        }
                        violations.push_back(loc + ": " + msg.message());
                        if (violations.size() >= 16U) {
                          return jsoncons::jsonschema::walk_state::abort;
                        }
                        return jsoncons::jsonschema::walk_state::advance;
                      });
    if (!violations.empty()) {
      std::ostringstream oss;
      for (std::size_t i = 0; i < violations.size(); ++i) {
        if (i > 0U) {
          oss << "; ";
        }
        oss << violations[i];
      }
      error_out = oss.str();
      return false;
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("schema validation error: ") + ex.what();
    return false;
  }
}

bool WriteTextFile(const std::string& path, std::string_view content, std::string& error_out) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    error_out = "failed to open file for write: " + path;
    return false;
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  if (!ofs.good()) {
    error_out = "failed writing file: " + path;
    return false;
  }
  return true;
}

bool EnsureOverlayTimelineCoW(SqliteConditionsStoreV3& target_store,
                              const IConditionsStore* copy_source,
                              std::string_view condition_type,
                              std::string_view timeline,
                              std::string_view copy_from_timeline,
                              std::int64_t now_ns,
                              std::string& error_out,
                              bool error_if_exists = false) {
  if (timeline == kTimelineOnline || timeline == kTimelineStaged) {
    error_out = "cannot branch or target reserved timeline '" + std::string(timeline) + "'";
    return false;
  }
  if (copy_from_timeline == kTimelineStaged) {
    error_out = "cannot branch from reserved staging timeline 'staged'";
    return false;
  }
  if (!copy_from_timeline.empty() && copy_from_timeline != kTimelineOnline) {
    if (copy_source == nullptr) {
      error_out = "branching from '" + std::string(copy_from_timeline) +
                  "' requires an open copy_source store";
      return false;
    }
    std::vector<TimelineRecord> src_tls;
    if (!copy_source->ListTimelines(condition_type, src_tls, error_out)) {
      return false;
    }
    const TimelineRecord* found_src = nullptr;
    for (const auto& t : src_tls) {
      if (t.timeline == copy_from_timeline) {
        found_src = &t;
        break;
      }
    }
    if (found_src == nullptr) {
      error_out = "unknown copy_from_timeline '" + std::string(copy_from_timeline) +
                  "' for condition_type '" + std::string(condition_type) + "'";
      return false;
    }
    if (found_src->timeline_policy == "staged_candidate") {
      error_out = "cannot branch from staging timeline '" + std::string(copy_from_timeline) + "'";
      return false;
    }
    if (found_src->timeline != kTimelineReconciled &&
        (found_src->timeline_policy == "overlay_bounded" ||
         found_src->parent_timeline.has_value())) {
      error_out = "1-hop CoW rule forbids branching from overlay timeline '" +
                  std::string(copy_from_timeline) + "'";
      return false;
    }
  }
  bool already_exists = false;
  {
    std::vector<TimelineRecord> dst_tls;
    std::string lerr;
    if (target_store.ListTimelines(condition_type, dst_tls, lerr)) {
      for (const auto& t : dst_tls) {
        if (t.timeline == timeline) {
          already_exists = true;
          break;
        }
      }
    }
  }
  if (error_if_exists && already_exists) {
    error_out = "timeline already exists: " + std::string(timeline);
    return false;
  }

  TimelineRecord online_tl{};
  online_tl.condition_type = std::string(condition_type);
  online_tl.timeline = kTimelineOnline;
  online_tl.parent_timeline = std::nullopt;
  online_tl.timeline_policy = "since_stream";
  online_tl.created_utc_ns = now_ns;
  if (!target_store.EnsureTimeline(online_tl, error_out)) {
    return false;
  }

  TimelineRecord rec{};
  rec.condition_type = std::string(condition_type);
  rec.timeline = std::string(timeline);
  rec.parent_timeline = std::string(kTimelineOnline);
  rec.timeline_policy = "overlay_bounded";
  rec.created_utc_ns = now_ns;
  if (!target_store.EnsureTimeline(rec, error_out)) {
    return false;
  }

  if (!already_exists && copy_source != nullptr && !copy_from_timeline.empty() &&
      copy_from_timeline != kTimelineOnline) {
    std::vector<EffectiveWindow> src_windows;
    std::string lerr;
    if (copy_source->ListWindowsInRange(condition_type, copy_from_timeline, 0,
                                        kOpenEndedValidToNs, nullptr, src_windows, lerr)) {
      std::stable_sort(src_windows.begin(), src_windows.end(),
                       [](const EffectiveWindow& a, const EffectiveWindow& b) {
                         return std::tie(a.logical_seq, a.origin_db_uuid, a.origin_seq,
                                         a.raw_valid_from_ns) <
                                std::tie(b.logical_seq, b.origin_db_uuid, b.origin_seq,
                                         b.raw_valid_from_ns);
                       });
      for (const auto& w : src_windows) {
        WindowInsertSpec ins{};
        ins.condition_type = std::string(condition_type);
        ins.timeline = std::string(timeline);
        ins.valid_from_ns = w.raw_valid_from_ns;
        ins.valid_to_ns = w.raw_valid_to_ns;
        ins.is_epoch_promotion = w.is_epoch_promotion;
        ins.is_revert_to_parent = w.payload_sha256.empty();
        ins.epoch_id = w.epoch_id;
        if (!ins.is_revert_to_parent) {
          ConditionDocument doc;
          if (!copy_source->LoadDocument(w.payload_sha256, w.calibration_json, doc, error_out)) {
            return false;
          }
          std::string sha;
          const PayloadFormat fmt = (doc.repr_kind() == ConditionReprKind::kArrowTable)
                                        ? PayloadFormat::kArrowZst
                                        : PayloadFormat::kJsonZst;
          if (!target_store.PutPayload(doc, fmt, now_ns, sha, error_out)) {
            return false;
          }
          ins.payload_sha256 = sha;
        }
        ins.clock_quality = ClockQuality::kOfflineAuthored;
        ins.committed_utc_ns = now_ns;
        ins.source_run_id = w.source_run_id;
        ins.campaign_id = w.campaign_id;
        ins.author = w.author;
        ins.calibration_json = w.calibration_json;
        std::uint64_t oseq = 0U;
        std::uint64_t lseq = 0U;
        if (!target_store.InsertWindow(ins, oseq, lseq, error_out)) {
          return false;
        }
      }
    }
  }
  return true;
}

bool ValidateAndCompileDocument(const ConditionDocument& doc,
                                std::string& sha256_out,
                                std::string& error_out) {
  if (!ValidateDocumentAgainstEmbeddedSchema(doc, error_out)) {
    return false;
  }
  const auto codec = ConditionTypeRegistry::Instance().FindCodec(doc.condition_type());
  if (codec == nullptr) {
    error_out = "unregistered condition_type '" + doc.condition_type() + "'";
    return false;
  }
  if (!codec->Validate(doc, error_out)) {
    return false;
  }
  CompiledPayloadPtr compiled;
  if (!codec->Compile(doc, compiled, error_out)) {
    return false;
  }
  return doc.ComputeParamsCanonicalSha256(sha256_out, error_out);
}

bool RegisterAllKnownTypes(SqliteConditionsStoreV3& store,
                           std::int64_t now_ns,
                           std::string& error_out) {
  const auto types = ConditionTypeRegistry::Instance().ListTypes();
  for (const auto& t : types) {
    std::string schema_json = t.schema_json;
    if (schema_json.empty()) {
      const std::string rel = "v1/" + t.condition_type + ".v1.schema.json";
      if (const auto sv = LookupEmbeddedSchema(rel)) {
        schema_json = std::string(*sv);
      } else {
        schema_json = "{}";
      }
    }
    if (!store.EnsureTypeRegistered(t, schema_json, now_ns, error_out)) {
      return false;
    }
    TimelineRecord tl_online{};
    tl_online.condition_type = t.condition_type;
    tl_online.timeline = kTimelineOnline;
    tl_online.parent_timeline = std::nullopt;
    tl_online.timeline_policy = "since_stream";
    tl_online.created_utc_ns = now_ns;
    if (!store.EnsureTimeline(tl_online, error_out)) {
      return false;
    }
    TimelineRecord tl_rec{};
    tl_rec.condition_type = t.condition_type;
    tl_rec.timeline = kTimelineReconciled;
    tl_rec.parent_timeline = std::string(kTimelineOnline);
    tl_rec.timeline_policy = "overlay_bounded";
    tl_rec.created_utc_ns = now_ns;
    if (!store.EnsureTimeline(tl_rec, error_out)) {
      return false;
    }
    TimelineRecord tl_staged{};
    tl_staged.condition_type = t.condition_type;
    tl_staged.timeline = kTimelineStaged;
    tl_staged.parent_timeline = std::nullopt;
    tl_staged.timeline_policy = "staged_candidate";
    tl_staged.created_utc_ns = now_ns;
    if (!store.EnsureTimeline(tl_staged, error_out)) {
      return false;
    }
  }
  return true;
}

struct NominalGasSeedSpec {
  std::vector<double> chamber_mesh_hv_v{};
  double drift_hv_v{980.0};
  double box_temp_c{20.0};
  double ambient_baro_kpa{101.325};
  double effective_flow_in_sccm{15.0};
  double effective_flow_out_sccm{15.0};
};

NominalGasSeedSpec DeriveNominalGasSeedSpec(const std::vector<ConditionDocument>& docs,
                                            std::size_t chamber_count) {
  constexpr double kDefaultNominalMeshHvV = 880.0;
  constexpr double kDefaultDriftOffsetV = 100.0;
  NominalGasSeedSpec spec{};
  const std::size_t n = std::max<std::size_t>(1U, chamber_count);
  spec.chamber_mesh_hv_v.assign(n, kDefaultNominalMeshHvV);

  const ConditionDocument* resp_doc = nullptr;
  for (const auto& d : docs) {
    if (d.condition_type() == PlanarChamberResponse::kTypeId) {
      resp_doc = &d;
      break;
    }
  }
  if (resp_doc != nullptr) {
    const auto resp_codec =
        ConditionTypeRegistry::Instance().FindCodec(PlanarChamberResponse::kTypeId);
    CompiledPayloadPtr resp_ptr;
    std::string ignored_err;
    if (resp_codec != nullptr && resp_codec->Compile(*resp_doc, resp_ptr, ignored_err) &&
        resp_ptr != nullptr) {
      const auto* resp = static_cast<const PlanarChamberResponse*>(resp_ptr.get());
      if (std::isfinite(resp->gas_gain_model.ref_temp_c)) {
        spec.box_temp_c = resp->gas_gain_model.ref_temp_c;
      }
      if (std::isfinite(resp->gas_gain_model.ref_abs_pressure_kpa) &&
          resp->gas_gain_model.ref_abs_pressure_kpa > 0.0) {
        spec.ambient_baro_kpa = resp->gas_gain_model.ref_abs_pressure_kpa;
      }
      if (!resp->chambers.empty()) {
        const std::size_t count = std::max<std::size_t>(n, resp->chambers.size());
        spec.chamber_mesh_hv_v.assign(count, kDefaultNominalMeshHvV);
        for (std::size_t i = 0U; i < resp->chambers.size(); ++i) {
          const double v_ref = resp->chambers[i].ref_mesh_hv_v;
          if (std::isfinite(v_ref) && v_ref > 0.0) {
            spec.chamber_mesh_hv_v[i] = v_ref;
          }
        }
      }
    }
  }

  double max_mesh_hv = kDefaultNominalMeshHvV;
  for (double v : spec.chamber_mesh_hv_v) {
    if (std::isfinite(v) && v > max_mesh_hv) {
      max_mesh_hv = v;
    }
  }
  spec.drift_hv_v = max_mesh_hv + kDefaultDriftOffsetV;
  return spec;
}

bool BuildNominalSeedDoc(std::string_view condition_type,
                         const ConditionMeta& meta,
                         std::string_view station_id,
                         const NominalGasSeedSpec& gas_spec,
                         ConditionDocument& out,
                         std::string& error_out) {
  nlohmann::json params = nlohmann::json::object();
  if (condition_type == StationImuMount::kTypeId) {
    params = {
        {"parent_frame_id", "inclinometer_body"},
        {"child_frame_id", "detector_local"},
        {"q_xyzw", {0.0, 0.0, 0.0, 1.0}},
        {"t_mm", {0.0, 0.0, 0.0}},
    };
  } else if (condition_type == StationAttitude::kTypeId) {
    params = {
        {"parent_frame_id", "local_level"},
        {"child_frame_id", "inclinometer_body"},
        {"q_xyzw", {0.0, 0.0, 0.0, 1.0}},
        {"cov_rp_rad2", {1e-6, 0.0, 1e-6}},
        {"sensor_temp_c", 20.0},
        {"tilt_shifted", false},
    };
  } else if (condition_type == StationExtrinsics::kTypeId) {
    params = {
        {"parent_frame_id", "site_metric"},
        {"child_frame_id", "detector_local"},
        {"site_origin_id", station_id.empty() ? std::string("station_origin") : std::string(station_id)},
        {"position_source", "commissioned_default"},
        {"t_m", {0.0, 0.0, 0.0}},
        {"q_xyzw", {0.0, 0.0, 0.0, 1.0}},
        {"cov_6x6", std::vector<double>(36U, 0.0)},
    };
  } else if (condition_type == StationContext::kTypeId) {
    params = {
        {"noise_level", "quiet"},
        {"motion_state", "stationary"},
        {"regime_label", "nominal"},
        {"origin_tier", "commissioned_default"},
    };
  } else if (condition_type == GasOperatingState::kTypeId) {
    const std::size_t n = std::max<std::size_t>(1U, gas_spec.chamber_mesh_hv_v.size());
    std::vector<double> mesh_hv = gas_spec.chamber_mesh_hv_v;
    if (mesh_hv.empty()) {
      mesh_hv.assign(n, 880.0);
    }
    params = {
        {"box_temp_c", gas_spec.box_temp_c},
        {"box_humidity_rh", 30.0},
        {"ambient_baro_kpa", gas_spec.ambient_baro_kpa},
        {"box_gauge_kpa", 0.0},
        {"gas_mode", "continuous"},
        {"effective_flow_in_sccm", gas_spec.effective_flow_in_sccm},
        {"effective_flow_out_sccm", gas_spec.effective_flow_out_sccm},
        {"gas_protection_state", "normal"},
        {"chamber_mesh_hv_v", mesh_hv},
        {"chamber_mesh_current_na", std::vector<double>(mesh_hv.size(), 0.0)},
        {"drift_hv_v", gas_spec.drift_hv_v},
        {"hv_state", "on"},
    };
  } else {
    error_out = "unsupported nominal seed type: " + std::string(condition_type);
    return false;
  }

  const std::string schema_id = std::string(condition_type) + ".v1";
  return ConditionDocument::FromJsonTreeString(
      condition_type, schema_id, meta, std::nullopt, params.dump(), out, error_out);
}

bool ValidateChannelMapSubsetOfGeometry(const std::vector<ConditionDocument>& docs,
                                        std::size_t& chamber_count_out,
                                        std::string& error_out) {
  const ConditionDocument* geom_doc = nullptr;
  const ConditionDocument* cmap_doc = nullptr;
  for (const auto& d : docs) {
    if (d.condition_type() == PlanarGeometry::kTypeId) {
      geom_doc = &d;
    } else if (d.condition_type() == PlanarChannelMap::kTypeId) {
      cmap_doc = &d;
    }
  }
  if (geom_doc == nullptr) {
    error_out = "InitStore requires planar.geometry in package";
    return false;
  }
  if (cmap_doc == nullptr) {
    error_out = "InitStore requires planar.channel_map in package";
    return false;
  }

  const auto geom_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarGeometry::kTypeId);
  const auto cmap_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarChannelMap::kTypeId);
  if (geom_codec == nullptr || cmap_codec == nullptr) {
    error_out = "built-in planar codecs are not registered";
    return false;
  }

  CompiledPayloadPtr geom_ptr;
  CompiledPayloadPtr cmap_ptr;
  if (!geom_codec->Compile(*geom_doc, geom_ptr, error_out) ||
      !cmap_codec->Compile(*cmap_doc, cmap_ptr, error_out)) {
    return false;
  }
  const auto* geom = static_cast<const PlanarGeometry*>(geom_ptr.get());
  const auto* cmap = static_cast<const PlanarChannelMap*>(cmap_ptr.get());
  chamber_count_out = geom->chambers.size();

  for (const auto& e : cmap->entries) {
    if (e.adm >= cmap->adm_count || e.chip >= cmap->ChipsOnAdm(e.adm) ||
        e.ch >= cmap->channels_per_chip) {
      error_out = "InitStore: channel_map entry (adm=" + std::to_string(e.adm) +
                  ", chip=" + std::to_string(e.chip) + ", ch=" + std::to_string(e.ch) +
                  ") exceeds adm/chip bounds";
      return false;
    }
    if (!e.connected) {
      continue;
    }
    const auto* ch = geom->FindChamber(e.chamber);
    if (ch == nullptr) {
      error_out = "InitStore: channel_map references unknown chamber " + std::to_string(e.chamber);
      return false;
    }
    const auto* vw = ch->FindView(e.view);
    if (vw == nullptr) {
      error_out = "InitStore: channel_map references unknown view '" + e.view +
                  "' on chamber " + std::to_string(e.chamber);
      return false;
    }
    if (e.channel_idx < 0 || static_cast<std::uint32_t>(e.channel_idx) >= vw->n_channels) {
      error_out = "InitStore: channel_map channel_idx " + std::to_string(e.channel_idx) +
                  " out of range [0, " + std::to_string(vw->n_channels) + ") on chamber " +
                  std::to_string(e.chamber) + " view '" + e.view + "'";
      return false;
    }
  }
  return true;
}

struct LoadedPatchEdit {
  PatchEditOp op{};
  std::int64_t valid_from_ns{0};
  std::optional<std::int64_t> valid_to_ns{};
  bool is_put{false};
  ConditionDocument doc{};
  std::string payload_sha256{};
  std::string calib_json{"{}"};
};

bool IsSubpathConfined(const std::filesystem::path& base_dir,
                       const std::filesystem::path& rel_or_candidate,
                       std::filesystem::path& resolved_out,
                       std::string& error_out) {
  if (base_dir.empty()) {
    error_out = "confined payload_path requires non-empty patch_base_dir";
    return false;
  }
  if (rel_or_candidate.empty() || rel_or_candidate.is_absolute()) {
    error_out = "confined payload_path must be relative (rejected '" +
                rel_or_candidate.string() + "')";
    return false;
  }
  for (const auto& part : rel_or_candidate) {
    if (part == "..") {
      error_out = "confined payload_path forbids '..' traversal ('" +
                  rel_or_candidate.string() + "')";
      return false;
    }
  }
  std::error_code ec;
  const auto base_canon = std::filesystem::weakly_canonical(base_dir, ec);
  if (ec) {
    error_out = "failed resolving base_dir: " + ec.message();
    return false;
  }
  const auto target_canon =
      std::filesystem::weakly_canonical(base_dir / rel_or_candidate, ec);
  if (ec) {
    error_out = "failed resolving payload_path: " + ec.message();
    return false;
  }
  auto b_it = base_canon.begin();
  auto t_it = target_canon.begin();
  for (; b_it != base_canon.end(); ++b_it, ++t_it) {
    if (b_it->empty()) break;
    if (t_it == target_canon.end() || *b_it != *t_it) {
      error_out = "confined payload_path escapes patch_base_dir ('" +
                  rel_or_candidate.string() + "')";
      return false;
    }
  }
  resolved_out = target_canon;
  return true;
}

bool LoadAndValidatePatchEdits(const IConditionsStore& ref_store,
                               const ConditionsPatchSpec& patch,
                               const std::string& patch_base_dir,
                               bool check_epoch_deps,
                               bool confine_payload_paths_to_base_dir,
                               std::vector<LoadedPatchEdit>& edits_out,
                               PatchPlanReport& report_out,
                               std::string& error_out) {
  edits_out.clear();
  report_out = PatchPlanReport{};

  StationMetaRecord smeta{};
  if (ref_store.ReadStationMeta(smeta, error_out)) {
    if (!smeta.station_id.empty() && !patch.station_id.empty() &&
        smeta.station_id != patch.station_id) {
      report_out.errors.push_back("station_id mismatch: patch='" + patch.station_id +
                                  "' vs store='" + smeta.station_id + "'");
    }
  }

  for (const auto& tl : patch.timelines) {
    if (tl.name == kTimelineOnline || tl.name == kTimelineStaged) {
      report_out.errors.push_back("invalid timeline name '" + tl.name + "' (reserved)");
    }
    if (tl.parent_timeline != kTimelineOnline) {
      report_out.errors.push_back("1-hop rule requires parent_timeline = 'online' for '" +
                                  tl.name + "'");
    }
    if (tl.copy_from.has_value() && !tl.copy_from->empty() &&
        *tl.copy_from != kTimelineOnline) {
      if (*tl.copy_from == kTimelineStaged) {
        report_out.errors.push_back("cannot copy_from reserved staging timeline 'staged' for '" +
                                    tl.name + "'");
        continue;
      }
      std::vector<TimelineRecord> src_tls;
      std::string lerr;
      if (!ref_store.ListTimelines(tl.condition_type, src_tls, lerr)) {
        report_out.errors.push_back("failed listing timelines for '" + tl.condition_type +
                                    "': " + lerr);
        continue;
      }
      const TimelineRecord* found_src = nullptr;
      for (const auto& rec : src_tls) {
        if (rec.timeline == *tl.copy_from) {
          found_src = &rec;
          break;
        }
      }
      if (found_src == nullptr) {
        report_out.errors.push_back("unknown copy_from timeline '" + *tl.copy_from + "' for '" +
                                    tl.condition_type + "'");
      } else if (found_src->timeline_policy == "staged_candidate") {
        report_out.errors.push_back("cannot copy_from staging timeline '" + *tl.copy_from + "'");
      } else if (found_src->timeline != kTimelineReconciled &&
                 (found_src->timeline_policy == "overlay_bounded" ||
                  found_src->parent_timeline.has_value())) {
        report_out.errors.push_back("1-hop CoW rule forbids copy_from overlay timeline '" +
                                    *tl.copy_from + "'");
      }
    }
  }

  // Track newly staged payload SHAs per condition_type so downstream edits in the
  // same patch resolve against upstream edits regardless of edit ordering.
  std::map<std::string, std::string> patch_latest_sha;
  std::vector<LoadedPatchEdit> parsed_edits;
  parsed_edits.reserve(patch.edits.size());

  // Phase 1: Parse, validate, and compile all edits, pre-indexing put_window payload SHAs.
  for (const auto& ed : patch.edits) {
    if (ed.timeline == kTimelineOnline || ed.timeline == kTimelineStaged) {
      report_out.errors.push_back("edit cannot target reserved timeline '" + ed.timeline + "'");
      continue;
    }

    LoadedPatchEdit le{};
    le.op = ed;
    std::string terr;
    if (!ParseRfc3339UtcZNs(ed.valid_from_utc, le.valid_from_ns, terr)) {
      report_out.errors.push_back(terr);
      continue;
    }
    if (!ParseValidToSpec(ed.valid_to_utc, le.valid_to_ns, terr)) {
      report_out.errors.push_back(terr);
      continue;
    }
    if (le.valid_to_ns.has_value() && *le.valid_to_ns <= le.valid_from_ns) {
      report_out.errors.push_back("edit valid_to must be > valid_from");
      continue;
    }

    if (ed.op == "put_window") {
      le.is_put = true;
      std::filesystem::path p(ed.payload_path);
      if (confine_payload_paths_to_base_dir) {
        std::string cerr;
        if (!IsSubpathConfined(std::filesystem::path(patch_base_dir), p, p, cerr)) {
          report_out.errors.push_back(cerr);
          continue;
        }
      } else if (p.is_relative() && !patch_base_dir.empty()) {
        p = std::filesystem::path(patch_base_dir) / p;
      }
      std::string perr;
      if (!ParseConditionFile(p.string(), le.doc, perr)) {
        report_out.errors.push_back("failed parsing payload '" + p.string() + "': " + perr);
        continue;
      }
      if (le.doc.condition_type() != ed.condition_type) {
        report_out.errors.push_back("payload type '" + le.doc.condition_type() +
                                    "' does not match edit condition_type '" + ed.condition_type +
                                    "'");
        continue;
      }
      if (!ValidateAndCompileDocument(le.doc, le.payload_sha256, perr)) {
        report_out.errors.push_back("validation/compile failed for '" + p.string() + "': " + perr);
        continue;
      }
      if (!le.doc.ExportCalibrationJsonString(le.calib_json, perr)) {
        le.calib_json = "{}";
      }
      patch_latest_sha[ed.condition_type] = le.payload_sha256;
      parsed_edits.push_back(std::move(le));
    } else if (ed.op == "revert_range") {
      le.is_put = false;
      parsed_edits.push_back(std::move(le));
    } else {
      report_out.errors.push_back("unknown edit op '" + ed.op + "'");
    }
  }

  // Phase 2: Verify epoch_dependencies against the complete pre-indexed patch + ref_store
  // and compute planned diffs.
  for (auto& le : parsed_edits) {
    const auto& ed = le.op;
    if (!le.is_put) {
      edits_out.push_back(std::move(le));
      continue;
    }

    const auto codec = ConditionTypeRegistry::Instance().FindCodec(ed.condition_type);
    if (codec != nullptr && !codec->Traits().epoch_dependencies.empty()) {
      std::map<std::string, std::string> active_upstreams;
      for (const auto& dep : codec->Traits().epoch_dependencies) {
        const auto it_patch = patch_latest_sha.find(dep);
        if (it_patch != patch_latest_sha.end()) {
          active_upstreams[dep] = it_patch->second;
        } else {
          std::optional<EffectiveWindow> w;
          std::string rerr;
          if (ref_store.Resolve(dep, ed.timeline, false, le.valid_from_ns, w, rerr) &&
              w.has_value()) {
            active_upstreams[dep] = w->payload_sha256;
          } else if (ref_store.Resolve(dep, kTimelineReconciled, false, le.valid_from_ns, w,
                                       rerr) &&
                     w.has_value()) {
            active_upstreams[dep] = w->payload_sha256;
          } else if (ref_store.Resolve(dep, kTimelineOnline, false, le.valid_from_ns, w, rerr) &&
                     w.has_value()) {
            active_upstreams[dep] = w->payload_sha256;
          }
        }
      }
      if (le.doc.calibration().has_value() &&
          !le.doc.calibration()->inputs.upstream_conditions.empty()) {
        std::string derr;
        if (!ConditionTypeRegistry::Instance().CheckEpochDependencies(
                ed.condition_type, active_upstreams,
                le.doc.calibration()->inputs.upstream_conditions, derr)) {
          if (check_epoch_deps) {
            report_out.errors.push_back("epoch_dependencies mismatch for '" + ed.condition_type +
                                        "': " + derr);
            continue;
          } else {
            report_out.warnings.push_back("epoch_dependencies overridden (forced): " + derr);
          }
        }
      }
    }

    // Compute planned diff against existing base_store payload if available.
    if (codec != nullptr) {
      std::optional<EffectiveWindow> prev_w;
      std::string rerr;
      const bool found_prev =
          (ref_store.Resolve(ed.condition_type, ed.timeline, false, le.valid_from_ns, prev_w,
                             rerr) &&
           prev_w.has_value()) ||
          (ref_store.Resolve(ed.condition_type, kTimelineReconciled, false, le.valid_from_ns,
                             prev_w, rerr) &&
           prev_w.has_value()) ||
          (ref_store.Resolve(ed.condition_type, kTimelineOnline, false, le.valid_from_ns, prev_w,
                             rerr) &&
           prev_w.has_value());
      if (found_prev) {
        ConditionDocument prev_doc;
        if (ref_store.LoadDocument(prev_w->payload_sha256, prev_w->calibration_json, prev_doc,
                                   rerr)) {
          ConditionDiffResult diff_res;
          DiffQueryOpts dopts{};
          if (codec->DiffPayloads(prev_doc, le.doc, dopts, diff_res, rerr)) {
            report_out.planned_diffs.push_back(std::move(diff_res));
          }
        }
      }
    }

    edits_out.push_back(std::move(le));
  }

  report_out.valid = report_out.errors.empty();
  if (!report_out.valid) {
    std::ostringstream oss;
    for (std::size_t i = 0; i < report_out.errors.size(); ++i) {
      if (i > 0U) {
        oss << "; ";
      }
      oss << report_out.errors[i];
    }
    error_out = oss.str();
  }
  return report_out.valid;
}

ConditionSetRecord BuildConditionSetRecord(const IConditionsStore& store,
                                           const PatchConditionSetSpec& spec,
                                           const std::string& author,
                                           std::int64_t now_ns) {
  ConditionSetRecord cs{};
  cs.condition_set = spec.name;
  cs.locked = false;
  cs.description = spec.description;
  cs.created_utc_ns = now_ns;
  cs.author = author;

  // Inherit from base_set if it exists.
  ConditionSetRecord base_cs{};
  std::string err;
  if (!spec.base_set.empty() && store.GetConditionSet(spec.base_set, base_cs, err)) {
    cs.members = base_cs.members;
  } else {
    const std::string fallback_tl =
        (spec.base_set == kConditionSetLiveOnline) ? kTimelineOnline : kTimelineReconciled;
    std::vector<ConditionTypeTraits> types;
    if (store.ListRegisteredTypes(types, err)) {
      for (const auto& t : types) {
        cs.members[t.condition_type] = fallback_tl;
      }
    }
  }
  for (const auto& [ctype, tl] : spec.members) {
    cs.members[ctype] = tl;
  }
  return cs;
}

struct RevertedWindowKey {
  std::string condition_type{};
  std::string timeline{};
  std::int64_t valid_from_ns{0};
  std::optional<std::int64_t> valid_to_ns{};
};

bool QueryPromotionWindowsSqlite(const std::string& db_path,
                                 std::string_view promotion_id,
                                 std::vector<RevertedWindowKey>& out,
                                 std::string& error_out) {
  out.clear();
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
  if (rc != SQLITE_OK || db == nullptr) {
    error_out = std::string("sqlite3_open_v2 failed: ") + (db ? sqlite3_errmsg(db) : "oom");
    if (db) {
      sqlite3_close(db);
    }
    return false;
  }

  sqlite3_stmt* stmt = nullptr;
  const char* sql =
      "SELECT condition_type, timeline, valid_from_ns, valid_to_ns "
      "FROM cond_validity_windows "
      "WHERE promotion_id = ?1 AND is_revert_to_parent = 0 "
      "ORDER BY commit_seq ASC;";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
    error_out = std::string("sqlite3_prepare_v2 failed: ") + sqlite3_errmsg(db);
    sqlite3_close(db);
    return false;
  }
  sqlite3_bind_text(stmt, 1, promotion_id.data(), static_cast<int>(promotion_id.size()),
                    SQLITE_TRANSIENT);
  int step_rc = SQLITE_OK;
  while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    RevertedWindowKey k{};
    const auto* ct = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    const auto* tl = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
    k.condition_type = ct ? ct : "";
    k.timeline = tl ? tl : "";
    k.valid_from_ns = sqlite3_column_int64(stmt, 2);
    if (sqlite3_column_type(stmt, 3) != SQLITE_NULL) {
      k.valid_to_ns = sqlite3_column_int64(stmt, 3);
    }
    out.push_back(std::move(k));
  }
  const bool ok = (step_rc == SQLITE_DONE);
  if (!ok) {
    error_out = std::string("sqlite3_step failed: ") + sqlite3_errmsg(db);
  }
  sqlite3_finalize(stmt);
  sqlite3_close(db);
  return ok;
}

}  // namespace

bool ParseConditionsPatchToml(std::string_view toml_text,
                              ConditionsPatchSpec& out,
                              std::string& error_out) {
  error_out.clear();
  out = ConditionsPatchSpec{};

  toml::table tbl;
  try {
    tbl = toml::parse(toml_text);
  } catch (const toml::parse_error& err) {
    error_out = std::string("patch.toml parse error: ") + err.what();
    return false;
  }

  jsoncons::ojson pj;
  if (!TomlNodeToJsoncons(tbl, pj, error_out)) {
    return false;
  }
  if (!ValidateAgainstEmbeddedSchema("conditions_patch.schema.json", pj, error_out)) {
    error_out = "patch.toml schema validation failed: " + error_out;
    return false;
  }

  const auto& hdr = pj["patch"];
  out.station_id = hdr["station_id"].as<std::string>();
  out.author = hdr["author"].as<std::string>();
  out.reason = hdr["reason"].as<std::string>();

  if (pj.contains("timelines") && pj["timelines"].is_array()) {
    for (const auto& tj : pj["timelines"].array_range()) {
      PatchTimelineDecl d{};
      d.name = tj["name"].as<std::string>();
      d.condition_type = tj["condition_type"].as<std::string>();
      d.parent_timeline = tj.contains("parent_timeline")
                              ? tj["parent_timeline"].as<std::string>()
                              : std::string(kTimelineOnline);
      if (tj.contains("copy_from")) {
        d.copy_from = tj["copy_from"].as<std::string>();
      }
      out.timelines.push_back(std::move(d));
    }
  }

  if (pj.contains("edits") && pj["edits"].is_array()) {
    for (const auto& ej : pj["edits"].array_range()) {
      PatchEditOp op{};
      op.op = ej["op"].as<std::string>();
      op.condition_type = ej["condition_type"].as<std::string>();
      op.timeline = ej["timeline"].as<std::string>();
      op.valid_from_utc = ej["valid_from"].as<std::string>();
      op.valid_to_utc = ej.contains("valid_to") ? ej["valid_to"].as<std::string>() : std::string("inf");
      if (ej.contains("payload_path")) {
        op.payload_path = ej["payload_path"].as<std::string>();
      }
      if (ej.contains("epoch_id")) {
        op.epoch_id = static_cast<std::uint64_t>(ej["epoch_id"].as<std::int64_t>());
      }
      if (ej.contains("reason")) {
        op.reason = ej["reason"].as<std::string>();
      }
      out.edits.push_back(std::move(op));
    }
  }

  if (pj.contains("condition_set")) {
    const auto& csj = pj["condition_set"];
    PatchConditionSetSpec cs{};
    cs.name = csj["name"].as<std::string>();
    if (csj.contains("base_set")) {
      cs.base_set = csj["base_set"].as<std::string>();
    }
    if (csj.contains("lock_on_promote")) {
      cs.lock_on_promote = csj["lock_on_promote"].as<bool>();
    }
    if (csj.contains("description")) {
      cs.description = csj["description"].as<std::string>();
    }
    if (csj.contains("members") && csj["members"].is_object()) {
      for (const auto& kv : csj["members"].object_range()) {
        cs.members[std::string(kv.key())] = kv.value().as<std::string>();
      }
    }
    out.condition_set = std::move(cs);
  }

  return true;
}

bool ConditionsEditor::EnsureBuiltinTypesAndSets(SqliteConditionsStoreV3& store,
                                                 std::int64_t now_utc_ns,
                                                 std::string_view author,
                                                 std::string& error_out) {
  error_out.clear();
  RegisterBuiltinConditionTypes();
  if (!RegisterAllKnownTypes(store, now_utc_ns, error_out)) {
    return false;
  }
  const std::string eff_author = author.empty() ? std::string("Commissioning") : std::string(author);
  const auto all_types = ConditionTypeRegistry::Instance().ListTypes();

  ConditionSetRecord live_set{};
  live_set.condition_set = kConditionSetLiveOnline;
  live_set.locked = false;
  live_set.description = "Live station online timeline";
  live_set.created_utc_ns = now_utc_ns;
  live_set.author = eff_author;

  ConditionSetRecord rec_set{};
  rec_set.condition_set = kConditionSetLatestReconciled;
  rec_set.locked = false;
  rec_set.description = "Latest reconciled offline timeline";
  rec_set.created_utc_ns = now_utc_ns;
  rec_set.author = eff_author;

  for (const auto& t : all_types) {
    live_set.members[t.condition_type] = kTimelineOnline;
    rec_set.members[t.condition_type] = kTimelineReconciled;
  }
  return store.UpsertConditionSet(live_set, false, error_out) &&
         store.UpsertConditionSet(rec_set, false, error_out);
}

bool ConditionsEditor::AppendMissingNominalSeedDocs(std::vector<ConditionDocument>& docs_io,
                                                    std::string_view station_id,
                                                    std::string_view author,
                                                    std::int64_t now_utc_ns,
                                                    std::string& error_out) {
  error_out.clear();
  RegisterBuiltinConditionTypes();

  std::size_t chamber_count = 1U;
  std::string detector_serial{};
  std::set<std::string> present_types;
  for (const auto& d : docs_io) {
    present_types.insert(d.condition_type());
    if (detector_serial.empty() && !d.meta().detector_model.empty()) {
      detector_serial = d.meta().detector_model;
    }
    if (d.condition_type() == PlanarGeometry::kTypeId) {
      const auto geom_codec =
          ConditionTypeRegistry::Instance().FindCodec(PlanarGeometry::kTypeId);
      CompiledPayloadPtr geom_ptr;
      std::string ignored_err;
      if (geom_codec != nullptr && geom_codec->Compile(d, geom_ptr, ignored_err) &&
          geom_ptr != nullptr) {
        const auto* geom = static_cast<const PlanarGeometry*>(geom_ptr.get());
        if (!geom->chambers.empty()) {
          chamber_count = geom->chambers.size();
        }
      }
    }
  }

  const NominalGasSeedSpec gas_spec = DeriveNominalGasSeedSpec(docs_io, chamber_count);

  ConditionMeta seed_meta{};
  seed_meta.author = author.empty() ? std::string("Commissioning") : std::string(author);
  seed_meta.created_utc = FormatUtcNs(now_utc_ns);
  seed_meta.detector_model = detector_serial;
  seed_meta.pedigree = "COMMISSIONED";
  seed_meta.label = "day0-nominal";

  const char* kNominalTypes[5] = {
      StationImuMount::kTypeId,
      StationAttitude::kTypeId,
      StationExtrinsics::kTypeId,
      StationContext::kTypeId,
      GasOperatingState::kTypeId,
  };
  for (const char* ctype : kNominalTypes) {
    if (present_types.count(ctype) == 0U) {
      ConditionDocument seed_doc;
      if (!BuildNominalSeedDoc(ctype, seed_meta, station_id, gas_spec, seed_doc, error_out)) {
        return false;
      }
      docs_io.push_back(std::move(seed_doc));
    }
  }
  return true;
}

bool ConditionsEditor::InitStore(const std::string& db_path,
                                 const std::string& package_dir,
                                 const std::string& station_id,
                                 const std::string& author,
                                 std::string& error_out,
                                 std::string_view deployment_tier) {
  error_out.clear();
  RegisterBuiltinConditionTypes();

  std::vector<ConditionDocument> docs;
  if (!BaselineGenerator::ExpandPlanarPackage(package_dir, docs, error_out)) {
    return false;
  }

  std::size_t chamber_count = 1U;
  if (!ValidateChannelMapSubsetOfGeometry(docs, chamber_count, error_out)) {
    return false;
  }

  const std::string resolved_db_path = ResolveConditionsDbFilePath(db_path, true);
  const std::filesystem::path target_p(resolved_db_path);
  std::error_code ec;
  if (std::filesystem::exists(target_p, ec)) {
    error_out = "InitStore: target database already exists: " + resolved_db_path;
    return false;
  }
  if (target_p.has_parent_path()) {
    std::filesystem::create_directories(target_p.parent_path(), ec);
    if (ec) {
      error_out = "InitStore: failed to create parent directory: " + ec.message();
      return false;
    }
  }

  const std::int64_t now_ns = NowUtcNs();
  StationMetaRecord meta{};
  meta.station_id = station_id;
  meta.db_instance_uuid = MakeUniqueId("db-");
  meta.detector_serial = docs.front().meta().detector_model;
  meta.deployment_tier = std::string(deployment_tier);
  meta.last_applied_bundle_seq = 0U;
  meta.created_utc_ns = now_ns;
  meta.schema_version = 3;

  std::unique_ptr<SqliteConditionsStoreV3> store;
  if (!SqliteConditionsStoreV3::CreateEmptyWriter(resolved_db_path, meta, store, error_out)) {
    return false;
  }

  const std::string eff_author = author.empty() ? std::string("Commissioning") : author;
  if (!EnsureBuiltinTypesAndSets(*store, now_ns, eff_author, error_out)) {
    return false;
  }

  // Ensure nominal t=0 COMMISSIONED windows exist for station.* and gas.operating_state.
  if (!AppendMissingNominalSeedDocs(docs, station_id, eff_author, now_ns, error_out)) {
    return false;
  }

  std::vector<WindowInsertSpec> windows;
  windows.reserve(docs.size());
  for (const auto& d : docs) {
    std::string sha;
    if (!ValidateAndCompileDocument(d, sha, error_out)) {
      return false;
    }
    const PayloadFormat fmt = (d.repr_kind() == ConditionReprKind::kArrowTable)
                                  ? PayloadFormat::kArrowZst
                                  : PayloadFormat::kJsonZst;
    std::string stored_sha;
    if (!store->PutPayload(d, fmt, now_ns, stored_sha, error_out)) {
      return false;
    }
    std::string calib_json = "{}";
    if (!d.ExportCalibrationJsonString(calib_json, error_out)) {
      calib_json = "{}";
    }

    WindowInsertSpec w{};
    w.condition_type = d.condition_type();
    w.timeline = kTimelineOnline;
    w.valid_from_ns = 0;
    w.valid_to_ns = std::nullopt;
    w.is_epoch_promotion = false;
    w.is_revert_to_parent = false;
    w.epoch_id = 1U;
    w.payload_sha256 = stored_sha;
    w.clock_quality = ClockQuality::kOfflineAuthored;
    w.committed_utc_ns = now_ns;
    w.author = eff_author;
    w.calibration_json = std::move(calib_json);
    windows.push_back(std::move(w));
  }

  PromotionRecord promo{};
  promo.promotion_id = MakeUniqueId("prom-init-");
  promo.origin_db_uuid = meta.db_instance_uuid;
  promo.target_timeline = kTimelineOnline;
  promo.source_kind = "commissioning_bootstrap";
  promo.quality_grade = "COMMISSIONING_BASELINE";
  promo.author = eff_author;
  promo.reason = "Day-0 InitStore commissioning genesis";
  promo.committed_utc_ns = now_ns;

  if (!store->RecordPromotionAndWindows(promo, windows, error_out)) {
    return false;
  }

  return store->CheckpointWal(true, error_out);
}

bool ConditionsEditor::Checkout(const IConditionsStore& store,
                                std::string_view condition_set,
                                std::int64_t at_utc_ns,
                                const std::string& out_dir,
                                std::string& error_out) {
  error_out.clear();
  RegisterBuiltinConditionTypes();

  if (!store.IsOpen()) {
    error_out = "ConditionsEditor::Checkout: store is not open";
    return false;
  }

  const std::filesystem::path dir(out_dir);
  const std::filesystem::path payloads_dir = dir / "payloads";
  std::error_code ec;
  std::filesystem::create_directories(payloads_dir, ec);
  if (ec) {
    error_out = "Checkout: failed creating directory '" + payloads_dir.string() + "': " +
                ec.message();
    return false;
  }

  std::vector<ConditionTypeTraits> types;
  if (!store.ListRegisteredTypes(types, error_out)) {
    return false;
  }

  for (const auto& t : types) {
    std::optional<EffectiveWindow> win;
    std::string rerr;
    if (!store.Resolve(t.condition_type, condition_set, true, at_utc_ns, win, rerr) ||
        !win.has_value()) {
      if (!store.Resolve(t.condition_type, kTimelineOnline, false, at_utc_ns, win, rerr) ||
          !win.has_value()) {
        continue;
      }
    }
    ConditionDocument doc;
    if (!store.LoadDocument(win->payload_sha256, win->calibration_json, doc, error_out)) {
      return false;
    }
    if (doc.repr_kind() == ConditionReprKind::kArrowTable) {
      std::string ecsv_text;
      if (!FormatCondEcsv(doc, ecsv_text, error_out)) {
        return false;
      }
      if (!WriteTextFile((payloads_dir / (t.condition_type + ".cond.ecsv")).string(), ecsv_text,
                         error_out)) {
        return false;
      }
    } else {
      std::string toml_text;
      if (!FormatCondToml(doc, toml_text, error_out)) {
        return false;
      }
      if (!WriteTextFile((payloads_dir / (t.condition_type + ".cond.toml")).string(), toml_text,
                         error_out)) {
        return false;
      }
    }
  }

  StationMetaRecord meta{};
  std::string merr;
  std::string station_id = "station-unknown";
  if (store.ReadStationMeta(meta, merr) && !meta.station_id.empty()) {
    station_id = meta.station_id;
  }

  std::ostringstream patch_oss;
  patch_oss << "[patch]\n"
            << "station_id = \"" << station_id << "\"\n"
            << "author = \"analyst\"\n"
            << "reason = \"Checked out at " << FormatUtcNs(at_utc_ns) << "\"\n";
  return WriteTextFile((dir / "patch.toml").string(), patch_oss.str(), error_out);
}

bool ConditionsEditor::BranchTimeline(SqliteConditionsStoreV3& store,
                                      std::string_view condition_type,
                                      std::string_view new_timeline,
                                      std::string_view copy_from_timeline,
                                      std::int64_t now_utc_ns,
                                      std::string& error_out) {
  error_out.clear();
  RegisterBuiltinConditionTypes();
  if (!store.IsOpen() || store.IsReadOnly()) {
    error_out = "ConditionsEditor::BranchTimeline: writable store required";
    return false;
  }
  return EnsureOverlayTimelineCoW(store, &store, condition_type, new_timeline, copy_from_timeline,
                                  now_utc_ns, error_out, /*error_if_exists=*/true);
}

bool ConditionsEditor::PutWindow(SqliteConditionsStoreV3& store,
                                 std::string_view condition_type,
                                 std::string_view timeline,
                                 std::int64_t valid_from_ns,
                                 std::optional<std::int64_t> valid_to_ns,
                                 const ConditionDocument& doc,
                                 std::uint64_t epoch_id,
                                 std::string_view author,
                                 std::string_view reason,
                                 std::string& error_out) {
  error_out.clear();
  RegisterBuiltinConditionTypes();
  if (!store.IsOpen() || store.IsReadOnly()) {
    error_out = "ConditionsEditor::PutWindow: writable store required";
    return false;
  }
  if (timeline == kTimelineOnline || timeline == kTimelineStaged) {
    error_out = "ConditionsEditor::PutWindow cannot write directly to '" + std::string(timeline) +
                "'";
    return false;
  }
  if (doc.condition_type() != condition_type) {
    error_out = "ConditionDocument condition_type mismatch";
    return false;
  }
  if (valid_to_ns.has_value() && *valid_to_ns <= valid_from_ns) {
    error_out = "PutWindow: valid_to_ns must be > valid_from_ns";
    return false;
  }

  std::string sha;
  if (!ValidateAndCompileDocument(doc, sha, error_out)) {
    return false;
  }

  const std::int64_t now_ns = NowUtcNs();
  if (!EnsureOverlayTimelineCoW(store, nullptr, condition_type, timeline, {}, now_ns, error_out)) {
    return false;
  }

  const PayloadFormat fmt = (doc.repr_kind() == ConditionReprKind::kArrowTable)
                                ? PayloadFormat::kArrowZst
                                : PayloadFormat::kJsonZst;
  std::string stored_sha;
  if (!store.PutPayload(doc, fmt, now_ns, stored_sha, error_out)) {
    return false;
  }
  std::string calib_json = "{}";
  if (!doc.ExportCalibrationJsonString(calib_json, error_out)) {
    calib_json = "{}";
  }

  WindowInsertSpec spec{};
  spec.condition_type = std::string(condition_type);
  spec.timeline = std::string(timeline);
  spec.valid_from_ns = valid_from_ns;
  spec.valid_to_ns = valid_to_ns;
  spec.is_epoch_promotion = !valid_to_ns.has_value();
  spec.is_revert_to_parent = false;
  spec.epoch_id = std::max<std::uint64_t>(1U, epoch_id);
  spec.payload_sha256 = stored_sha;
  spec.clock_quality = ClockQuality::kOfflineAuthored;
  spec.committed_utc_ns = now_ns;
  spec.author = std::string(author);
  spec.campaign_id = std::string(reason);
  spec.calibration_json = std::move(calib_json);

  std::uint64_t oseq = 0U;
  std::uint64_t lseq = 0U;
  return store.InsertWindow(spec, oseq, lseq, error_out);
}

bool ConditionsEditor::RevertRange(SqliteConditionsStoreV3& store,
                                   std::string_view condition_type,
                                   std::string_view timeline,
                                   std::int64_t valid_from_ns,
                                   std::optional<std::int64_t> valid_to_ns,
                                   std::string_view author,
                                   std::string_view reason,
                                   std::string& error_out) {
  error_out.clear();
  if (!store.IsOpen() || store.IsReadOnly()) {
    error_out = "ConditionsEditor::RevertRange: writable store required";
    return false;
  }
  if (timeline == kTimelineOnline || timeline == kTimelineStaged) {
    error_out = "ConditionsEditor::RevertRange cannot target '" + std::string(timeline) + "'";
    return false;
  }
  if (valid_to_ns.has_value() && *valid_to_ns <= valid_from_ns) {
    error_out = "RevertRange: valid_to_ns must be > valid_from_ns";
    return false;
  }

  const std::int64_t now_ns = NowUtcNs();
  if (!EnsureOverlayTimelineCoW(store, nullptr, condition_type, timeline, {}, now_ns, error_out)) {
    return false;
  }

  WindowInsertSpec spec{};
  spec.condition_type = std::string(condition_type);
  spec.timeline = std::string(timeline);
  spec.valid_from_ns = valid_from_ns;
  spec.valid_to_ns = valid_to_ns;
  spec.is_epoch_promotion = false;
  spec.is_revert_to_parent = true;
  spec.epoch_id = 1U;
  spec.payload_sha256 = std::nullopt;
  spec.clock_quality = ClockQuality::kOfflineAuthored;
  spec.committed_utc_ns = now_ns;
  spec.author = std::string(author);
  spec.campaign_id = std::string(reason);

  std::uint64_t oseq = 0U;
  std::uint64_t lseq = 0U;
  return store.InsertWindow(spec, oseq, lseq, error_out);
}

bool ConditionsEditor::PlanPatch(const IConditionsStore& base_store,
                                 const ConditionsPatchSpec& patch,
                                 const std::string& patch_base_dir,
                                 PatchPlanReport& report_out,
                                 std::string& error_out,
                                 bool confine_payload_paths_to_base_dir) {
  error_out.clear();
  RegisterBuiltinConditionTypes();
  if (!base_store.IsOpen()) {
    error_out = "ConditionsEditor::PlanPatch: base_store is not open";
    return false;
  }
  std::vector<LoadedPatchEdit> edits;
  return LoadAndValidatePatchEdits(
      base_store, patch, patch_base_dir, true, confine_payload_paths_to_base_dir, edits, report_out,
      error_out);
}

bool ConditionsEditor::ApplyOverlay(const IConditionsStore& base_store,
                                    const ConditionsPatchSpec& patch,
                                    const std::string& patch_base_dir,
                                    const std::string& overlay_db_path,
                                    std::string& error_out,
                                    bool confine_payload_paths_to_base_dir) {
  error_out.clear();
  RegisterBuiltinConditionTypes();
  if (!base_store.IsOpen()) {
    error_out = "ConditionsEditor::ApplyOverlay: base_store is not open";
    return false;
  }

  std::vector<LoadedPatchEdit> edits;
  PatchPlanReport report;
  if (!LoadAndValidatePatchEdits(
          base_store, patch, patch_base_dir, true, confine_payload_paths_to_base_dir, edits, report,
          error_out)) {
    return false;
  }

  StationMetaRecord base_meta{};
  if (!base_store.ReadStationMeta(base_meta, error_out)) {
    return false;
  }

  const std::int64_t now_ns = NowUtcNs();
  StationMetaRecord ovl_meta = base_meta;
  ovl_meta.db_instance_uuid = MakeUniqueId("ovl-");
  ovl_meta.deployment_tier = "candidate_overlay";
  ovl_meta.created_utc_ns = now_ns;

  const std::string resolved_ovl_path = ResolveConditionsDbFilePath(overlay_db_path, true);
  std::error_code ec;
  if (std::filesystem::exists(resolved_ovl_path, ec)) {
    std::filesystem::remove(resolved_ovl_path, ec);
  }
  const std::filesystem::path ovl_p(resolved_ovl_path);
  if (ovl_p.has_parent_path()) {
    std::filesystem::create_directories(ovl_p.parent_path(), ec);
  }

  std::unique_ptr<SqliteConditionsStoreV3> ovl_store;
  if (!SqliteConditionsStoreV3::CreateEmptyWriter(resolved_ovl_path, ovl_meta, ovl_store, error_out)) {
    return false;
  }

  // Copy registered types & schemas from base_store + built-ins.
  if (!RegisterAllKnownTypes(*ovl_store, now_ns, error_out)) {
    return false;
  }
  std::vector<ConditionTypeTraits> base_types;
  if (base_store.ListRegisteredTypes(base_types, error_out)) {
    for (const auto& t : base_types) {
      if (!ovl_store->EnsureTypeRegistered(
              t, t.schema_json.empty() ? std::string("{}") : t.schema_json, now_ns, error_out)) {
        return false;
      }
    }
  }

  // 1-hop CoW timelines declared in patch.
  for (const auto& tl : patch.timelines) {
    if (!EnsureOverlayTimelineCoW(*ovl_store, &base_store, tl.condition_type, tl.name,
                                  tl.copy_from.value_or(""), now_ns, error_out)) {
      return false;
    }
  }

  // Apply edits onto overlay.
  for (const auto& le : edits) {
    if (!EnsureOverlayTimelineCoW(*ovl_store, nullptr, le.op.condition_type, le.op.timeline, {},
                                  now_ns, error_out)) {
      return false;
    }
    if (le.is_put) {
      if (!PutWindow(*ovl_store, le.op.condition_type, le.op.timeline, le.valid_from_ns,
                     le.valid_to_ns, le.doc, le.op.epoch_id, patch.author, patch.reason,
                     error_out)) {
        return false;
      }
    } else {
      if (!RevertRange(*ovl_store, le.op.condition_type, le.op.timeline, le.valid_from_ns,
                       le.valid_to_ns, patch.author,
                       le.op.reason.empty() ? patch.reason : le.op.reason, error_out)) {
        return false;
      }
    }
  }

  if (patch.condition_set.has_value()) {
    ConditionSetRecord cs =
        BuildConditionSetRecord(base_store, *patch.condition_set, patch.author, now_ns);
    for (const auto& [ctype, tl] : cs.members) {
      if (tl != kTimelineOnline && tl != kTimelineStaged) {
        if (!EnsureOverlayTimelineCoW(*ovl_store, nullptr, ctype, tl, {}, now_ns, error_out)) {
          return false;
        }
      }
    }
    // Never lock inside candidate overlay!
    if (!ovl_store->UpsertConditionSet(cs, false, error_out)) {
      return false;
    }
  }

  return ovl_store->CheckpointWal(true, error_out);
}

bool ConditionsEditor::Promote(SqliteConditionsStoreV3& target_store,
                               const ConditionsPatchSpec& patch,
                               const std::string& patch_base_dir,
                               std::string_view qc_evidence_sha256,
                               bool forced_manual,
                               std::string& promotion_id_out,
                               std::string& error_out) {
  error_out.clear();
  promotion_id_out.clear();
  RegisterBuiltinConditionTypes();

  if (!target_store.IsOpen() || target_store.IsReadOnly()) {
    error_out = "ConditionsEditor::Promote: writable target_store required";
    return false;
  }

  // Gate 4: QC evidence SHA-256 or audited forced_manual.
  if (!forced_manual && !IsValidSha256Hex(qc_evidence_sha256)) {
    error_out = "Promote Gate 4 failed: valid 64-hex qc_evidence_sha256 required unless forced_manual=true";
    return false;
  }

  // Gates 1, 2, 3: Schema + Compile() + station_id + epoch_dependencies + timeline != online.
  std::vector<LoadedPatchEdit> edits;
  PatchPlanReport report;
  if (!LoadAndValidatePatchEdits(target_store, patch, patch_base_dir, !forced_manual, false, edits,
                                 report, error_out)) {
    return false;
  }

  StationMetaRecord target_meta{};
  if (!target_store.ReadStationMeta(target_meta, error_out)) {
    return false;
  }

  const std::int64_t now_ns = NowUtcNs();

  // Create declared 1-hop CoW timelines on target_store.
  for (const auto& tl : patch.timelines) {
    if (!EnsureOverlayTimelineCoW(target_store, &target_store, tl.condition_type, tl.name,
                                  tl.copy_from.value_or(""), now_ns, error_out)) {
      return false;
    }
  }

  // Gate 5: Store payloads + atomic RecordPromotionAndWindows + optional Condition Set cut.
  std::string target_tl = kTimelineReconciled;
  if (!edits.empty()) {
    target_tl = edits.front().op.timeline;
  } else if (!patch.timelines.empty()) {
    target_tl = patch.timelines.front().name;
  }

  promotion_id_out = MakeUniqueId("prom-");
  PromotionRecord promo{};
  promo.promotion_id = promotion_id_out;
  promo.origin_db_uuid = target_meta.db_instance_uuid;
  promo.target_timeline = target_tl;
  promo.source_kind = "candidate_overlay";
  promo.qc_evidence_sha256 = std::string(qc_evidence_sha256);
  promo.quality_grade = forced_manual ? "FORCED_MANUAL" : "QUALIFIED_PASS";
  promo.author = patch.author;
  promo.reason = patch.reason;
  promo.committed_utc_ns = now_ns;

  std::vector<WindowInsertSpec> windows;
  windows.reserve(edits.size());
  for (const auto& le : edits) {
    if (!EnsureOverlayTimelineCoW(target_store, nullptr, le.op.condition_type, le.op.timeline, {},
                                  now_ns, error_out)) {
      return false;
    }
    WindowInsertSpec w{};
    w.condition_type = le.op.condition_type;
    w.timeline = le.op.timeline;
    w.valid_from_ns = le.valid_from_ns;
    w.valid_to_ns = le.valid_to_ns;
    w.is_revert_to_parent = !le.is_put;
    w.is_epoch_promotion = le.is_put && !le.valid_to_ns.has_value();
    w.epoch_id = std::max<std::uint64_t>(1U, le.op.epoch_id);
    w.clock_quality = ClockQuality::kOfflineAuthored;
    w.committed_utc_ns = now_ns;
    w.author = patch.author;
    w.campaign_id = le.op.reason.empty() ? patch.reason : le.op.reason;

    if (le.is_put) {
      const PayloadFormat fmt = (le.doc.repr_kind() == ConditionReprKind::kArrowTable)
                                    ? PayloadFormat::kArrowZst
                                    : PayloadFormat::kJsonZst;
      std::string stored_sha;
      if (!target_store.PutPayload(le.doc, fmt, now_ns, stored_sha, error_out)) {
        return false;
      }
      w.payload_sha256 = stored_sha;
      w.calibration_json = le.calib_json;
    }
    windows.push_back(std::move(w));
  }

  if (!target_store.RecordPromotionAndWindows(promo, windows, error_out)) {
    return false;
  }

  if (patch.condition_set.has_value()) {
    ConditionSetRecord cs =
        BuildConditionSetRecord(target_store, *patch.condition_set, patch.author, now_ns);
    if (!target_store.UpsertConditionSet(cs, patch.condition_set->lock_on_promote, error_out)) {
      return false;
    }
  }

  return target_store.CheckpointWal(true, error_out);
}

bool ConditionsEditor::RevertPromotion(SqliteConditionsStoreV3& target_store,
                                       std::string_view promotion_id,
                                       std::string_view author,
                                       std::string_view reason,
                                       std::string& revert_promotion_id_out,
                                       std::string& error_out) {
  error_out.clear();
  revert_promotion_id_out.clear();
  if (!target_store.IsOpen() || target_store.IsReadOnly()) {
    error_out = "ConditionsEditor::RevertPromotion: writable target_store required";
    return false;
  }

  std::vector<PromotionRecord> promos;
  if (!target_store.ListPromotions(10000U, promos, error_out)) {
    return false;
  }
  const PromotionRecord* orig = nullptr;
  for (const auto& p : promos) {
    if (p.promotion_id == promotion_id) {
      orig = &p;
      break;
    }
  }
  if (orig == nullptr) {
    error_out = "RevertPromotion: promotion_id not found: '" + std::string(promotion_id) + "'";
    return false;
  }

  std::vector<RevertedWindowKey> to_revert;
  const std::string& db_path = target_store.db_path();
  if (!db_path.empty() && db_path != ":memory:") {
    std::string ck_err;
    (void)target_store.CheckpointWal(false, ck_err);
    if (!QueryPromotionWindowsSqlite(db_path, promotion_id, to_revert, error_out)) {
      return false;
    }
  } else {
    // Fallback for :memory: stores: match committed_utc_ns + author across non-online timelines.
    std::vector<ConditionTypeTraits> types;
    if (!target_store.ListRegisteredTypes(types, error_out)) {
      return false;
    }
    for (const auto& t : types) {
      std::vector<TimelineRecord> tls;
      if (!target_store.ListTimelines(t.condition_type, tls, error_out)) {
        return false;
      }
      for (const auto& tl : tls) {
        if (tl.timeline == kTimelineOnline || tl.timeline == kTimelineStaged) {
          continue;
        }
        std::vector<EffectiveWindow> wins;
        if (target_store.ListWindowsInRange(t.condition_type, tl.timeline, 0,
                                            kOpenEndedValidToNs, nullptr, wins, error_out)) {
          for (const auto& w : wins) {
            if (!w.payload_sha256.empty() && w.committed_utc_ns == orig->committed_utc_ns &&
                w.author == orig->author) {
              to_revert.push_back(
                  {t.condition_type, tl.timeline, w.raw_valid_from_ns, w.raw_valid_to_ns});
            }
          }
        }
      }
    }
  }

  if (to_revert.empty()) {
    error_out = "RevertPromotion: no revertible windows found for promotion_id '" +
                std::string(promotion_id) + "'";
    return false;
  }

  StationMetaRecord meta{};
  if (!target_store.ReadStationMeta(meta, error_out)) {
    return false;
  }

  const std::int64_t now_ns = NowUtcNs();
  revert_promotion_id_out = MakeUniqueId("prom-rev-");
  PromotionRecord rev_promo{};
  rev_promo.promotion_id = revert_promotion_id_out;
  rev_promo.origin_db_uuid = meta.db_instance_uuid;
  rev_promo.target_timeline = orig->target_timeline;
  rev_promo.source_kind = "revert_tombstone";
  rev_promo.source_bundle_sha256 = orig->source_bundle_sha256;
  rev_promo.qc_evidence_sha256 = orig->qc_evidence_sha256;
  rev_promo.quality_grade = "FORCED_MANUAL";
  rev_promo.author = std::string(author);
  rev_promo.reason = "Revert " + std::string(promotion_id) + ": " + std::string(reason);
  rev_promo.committed_utc_ns = now_ns;

  std::vector<WindowInsertSpec> tombstones;
  tombstones.reserve(to_revert.size());
  for (const auto& rk : to_revert) {
    if (rk.timeline == kTimelineOnline || rk.timeline == kTimelineStaged) {
      error_out = "RevertPromotion cannot place tombstones on '" + rk.timeline + "'";
      return false;
    }
    WindowInsertSpec ts{};
    ts.condition_type = rk.condition_type;
    ts.timeline = rk.timeline;
    ts.valid_from_ns = rk.valid_from_ns;
    ts.valid_to_ns = rk.valid_to_ns;
    ts.is_epoch_promotion = false;
    ts.is_revert_to_parent = true;
    ts.epoch_id = 1U;
    ts.payload_sha256 = std::nullopt;
    ts.clock_quality = ClockQuality::kOfflineAuthored;
    ts.committed_utc_ns = now_ns;
    ts.author = std::string(author);
    ts.campaign_id = std::string(reason);
    tombstones.push_back(std::move(ts));
  }

  if (!target_store.RecordPromotionAndWindows(rev_promo, tombstones, error_out)) {
    return false;
  }
  return target_store.CheckpointWal(true, error_out);
}

}  // namespace muon::conditions::v3
