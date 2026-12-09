#include "muon/calibration/threshold_builder.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/tabular_csv.hh"

namespace muon::calibration {
namespace {

using ChannelKey = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;

const std::vector<std::string>& CanonicalThresholdCsvHeaders() {
  static const std::vector<std::string> kHeaders = {
      "adm", "chip", "ch", "wire_threshold", "abs_threshold", "masked", "reason"};
  return kHeaders;
}

const std::vector<std::string>& DaqWireThresholdCsvHeaders() {
  static const std::vector<std::string> kHeaders = {"adm", "chip", "ch", "wire_threshold"};
  return kHeaders;
}

const char* SyncStateToString(muon::edm::SyncState state) noexcept {
  return muon::edm::ToString(state);
}

[[maybe_unused]] bool ParseSyncState(std::string_view text, muon::edm::SyncState& out) noexcept {
  return muon::edm::ParseSyncState(std::string(text), out);
}

bool IsValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64U) {
    return false;
  }
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

std::string MakeDefaultSnapshotId(std::string_view prefix, std::uint64_t utc_ns) {
  const std::time_t sec = static_cast<std::time_t>(utc_ns / 1000000000ULL);
  std::tm utc_tm{};
  ::gmtime_r(&sec, &utc_tm);
  std::ostringstream oss;
  oss << prefix << "-" << std::put_time(&utc_tm, "%Y%m%dT%H%M%SZ");
  return oss.str();
}

nlohmann::json HostTimestampToJson(const muon::edm::HostTimestamp& ts) {
  return nlohmann::json{
      {"utc_ns", ts.utc_ns},
      {"mono_ns", ts.mono_ns},
      {"boot_id", ts.boot_id.empty() ? std::string("local-boot") : ts.boot_id},
      {"uncertainty_ns", ts.uncertainty_ns},
      {"sync_state", SyncStateToString(ts.sync_state)},
  };
}

bool ParseHostTimestampJson(const nlohmann::json& j,
                            muon::edm::HostTimestamp& out,
                            std::string& error_out) {
  try {
    out.utc_ns = j.at("utc_ns").get<std::uint64_t>();
    out.mono_ns = j.at("mono_ns").get<std::uint64_t>();
    out.boot_id = j.at("boot_id").get<std::string>();
    out.uncertainty_ns = j.at("uncertainty_ns").get<std::uint32_t>();
    const std::string ss = j.at("sync_state").get<std::string>();
    if (!ParseSyncState(ss, out.sync_state)) {
      error_out = "invalid sync_state in created_at: " + ss;
      return false;
    }
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse created_at timestamp: ") + ex.what();
    return false;
  }
  return true;
}

nlohmann::json ThresholdMetaToJson(const TriggerThresholdConfigMeta& meta) {
  nlohmann::json j{
      {"schema_version", meta.schema_version},
      {"snapshot_id", meta.snapshot_id},
      {"device_id", meta.device_id},
      {"created_at", HostTimestampToJson(meta.created_at)},
      {"firmware_convention", muon::conditions::ToString(meta.firmware_convention)},
      {"k_sigma", meta.k_sigma},
      {"min_delta_adc", meta.min_delta_adc},
      {"max_delta_adc", meta.max_delta_adc},
      {"mask_wire_value", meta.mask_wire_value},
      {"fired_strips", meta.fired_strips},
      {"trigger_layers", meta.trigger_layers},
      {"channel_count", meta.channel_count},
      {"masked_total_count", meta.masked_total_count},
      {"masked_unconnected_count", meta.masked_unconnected_count},
      {"masked_noisy_count", meta.masked_noisy_count},
      {"masked_hot_overlay_count", meta.masked_hot_overlay_count},
      {"max_plane_masked_frac", meta.max_plane_masked_frac},
      {"budget_passed", meta.budget_passed},
      {"payload_format", meta.payload_format},
      {"payload_sha256", meta.payload_sha256},
  };
  if (!meta.campaign_id.empty()) {
    j["campaign_id"] = meta.campaign_id;
  }
  if (meta.threshold_epoch_id > 0U) {
    j["threshold_epoch_id"] = meta.threshold_epoch_id;
  }
  if (IsValidSha256Hex(meta.pedestal_calibration_sha256)) {
    j["pedestal_calibration_sha256"] = meta.pedestal_calibration_sha256;
  }
  if (IsValidSha256Hex(meta.channel_map_sha256)) {
    j["channel_map_sha256"] = meta.channel_map_sha256;
  }
  if (!meta.preset_origin.empty()) {
    j["preset_origin"] = meta.preset_origin;
  }
  return j;
}

void EntriesToCanonicalDoc(const std::vector<ChannelThresholdEntry>& entries,
                           muon::conditions::TabularCsvDocument& doc_out) {
  doc_out.headers = CanonicalThresholdCsvHeaders();
  doc_out.rows.clear();
  doc_out.rows.reserve(entries.size());
  for (const auto& e : entries) {
    doc_out.rows.push_back({
        std::to_string(static_cast<unsigned>(e.adm)),
        std::to_string(static_cast<unsigned>(e.chip)),
        std::to_string(static_cast<unsigned>(e.ch)),
        std::to_string(e.wire_threshold),
        std::to_string(e.abs_threshold),
        e.masked ? "1" : "0",
        e.reason,
    });
  }
}

std::uint32_t MaskAbsThreshold(const ThresholdFormulaConfig& cfg) noexcept {
  const std::uint32_t mask_wire = ActiveMaskWireValue(cfg);
  if (cfg.firmware_convention == muon::conditions::FirmwareConvention::kFieldRelative) {
    return std::min(kMaxWireThreshold24, mask_wire + kDefaultPedestalCenterAdc);
  }
  return std::min(kMaxWireThreshold24, mask_wire);
}

}  // namespace

const char* ToString(FieldRelativeMode mode) noexcept {
  switch (mode) {
    case FieldRelativeMode::kLegacyTwoSided:
      return "legacy_two_sided";
    case FieldRelativeMode::kNegativeGoingExact:
      return "negative_going_exact";
  }
  return "legacy_two_sided";
}

bool ParseFieldRelativeMode(std::string_view text, FieldRelativeMode& out) noexcept {
  if (text == "legacy_two_sided") {
    out = FieldRelativeMode::kLegacyTwoSided;
    return true;
  }
  if (text == "negative_going_exact") {
    out = FieldRelativeMode::kNegativeGoingExact;
    return true;
  }
  return false;
}

WireThresholdEvaluation ComputeWireThreshold(double fit_mean,
                                             double fit_sigma,
                                             const ThresholdFormulaConfig& cfg) noexcept {
  WireThresholdEvaluation eval{};

  const std::uint32_t mask_wire = ActiveMaskWireValue(cfg);
  const std::uint32_t mask_abs = MaskAbsThreshold(cfg);

  if (!std::isfinite(fit_mean) || !std::isfinite(fit_sigma) || !std::isfinite(cfg.k_sigma) ||
      fit_sigma < 0.0 || cfg.k_sigma <= 0.0) {
    eval.exceeds_max_delta = true;
    eval.wire_threshold = mask_wire;
    eval.abs_threshold = mask_abs;
    return eval;
  }

  if (cfg.firmware_convention == muon::conditions::FirmwareConvention::kFieldRelative) {
    double raw_wire = 0.0;
    if (cfg.field_relative_mode == FieldRelativeMode::kLegacyTwoSided) {
      // Two-sided hardware comparator fires on |adc - 0x4000| > wire_threshold:
      // guard BOTH (0x4000 + wire >= fit_mean + k*sigma) AND (0x4000 - wire <= fit_mean - k*sigma)
      // so baselines drifted below 0x4000 never enter a free-run trigger storm (HIGH-11).
      const double upper_wire =
          std::floor(fit_mean + cfg.k_sigma * fit_sigma) -
          static_cast<double>(kDefaultPedestalCenterAdc);
      const double lower_safe_wire =
          static_cast<double>(kDefaultPedestalCenterAdc) -
          std::floor(fit_mean - cfg.k_sigma * fit_sigma);
      raw_wire = std::max(upper_wire, lower_safe_wire);
    } else {
      raw_wire =
          static_cast<double>(kDefaultPedestalCenterAdc) - std::floor(fit_mean - cfg.k_sigma * fit_sigma);
    }

    if (!std::isfinite(raw_wire) || raw_wire > static_cast<double>(cfg.max_delta_adc)) {
      eval.exceeds_max_delta = true;
      eval.wire_threshold = mask_wire;
      eval.abs_threshold = mask_abs;
      return eval;
    }

    if (raw_wire < static_cast<double>(cfg.min_delta_adc)) {
      eval.clamped_to_min_delta = true;
      eval.wire_threshold = cfg.min_delta_adc;
    } else {
      eval.wire_threshold = static_cast<std::uint32_t>(raw_wire);
    }
    eval.wire_threshold = std::min(eval.wire_threshold, kMaxWireThreshold24);
    if (cfg.field_relative_mode == FieldRelativeMode::kNegativeGoingExact) {
      eval.abs_threshold = (eval.wire_threshold <= kDefaultPedestalCenterAdc)
                               ? (kDefaultPedestalCenterAdc - eval.wire_threshold)
                               : 0U;
    } else {
      eval.abs_threshold =
          std::min(kMaxWireThreshold24, eval.wire_threshold + kDefaultPedestalCenterAdc);
    }
    return eval;
  }

  // kLabAbsolute convention: floor(fit_mean - k_sigma * fit_sigma).
  double delta = cfg.k_sigma * fit_sigma;
  if (!std::isfinite(delta) || delta > static_cast<double>(cfg.max_delta_adc)) {
    eval.exceeds_max_delta = true;
    eval.wire_threshold = mask_wire;
    eval.abs_threshold = mask_abs;
    return eval;
  }
  if (delta < static_cast<double>(cfg.min_delta_adc)) {
    eval.clamped_to_min_delta = true;
    delta = static_cast<double>(cfg.min_delta_adc);
  }

  const double raw_abs = std::floor(fit_mean - delta);
  if (!std::isfinite(raw_abs) || raw_abs <= 0.0) {
    eval.wire_threshold = cfg.lab_absolute_mask_wire;
    eval.abs_threshold = eval.wire_threshold;
    return eval;
  }
  const double clamped_abs = std::min(raw_abs, static_cast<double>(kMaxWireThreshold24));
  eval.wire_threshold = static_cast<std::uint32_t>(clamped_abs);
  eval.abs_threshold = eval.wire_threshold;
  return eval;
}

ThresholdBuildResult ThresholdBuilder::Build(
    const PedestalCalibrationSnapshot& pedestal_snapshot,
    const muon::conditions::CampaignConfig& campaign_config,
    const muon::conditions::ChannelMap* channel_map,
    const ThresholdBuilderOptions& options) const {
  ThresholdBuilderOptions merged = options;
  if (merged.pedestal_calibration_sha256.empty()) {
    merged.pedestal_calibration_sha256 = pedestal_snapshot.meta.payload_sha256;
  }
  if (merged.campaign_id.empty()) {
    merged.campaign_id = pedestal_snapshot.meta.campaign_id;
  }
  if (merged.device_id.empty()) {
    merged.device_id = pedestal_snapshot.meta.device_id;
  }
  return Build(pedestal_snapshot.channels, campaign_config, channel_map, merged);
}

ThresholdBuildResult ThresholdBuilder::Build(
    const std::vector<ChannelPedestalResult>& pedestals,
    const muon::conditions::CampaignConfig& campaign_config,
    const muon::conditions::ChannelMap* channel_map,
    const ThresholdBuilderOptions& options) const {
  ThresholdBuildResult result{};

  if (pedestals.empty() && channel_map == nullptr) {
    result.error = "cannot build thresholds with empty pedestals and no ChannelMap";
    return result;
  }

  ThresholdFormulaConfig formula{};
  formula.firmware_convention = campaign_config.firmware_convention;
  formula.field_relative_mode = options.field_relative_mode;
  formula.k_sigma = campaign_config.thresholds.k_sigma;
  formula.min_delta_adc = campaign_config.thresholds.min_delta_adc;
  formula.max_delta_adc = campaign_config.thresholds.max_delta_adc;
  formula.field_relative_mask_wire = campaign_config.thresholds.field_relative_mask_wire;
  formula.lab_absolute_mask_wire = campaign_config.thresholds.lab_absolute_mask_wire;

  const std::uint32_t mask_wire = ActiveMaskWireValue(formula);
  const std::uint32_t mask_abs = MaskAbsThreshold(formula);

  std::set<ChannelKey> manual_masks;
  for (const auto& addr : campaign_config.thresholds.manual_mask_channels) {
    manual_masks.emplace(addr.adm, addr.chip, addr.ch);
  }
  std::set<ChannelKey> hot_masks;
  for (const auto& addr : options.hot_strip_mask_overlay) {
    hot_masks.emplace(addr.adm, addr.chip, addr.ch);
  }

  std::map<ChannelKey, const ChannelPedestalResult*> ped_by_key;
  for (const auto& p : pedestals) {
    ped_by_key[{p.adm, p.chip, p.ch}] = &p;
  }

  // Ordered universe of channels: union of ChannelMap entries and pedestal entries.
  std::set<ChannelKey> all_keys;
  for (const auto& kv : ped_by_key) {
    all_keys.insert(kv.first);
  }
  if (channel_map != nullptr) {
    for (const auto& m : channel_map->entries()) {
      if (!channel_map->IsPhysicalChannel(m.adm, m.chip, m.ch)) {
        continue;
      }
      all_keys.emplace(m.adm, m.chip, m.ch);
    }
  }

  std::vector<ChannelThresholdEntry> entries;
  entries.reserve(all_keys.size());
  std::map<ChannelKey, bool> masked_by_key;

  std::uint32_t masked_total = 0;
  std::uint32_t masked_unconnected = 0;
  std::uint32_t masked_noisy = 0;
  std::uint32_t masked_hot_overlay = 0;

  for (const auto& key : all_keys) {
    const std::uint8_t adm = std::get<0>(key);
    const std::uint8_t chip = std::get<1>(key);
    const std::uint8_t ch = std::get<2>(key);

    const auto ped_it = ped_by_key.find(key);
    const ChannelPedestalResult* ped = (ped_it != ped_by_key.end()) ? ped_it->second : nullptr;

    ChannelThresholdEntry entry{};
    entry.adm = adm;
    entry.chip = chip;
    entry.ch = ch;

    const bool map_unconnected =
        (channel_map != nullptr) &&
        (channel_map->Lookup(adm, chip, ch) == nullptr || !channel_map->Lookup(adm, chip, ch)->connected);
    const bool ped_unconnected =
        (ped != nullptr && ped->quality_flag == ChannelQualityFlag::kUnconnected);

    if (map_unconnected || (channel_map == nullptr && ped_unconnected)) {
      entry.masked = true;
      entry.reason = "unconnected";
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
      ++masked_unconnected;
    } else if (manual_masks.count(key) != 0U) {
      entry.masked = true;
      entry.reason = "manual_mask";
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
    } else if (hot_masks.count(key) != 0U) {
      entry.masked = true;
      entry.reason = "hot_overlay";
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
      ++masked_hot_overlay;
    } else if (ped == nullptr) {
      entry.masked = true;
      entry.reason = "missing_pedestal";
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
      ++masked_noisy;
    } else if (ped->quality_flag != ChannelQualityFlag::kGood) {
      entry.masked = true;
      entry.reason = ToString(ped->quality_flag);
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
      ++masked_noisy;
    } else if (options.mask_open_bond_channels && ped->possible_open_bond) {
      entry.masked = true;
      entry.reason = "possible_open_bond";
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      ++masked_total;
      ++masked_noisy;
    } else {
      const WireThresholdEvaluation eval =
          ComputeWireThreshold(ped->fit_mean, ped->fit_sigma, formula);
      if (eval.exceeds_max_delta) {
        entry.masked = true;
        entry.reason = "exceeds_max_delta";
        entry.wire_threshold = mask_wire;
        entry.abs_threshold = mask_abs;
        ++masked_total;
        ++masked_noisy;
      } else {
        entry.masked = false;
        entry.reason = "ok";
        entry.wire_threshold = eval.wire_threshold;
        entry.abs_threshold = eval.abs_threshold;
      }
    }

    masked_by_key.emplace(key, entry.masked);
    entries.push_back(std::move(entry));
  }

  // Trigger-aware per-plane (layer x {X, Y}) and per-view (X, Y) masked budgets.
  bool budget_passed = true;
  double max_plane_masked_frac = 0.0;
  std::uint32_t healthy_x = 0;
  std::uint32_t healthy_y = 0;
  bool has_x_planes = false;
  bool has_y_planes = false;

  if (channel_map != nullptr) {
    const auto planes = channel_map->Planes();
    result.plane_budgets.reserve(planes.size());
    for (const auto& [layer, axis] : planes) {
      const auto& plane_channels = channel_map->PlaneChannels(layer, axis);
      std::uint32_t connected = static_cast<std::uint32_t>(plane_channels.size());
      std::uint32_t masked_on_plane = 0;
      std::uint32_t open_bond_unmasked_on_plane = 0;
      for (const auto& m : plane_channels) {
        const ChannelKey ck{m.adm, m.chip, m.ch};
        const auto it = masked_by_key.find(ck);
        if (it == masked_by_key.end() || it->second) {
          ++masked_on_plane;
        } else {
          const auto pit = ped_by_key.find(ck);
          if (pit != ped_by_key.end() && pit->second != nullptr && pit->second->possible_open_bond) {
            ++open_bond_unmasked_on_plane;
          }
        }
      }
      if (open_bond_unmasked_on_plane > 0U && connected > 0U) {
        const double eff_frac =
            static_cast<double>(masked_on_plane + open_bond_unmasked_on_plane) /
            static_cast<double>(connected);
        if (eff_frac > campaign_config.health_budgets.plane_warn_masked_frac) {
          std::ostringstream oss;
          oss << "plane (layer=" << static_cast<int>(layer) << ", axis=" << axis << ") has "
              << open_bond_unmasked_on_plane << " possible_open_bond channels (effective dead+masked="
              << std::fixed << std::setprecision(4) << eff_frac << ")";
          result.warnings.push_back(oss.str());
        }
      }
      const double frac = (connected > 0U)
                              ? (static_cast<double>(masked_on_plane) / static_cast<double>(connected))
                              : 1.0;
      const bool warn = frac > campaign_config.health_budgets.plane_warn_masked_frac;
      const bool exceeded = frac > campaign_config.health_budgets.plane_max_masked_frac;
      max_plane_masked_frac = std::max(max_plane_masked_frac, frac);

      PlaneBudgetStatus st{};
      st.layer = layer;
      st.axis = axis;
      st.connected_count = connected;
      st.masked_count = masked_on_plane;
      st.masked_frac = frac;
      st.warning = warn;
      st.exceeded = exceeded;
      result.plane_budgets.push_back(st);

      if (axis == 'X') {
        has_x_planes = true;
        if (!exceeded) {
          ++healthy_x;
        }
      } else if (axis == 'Y') {
        has_y_planes = true;
        if (!exceeded) {
          ++healthy_y;
        }
      }

      if (warn) {
        std::ostringstream oss;
        oss << "plane (layer=" << static_cast<int>(layer) << ", axis=" << axis
            << ") masked_frac=" << std::fixed << std::setprecision(4) << frac << " ("
            << masked_on_plane << "/" << connected << ") exceeds warn threshold "
            << campaign_config.health_budgets.plane_warn_masked_frac;
        result.warnings.push_back(oss.str());
      }
      if (exceeded) {
        budget_passed = false;
        std::ostringstream oss;
        oss << "plane (layer=" << static_cast<int>(layer) << ", axis=" << axis
            << ") masked_frac=" << std::fixed << std::setprecision(4) << frac << " ("
            << masked_on_plane << "/" << connected << ") exceeds max budget "
            << campaign_config.health_budgets.plane_max_masked_frac;
        result.budget_failures.push_back(oss.str());
      }
    }

    if (has_x_planes && healthy_x < campaign_config.trigger.trigger_layers) {
      budget_passed = false;
      std::ostringstream oss;
      oss << "view X has only " << healthy_x << " healthy planes (trigger_layers requires "
          << campaign_config.trigger.trigger_layers << ")";
      result.budget_failures.push_back(oss.str());
    }
    if (has_y_planes && healthy_y < campaign_config.trigger.trigger_layers) {
      budget_passed = false;
      std::ostringstream oss;
      oss << "view Y has only " << healthy_y << " healthy planes (trigger_layers requires "
          << campaign_config.trigger.trigger_layers << ")";
      result.budget_failures.push_back(oss.str());
    }
  } else {
    // Fallback when no ChannelMap is provided: enforce global connected masked fraction budget.
    const std::uint32_t connected_est =
        (entries.size() > masked_unconnected)
            ? static_cast<std::uint32_t>(entries.size() - masked_unconnected)
            : 0U;
    const std::uint32_t masked_conn = masked_total - masked_unconnected;
    max_plane_masked_frac =
        (connected_est > 0U)
            ? (static_cast<double>(masked_conn) / static_cast<double>(connected_est))
            : 1.0;
    if (max_plane_masked_frac > campaign_config.health_budgets.plane_warn_masked_frac) {
      result.warnings.push_back("global masked fraction exceeds plane_warn_masked_frac");
    }
    if (max_plane_masked_frac > campaign_config.health_budgets.plane_max_masked_frac) {
      budget_passed = false;
      result.budget_failures.push_back("global masked fraction exceeds plane_max_masked_frac");
    }
  }

  const muon::edm::HostTimestamp now_ts = CaptureHostTimestamp();
  TriggerThresholdConfigMeta meta{};
  meta.schema_version = 1;
  meta.snapshot_id = options.snapshot_id.empty()
                         ? MakeDefaultSnapshotId("th", now_ts.utc_ns)
                         : options.snapshot_id;
  meta.device_id = options.device_id.empty() ? std::string("muon-daq") : options.device_id;
  meta.campaign_id = options.campaign_id.empty() ? campaign_config.campaign_name
                                                 : options.campaign_id;
  meta.threshold_epoch_id = (options.threshold_epoch_id > 0U) ? options.threshold_epoch_id : 1U;
  meta.pedestal_calibration_sha256 = options.pedestal_calibration_sha256;
  if (channel_map != nullptr) {
    meta.channel_map_sha256 = channel_map->meta().payload_sha256;
  }
  meta.created_at = now_ts;
  meta.firmware_convention = campaign_config.firmware_convention;
  meta.preset_origin = muon::conditions::ToString(campaign_config.thresholds.preset);
  meta.k_sigma = campaign_config.thresholds.k_sigma;
  meta.min_delta_adc = campaign_config.thresholds.min_delta_adc;
  meta.max_delta_adc = campaign_config.thresholds.max_delta_adc;
  meta.mask_wire_value = mask_wire;
  meta.fired_strips = campaign_config.trigger.fired_strips;
  meta.trigger_layers = campaign_config.trigger.trigger_layers;
  meta.channel_count = static_cast<std::uint32_t>(entries.size());
  meta.masked_total_count = masked_total;
  meta.masked_unconnected_count = masked_unconnected;
  meta.masked_noisy_count = masked_noisy;
  meta.masked_hot_overlay_count = masked_hot_overlay;
  meta.max_plane_masked_frac = std::clamp(max_plane_masked_frac, 0.0, 1.0);
  meta.budget_passed = budget_passed;

  muon::conditions::TabularCsvDocument doc;
  EntriesToCanonicalDoc(entries, doc);
  std::string payload;
  std::string format;
  std::string sha256;
  std::string encode_err;
  if (!muon::conditions::EncodeCanonicalCsvPayload(
          doc, /*compress_zstd=*/false, payload, format, sha256, encode_err)) {
    result.error = "failed to encode canonical threshold CSV: " + encode_err;
    return result;
  }
  meta.payload_format = std::move(format);
  meta.payload_sha256 = std::move(sha256);

  result.snapshot.meta = std::move(meta);
  result.snapshot.channels = std::move(entries);
  result.healthy_x_planes = healthy_x;
  result.healthy_y_planes = healthy_y;
  result.ok = true;
  return result;
}

bool SerializeTriggerThresholdConfig(const TriggerThresholdConfigSnapshot& snapshot,
                                     bool compress_zstd,
                                     std::string& meta_json_out,
                                     std::string& payload_out,
                                     std::string& error_out) {
  error_out.clear();
  meta_json_out.clear();
  payload_out.clear();

  if (snapshot.channels.empty()) {
    error_out = "cannot serialize empty TriggerThresholdConfigSnapshot";
    return false;
  }

  muon::conditions::TabularCsvDocument doc;
  EntriesToCanonicalDoc(snapshot.channels, doc);

  std::string format;
  std::string sha256;
  if (!muon::conditions::EncodeCanonicalCsvPayload(
          doc, compress_zstd, payload_out, format, sha256, error_out)) {
    return false;
  }

  TriggerThresholdConfigMeta meta_copy = snapshot.meta;
  meta_copy.schema_version = 1;
  meta_copy.channel_count = static_cast<std::uint32_t>(snapshot.channels.size());
  meta_copy.payload_format = std::move(format);
  meta_copy.payload_sha256 = std::move(sha256);
  if (meta_copy.snapshot_id.empty()) {
    meta_copy.snapshot_id = MakeDefaultSnapshotId("th", meta_copy.created_at.utc_ns);
  }
  if (meta_copy.device_id.empty()) {
    meta_copy.device_id = "muon-daq";
  }
  if (meta_copy.created_at.boot_id.empty()) {
    meta_copy.created_at = CaptureHostTimestamp();
  }

  meta_json_out = ThresholdMetaToJson(meta_copy).dump();
  return true;
}

bool ExportDaqWireThresholdCsv(const TriggerThresholdConfigSnapshot& snapshot,
                               std::string& csv_out,
                               std::string& error_out) {
  error_out.clear();
  csv_out.clear();
  if (snapshot.channels.empty()) {
    error_out = "cannot export DAQ wire threshold CSV from empty snapshot";
    return false;
  }

  muon::conditions::TabularCsvDocument doc;
  doc.headers = DaqWireThresholdCsvHeaders();
  doc.rows.reserve(snapshot.channels.size());
  for (const auto& e : snapshot.channels) {
    doc.rows.push_back({
        std::to_string(static_cast<unsigned>(e.adm)),
        std::to_string(static_cast<unsigned>(e.chip)),
        std::to_string(static_cast<unsigned>(e.ch)),
        std::to_string(e.wire_threshold),
    });
  }
  return muon::conditions::SerializeTabularCsv(doc, csv_out, error_out);
}

bool LoadTriggerThresholdEntriesFromCsv(std::string_view csv_text,
                                        std::vector<ChannelThresholdEntry>& entries_out,
                                        std::string& error_out) {
  error_out.clear();
  entries_out.clear();

  muon::conditions::TabularCsvDocument doc;
  if (!muon::conditions::ParseTabularCsv(
          csv_text, CanonicalThresholdCsvHeaders(), doc, error_out, /*trim_cells=*/true)) {
    return false;
  }

  entries_out.reserve(doc.rows.size());
  for (std::size_t r = 0; r < doc.rows.size(); ++r) {
    const auto& row = doc.rows[r];
    std::int64_t adm = 0;
    std::int64_t chip = 0;
    std::int64_t ch = 0;
    std::int64_t wire_th = 0;
    std::int64_t abs_th = 0;
    std::int64_t masked = 0;
    if (!muon::conditions::ParseInt64Classic(row[0], adm) ||
        !muon::conditions::ParseInt64Classic(row[1], chip) ||
        !muon::conditions::ParseInt64Classic(row[2], ch) ||
        !muon::conditions::ParseInt64Classic(row[3], wire_th) ||
        !muon::conditions::ParseInt64Classic(row[4], abs_th) ||
        !muon::conditions::ParseInt64Classic(row[5], masked)) {
      error_out = "malformed TriggerThresholdConfig CSV row " + std::to_string(r);
      return false;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 127 || wire_th < 0 ||
        wire_th > static_cast<std::int64_t>(kMaxWireThreshold24) || abs_th < 0 ||
        abs_th > static_cast<std::int64_t>(kMaxWireThreshold24) || (masked != 0 && masked != 1)) {
      error_out = "out-of-range TriggerThresholdConfig CSV row " + std::to_string(r);
      return false;
    }

    ChannelThresholdEntry e{};
    e.adm = static_cast<std::uint8_t>(adm);
    e.chip = static_cast<std::uint8_t>(chip);
    e.ch = static_cast<std::uint8_t>(ch);
    e.wire_threshold = static_cast<std::uint32_t>(wire_th);
    e.abs_threshold = static_cast<std::uint32_t>(abs_th);
    e.masked = (masked == 1);
    e.reason = row[6];
    entries_out.push_back(std::move(e));
  }
  return true;
}

bool LoadTriggerThresholdConfigFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    const muon::conditions::SchemaValidator* validator,
    TriggerThresholdConfigSnapshot& out,
    std::string& error_out) {
  error_out.clear();
  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            kTriggerThresholdConfigMetaSchemaRelPath, meta_json, error_out)) {
      return false;
    }
  }

  TriggerThresholdConfigMeta meta{};
  try {
    const nlohmann::json j = nlohmann::json::parse(meta_json.begin(), meta_json.end());
    meta.schema_version = j.at("schema_version").get<int>();
    meta.snapshot_id = j.at("snapshot_id").get<std::string>();
    meta.device_id = j.at("device_id").get<std::string>();
    meta.campaign_id = j.value("campaign_id", std::string{});
    meta.threshold_epoch_id = j.value("threshold_epoch_id", static_cast<std::uint64_t>(1));
    meta.pedestal_calibration_sha256 = j.value("pedestal_calibration_sha256", std::string{});
    meta.channel_map_sha256 = j.value("channel_map_sha256", std::string{});
    if (!ParseHostTimestampJson(j.at("created_at"), meta.created_at, error_out)) {
      return false;
    }
    const std::string fw = j.at("firmware_convention").get<std::string>();
    if (fw == "field_relative") {
      meta.firmware_convention = muon::conditions::FirmwareConvention::kFieldRelative;
    } else if (fw == "lab_absolute") {
      meta.firmware_convention = muon::conditions::FirmwareConvention::kLabAbsolute;
    } else {
      error_out = "invalid firmware_convention: " + fw;
      return false;
    }
    meta.preset_origin = j.value("preset_origin", std::string{});
    meta.k_sigma = j.at("k_sigma").get<double>();
    meta.min_delta_adc = j.at("min_delta_adc").get<std::uint32_t>();
    meta.max_delta_adc = j.at("max_delta_adc").get<std::uint32_t>();
    meta.mask_wire_value = j.at("mask_wire_value").get<std::uint32_t>();
    meta.fired_strips = j.at("fired_strips").get<std::uint32_t>();
    meta.trigger_layers = j.at("trigger_layers").get<std::uint32_t>();
    meta.channel_count = j.at("channel_count").get<std::uint32_t>();
    meta.masked_total_count = j.at("masked_total_count").get<std::uint32_t>();
    meta.masked_unconnected_count = j.at("masked_unconnected_count").get<std::uint32_t>();
    meta.masked_noisy_count = j.at("masked_noisy_count").get<std::uint32_t>();
    meta.masked_hot_overlay_count = j.value("masked_hot_overlay_count", 0U);
    meta.max_plane_masked_frac = j.value("max_plane_masked_frac", 0.0);
    meta.budget_passed = j.at("budget_passed").get<bool>();
    meta.payload_format = j.at("payload_format").get<std::string>();
    meta.payload_sha256 = j.at("payload_sha256").get<std::string>();
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse TriggerThresholdConfigMeta JSON: ") + ex.what();
    return false;
  }

  const std::string actual_sha256 = muon::conditions::ComputeSha256Hex(payload);
  if (actual_sha256 != meta.payload_sha256) {
    error_out = "TriggerThresholdConfig payload SHA-256 mismatch: expected " + meta.payload_sha256 +
                ", got " + actual_sha256;
    return false;
  }

  std::string csv_text;
  if (meta.payload_format == muon::conditions::kPayloadFormatCsvZstV1) {
    if (!muon::conditions::DecompressZstd(payload, csv_text, error_out)) {
      return false;
    }
  } else if (meta.payload_format == muon::conditions::kPayloadFormatCsvV1) {
    csv_text.assign(payload.data(), payload.size());
  } else {
    error_out = "unsupported TriggerThresholdConfig payload_format: " + meta.payload_format;
    return false;
  }

  std::vector<ChannelThresholdEntry> entries;
  if (!LoadTriggerThresholdEntriesFromCsv(csv_text, entries, error_out)) {
    return false;
  }
  if (entries.size() != meta.channel_count) {
    error_out = "TriggerThresholdConfig channel_count metadata mismatch";
    return false;
  }

  out.meta = std::move(meta);
  out.channels = std::move(entries);
  return true;
}

bool StoreTriggerThresholdConfig(const TriggerThresholdConfigSnapshot& snapshot,
                                 muon::conditions::IConditionsStore& store,
                                 const muon::conditions::SchemaValidator* validator,
                                 bool compress_zstd,
                                 std::string& blob_sha256_out,
                                 std::string& error_out) {
  error_out.clear();
  blob_sha256_out.clear();

  std::string meta_json;
  std::string payload;
  if (!SerializeTriggerThresholdConfig(snapshot, compress_zstd, meta_json, payload, error_out)) {
    return false;
  }

  if (validator != nullptr) {
    if (!validator->ValidateJsonString(
            kTriggerThresholdConfigMetaSchemaRelPath, meta_json, error_out)) {
      return false;
    }
  }

  const std::string_view fmt = compress_zstd ? muon::conditions::kPayloadFormatCsvZstV1
                                             : muon::conditions::kPayloadFormatCsvV1;
  return store.PutBlob("trigger_threshold_config", payload, meta_json, blob_sha256_out, error_out,
                       fmt, static_cast<std::int64_t>(snapshot.meta.created_at.utc_ns));
}

}  // namespace muon::calibration
