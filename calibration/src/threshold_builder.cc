#include "muon/calibration/threshold_builder.hh"

#include <zstd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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

#include "calib_v3_helpers.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/sha256.hh"

namespace muon::calibration {
namespace {

using ChannelKey = std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>;

const std::vector<std::string>& CanonicalThresholdCsvHeaders() {
  static const std::vector<std::string> kHeaders = {
      "adm", "chip", "ch", "wire_threshold", "abs_threshold", "masked", "reason"};
  return kHeaders;
}

std::string FormatDoubleC(double v, int prec = 6) {
  std::ostringstream oss;
  oss.imbue(std::locale::classic());
  oss << std::fixed << std::setprecision(prec) << v;
  return oss.str();
}

bool ParseInt64C(std::string_view sv, std::int64_t& out) noexcept {
  std::string s(sv);
  char* endp = nullptr;
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp == s.c_str()) return false;
  while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) ++endp;
  if (*endp != '\0') return false;
  out = static_cast<std::int64_t>(v);
  return true;
}

bool CompressZstdStr(std::string_view src, std::string& dst, std::string& error_out) {
  const std::size_t bound = ZSTD_compressBound(src.size());
  dst.resize(bound);
  const std::size_t rc = ZSTD_compress(dst.data(), bound, src.data(), src.size(), 3);
  if (ZSTD_isError(rc)) {
    error_out = std::string("Zstd compress failed: ") + ZSTD_getErrorName(rc);
    return false;
  }
  dst.resize(rc);
  return true;
}

bool DecompressZstdStr(std::string_view src, std::string& dst, std::string& error_out) {
  const unsigned long long rsz = ZSTD_getFrameContentSize(src.data(), src.size());
  if (rsz == ZSTD_CONTENTSIZE_ERROR || rsz == ZSTD_CONTENTSIZE_UNKNOWN ||
      rsz > 64ULL * 1024ULL * 1024ULL) {
    error_out = "Zstd invalid frame content size";
    return false;
  }
  dst.resize(static_cast<std::size_t>(rsz));
  if (rsz == 0ULL) return true;
  const std::size_t rc = ZSTD_decompress(dst.data(), dst.size(), src.data(), src.size());
  if (ZSTD_isError(rc) || rc != dst.size()) {
    error_out = std::string("Zstd decompress failed: ") + ZSTD_getErrorName(rc);
    return false;
  }
  return true;
}

bool IsValidSha256Hex(std::string_view s) noexcept {
  if (s.size() != 64U) return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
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
      {"sync_state", muon::edm::ToString(ts.sync_state)},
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
    if (!muon::edm::ParseSyncState(ss, out.sync_state)) {
      error_out = "invalid sync_state in created_at: " + ss;
      return false;
    }
  } catch (const std::exception& ex) {
    error_out = std::string("failed to parse created_at timestamp: ") + ex.what();
    return false;
  }
  return true;
}

std::uint32_t MaskAbsThreshold(const ThresholdFormulaConfig& cfg) noexcept {
  return (cfg.firmware_convention == FirmwareConvention::kFieldRelative) ? 0U
                                                                         : cfg.lab_absolute_mask_wire;
}

nlohmann::json ThresholdMetaToJson(const TriggerThresholdConfigMeta& meta) {
  nlohmann::json j{
      {"schema_version", meta.schema_version},
      {"snapshot_id", meta.snapshot_id},
      {"device_id", meta.device_id},
      {"threshold_epoch_id", meta.threshold_epoch_id},
      {"created_at", HostTimestampToJson(meta.created_at)},
      {"firmware_convention", ToString(meta.firmware_convention)},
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
  if (!meta.campaign_id.empty()) j["campaign_id"] = meta.campaign_id;
  if (IsValidSha256Hex(meta.pedestal_calibration_sha256)) {
    j["pedestal_calibration_sha256"] = meta.pedestal_calibration_sha256;
  }
  if (IsValidSha256Hex(meta.channel_map_sha256)) {
    j["channel_map_sha256"] = meta.channel_map_sha256;
  }
  if (!meta.preset_origin.empty()) j["preset_origin"] = meta.preset_origin;
  return j;
}

std::string SerializeThresholdCsv(const std::vector<ChannelThresholdEntry>& entries) {
  std::ostringstream oss;
  const auto& hdrs = CanonicalThresholdCsvHeaders();
  for (std::size_t i = 0; i < hdrs.size(); ++i) {
    if (i > 0U) oss << ',';
    oss << hdrs[i];
  }
  oss << '\n';
  for (const auto& e : entries) {
    oss << static_cast<unsigned>(e.adm) << ',' << static_cast<unsigned>(e.chip) << ','
        << static_cast<unsigned>(e.ch) << ',' << e.wire_threshold << ',' << e.abs_threshold << ','
        << (e.masked ? '1' : '0') << ',' << e.reason << '\n';
  }
  return oss.str();
}

bool IsPhysicalInV3Map(const muon::conditions::v3::PlanarChannelMap& cmap,
                       std::uint8_t adm,
                       std::uint8_t chip,
                       std::uint8_t ch) noexcept {
  if (adm >= cmap.adm_count || ch >= cmap.channels_per_chip) return false;
  return chip < cmap.ChipsOnAdm(adm);
}

}  // namespace

const char* ToString(FirmwareConvention conv) noexcept {
  switch (conv) {
    case FirmwareConvention::kLabAbsolute:
      return "lab_absolute";
    case FirmwareConvention::kFieldRelative:
      return "field_relative";
  }
  return "lab_absolute";
}

bool ParseFirmwareConvention(std::string_view text, FirmwareConvention& out) noexcept {
  if (text == "lab_absolute") {
    out = FirmwareConvention::kLabAbsolute;
    return true;
  }
  if (text == "field_relative") {
    out = FirmwareConvention::kFieldRelative;
    return true;
  }
  return false;
}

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

ThresholdPolicyConfig MakeDefaultFieldTbm4SigmaPolicy() {
  ThresholdPolicyConfig cfg{};
  cfg.preset_origin = "field_tbm_4sigma";
  cfg.firmware_convention = FirmwareConvention::kFieldRelative;
  cfg.k_sigma = 4.0;
  cfg.min_delta_adc = 128;
  cfg.max_delta_adc = 8192;
  cfg.field_relative_mask_wire = 0x00004000U;
  cfg.lab_absolute_mask_wire = 0x00000000U;
  return cfg;
}

ThresholdPolicyConfig MakeDefaultLab3SigmaPolicy() {
  ThresholdPolicyConfig cfg{};
  cfg.preset_origin = "lab_3sigma";
  cfg.firmware_convention = FirmwareConvention::kLabAbsolute;
  cfg.k_sigma = 3.0;
  cfg.min_delta_adc = 128;
  cfg.max_delta_adc = 8192;
  cfg.field_relative_mask_wire = 0x00004000U;
  cfg.lab_absolute_mask_wire = 0x00000000U;
  return cfg;
}

WireThresholdEvaluation ComputeWireThreshold(double fit_mean,
                                             double fit_sigma,
                                             const ThresholdFormulaConfig& cfg) noexcept {
  WireThresholdEvaluation eval{};
  const std::uint32_t mask_wire = ActiveMaskWireValue(cfg);
  const std::uint32_t mask_abs = MaskAbsThreshold(cfg);

  if (!std::isfinite(fit_mean) || !std::isfinite(fit_sigma) || fit_sigma < 0.0 ||
      !std::isfinite(cfg.k_sigma) || cfg.k_sigma < 0.0) {
    eval.wire_threshold = mask_wire;
    eval.abs_threshold = mask_abs;
    eval.exceeds_max_delta = true;
    return eval;
  }

  const double min_d = static_cast<double>(cfg.min_delta_adc);
  const double max_d = static_cast<double>(cfg.max_delta_adc);
  const double raw_delta = std::floor(cfg.k_sigma * fit_sigma);
  if (raw_delta > max_d) {
    eval.wire_threshold = mask_wire;
    eval.abs_threshold = mask_abs;
    eval.exceeds_max_delta = true;
    return eval;
  }

  if (raw_delta < min_d) {
    eval.clamped_to_min_delta = true;
  }
  const double eff_delta = std::max(min_d, raw_delta);

  if (cfg.firmware_convention == FirmwareConvention::kFieldRelative) {
    const double center = static_cast<double>(kDefaultPedestalCenterAdc);
    double raw_wire = 0.0;
    if (cfg.field_relative_mode == FieldRelativeMode::kNegativeGoingExact) {
      const double neg_thresh = std::floor(fit_mean - eff_delta);
      raw_wire = center - neg_thresh;
      eval.abs_threshold = static_cast<std::uint32_t>(
          std::clamp(neg_thresh, 0.0, static_cast<double>(kMaxWireThreshold24)));
    } else {
      const double mean_offset = std::fabs(fit_mean - center);
      raw_wire = std::floor(mean_offset + eff_delta);
      eval.abs_threshold = static_cast<std::uint32_t>(
          std::clamp(std::floor(center + raw_wire), 0.0, static_cast<double>(kMaxWireThreshold24)));
    }

    if (!std::isfinite(raw_wire) || raw_wire <= 0.0) {
      eval.wire_threshold = static_cast<std::uint32_t>(std::min(min_d, max_d));
      eval.clamped_to_min_delta = true;
      return eval;
    }
    const double clamped_wire = std::min(raw_wire, static_cast<double>(kMaxWireThreshold24));
    eval.wire_threshold = static_cast<std::uint32_t>(clamped_wire);
    return eval;
  }

  const double raw_abs = std::floor(fit_mean - eff_delta);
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
    const ThresholdPolicyConfig& policy,
    const muon::conditions::v3::PlanarChannelMap* channel_map,
    const ThresholdBuilderOptions& options,
    const muon::conditions::v3::PlanarTriggerLogic* trigger_logic) const {
  ThresholdBuilderOptions merged = options;
  if (merged.pedestal_calibration_sha256.empty()) {
    merged.pedestal_calibration_sha256 = pedestal_snapshot.meta.payload_sha256;
  }
  if (merged.channel_map_sha256.empty()) {
    merged.channel_map_sha256 = pedestal_snapshot.meta.channel_map_sha256;
  }
  if (merged.campaign_id.empty()) {
    merged.campaign_id = pedestal_snapshot.meta.campaign_id;
  }
  if (merged.device_id.empty()) {
    merged.device_id = pedestal_snapshot.meta.device_id;
  }
  return Build(pedestal_snapshot.channels, policy, channel_map, merged, trigger_logic);
}

ThresholdBuildResult ThresholdBuilder::Build(
    const std::vector<ChannelPedestalResult>& pedestals,
    const ThresholdPolicyConfig& policy,
    const muon::conditions::v3::PlanarChannelMap* channel_map,
    const ThresholdBuilderOptions& options,
    const muon::conditions::v3::PlanarTriggerLogic* trigger_logic) const {
  ThresholdBuildResult result{};

  if (pedestals.empty() && channel_map == nullptr) {
    result.error = "cannot build thresholds with empty pedestals and no PlanarChannelMap";
    return result;
  }

  ThresholdFormulaConfig formula{};
  formula.firmware_convention = policy.firmware_convention;
  formula.field_relative_mode = options.field_relative_mode;
  formula.k_sigma = policy.k_sigma;
  formula.min_delta_adc = policy.min_delta_adc;
  formula.max_delta_adc = policy.max_delta_adc;
  formula.field_relative_mask_wire = policy.field_relative_mask_wire;
  formula.lab_absolute_mask_wire = policy.lab_absolute_mask_wire;

  const std::uint32_t mask_wire = ActiveMaskWireValue(formula);
  const std::uint32_t mask_abs = MaskAbsThreshold(formula);

  std::set<ChannelKey> manual_masks;
  for (const auto& addr : policy.manual_mask_channels) {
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

  std::set<ChannelKey> all_keys;
  for (const auto& kv : ped_by_key) {
    all_keys.insert(kv.first);
  }
  if (channel_map != nullptr) {
    for (const auto& m : channel_map->entries) {
      if (!IsPhysicalInV3Map(*channel_map, m.adm, m.chip, m.ch)) {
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

    const auto* mapping = (channel_map != nullptr) ? channel_map->Lookup(adm, chip, ch) : nullptr;
    const bool is_unconnected =
        (channel_map != nullptr && (mapping == nullptr || !mapping->connected)) ||
        (ped != nullptr && ped->quality_flag == ChannelQualityFlag::kUnconnected);

    if (is_unconnected) {
      entry.pedestal_mean_adc = (ped != nullptr && std::isfinite(ped->fit_mean)) ? ped->fit_mean : 16384.0;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "unconnected";
      ++masked_total;
      ++masked_unconnected;
    } else if (manual_masks.count(key) > 0U) {
      entry.pedestal_mean_adc = (ped != nullptr && std::isfinite(ped->fit_mean)) ? ped->fit_mean : 16384.0;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "manual_mask";
      ++masked_total;
    } else if (hot_masks.count(key) > 0U) {
      entry.pedestal_mean_adc = (ped != nullptr && std::isfinite(ped->fit_mean)) ? ped->fit_mean : 16384.0;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "hot_strip_overlay";
      ++masked_total;
      ++masked_hot_overlay;
    } else if (ped == nullptr || ped->n_samples == 0U || !std::isfinite(ped->fit_mean) ||
               !std::isfinite(ped->fit_sigma)) {
      entry.pedestal_mean_adc = 16384.0;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "missing_pedestal";
      ++masked_total;
    } else if (ped->quality_flag == ChannelQualityFlag::kDeadStuck) {
      entry.pedestal_mean_adc = ped->fit_mean;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "dead_stuck";
      ++masked_total;
    } else if (ped->quality_flag == ChannelQualityFlag::kNoisyEmi ||
               ped->quality_flag == ChannelQualityFlag::kNonGaussian ||
               ped->quality_flag == ChannelQualityFlag::kPedestalOutOfRange ||
               ped->quality_flag == ChannelQualityFlag::kUnderflowExcess) {
      entry.pedestal_mean_adc = ped->fit_mean;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = ToString(ped->quality_flag);
      ++masked_total;
      ++masked_noisy;
    } else if (options.mask_open_bond_channels && ped->possible_open_bond) {
      entry.pedestal_mean_adc = ped->fit_mean;
      entry.threshold_delta_adc = 0.0;
      entry.wire_threshold = mask_wire;
      entry.abs_threshold = mask_abs;
      entry.masked = true;
      entry.reason = "open_bond";
      ++masked_total;
    } else {
      const double raw_delta = std::floor(formula.k_sigma * ped->fit_sigma);
      const double board_indep_delta = std::max(static_cast<double>(formula.min_delta_adc), raw_delta);
      const auto eval = ComputeWireThreshold(ped->fit_mean, ped->fit_sigma, formula);
      entry.pedestal_mean_adc = ped->fit_mean;
      entry.threshold_delta_adc = eval.exceeds_max_delta ? 0.0 : board_indep_delta;
      entry.wire_threshold = eval.wire_threshold;
      entry.abs_threshold = eval.abs_threshold;
      if (eval.exceeds_max_delta) {
        entry.masked = true;
        entry.reason = "exceeds_max_delta";
        ++masked_total;
        ++masked_noisy;
      } else {
        entry.masked = false;
        entry.reason = "ok";
      }
    }

    masked_by_key[key] = entry.masked;
    entries.push_back(std::move(entry));
  }

  std::vector<PlaneBudgetStatus> plane_budgets;
  std::uint32_t healthy_x = 0;
  std::uint32_t healthy_y = 0;
  double max_plane_masked_frac = 0.0;
  bool budget_passed = true;

  if (channel_map != nullptr) {
    struct PlaneAgg {
      std::uint32_t connected{0};
      std::uint32_t masked{0};
    };
    std::map<std::pair<std::int8_t, char>, PlaneAgg> planes;
    for (const auto& m : channel_map->entries) {
      if (!m.connected || m.chamber < 0 || (m.view != "X" && m.view != "Y")) {
        continue;
      }
      auto& agg = planes[{static_cast<std::int8_t>(m.chamber), m.view[0]}];
      ++agg.connected;
      const auto mit = masked_by_key.find({m.adm, m.chip, m.ch});
      if (mit == masked_by_key.end() || mit->second) {
        ++agg.masked;
      }
    }

    std::map<char, std::pair<std::uint32_t, std::uint32_t>> view_totals;
    for (const auto& [key, agg] : planes) {
      PlaneBudgetStatus p{};
      p.layer = key.first;
      p.axis = key.second;
      p.connected_count = agg.connected;
      p.masked_count = agg.masked;
      p.masked_frac = (agg.connected > 0U)
                          ? static_cast<double>(agg.masked) / static_cast<double>(agg.connected)
                          : 0.0;
      p.warning = (p.masked_frac > policy.plane_warn_masked_frac);
      p.exceeded = (p.masked_frac > policy.plane_max_masked_frac);
      max_plane_masked_frac = std::max(max_plane_masked_frac, p.masked_frac);

      auto& vt = view_totals[p.axis];
      vt.first += agg.connected;
      vt.second += agg.masked;

      if (p.warning && !p.exceeded) {
        std::ostringstream oss;
        oss << "plane " << static_cast<int>(p.layer) << p.axis << " masked fraction "
            << FormatDoubleC(p.masked_frac * 100.0, 2) << "% exceeds warning threshold "
            << FormatDoubleC(policy.plane_warn_masked_frac * 100.0, 1) << "%";
        result.warnings.push_back(oss.str());
      }
      if (p.exceeded) {
        budget_passed = false;
        std::ostringstream oss;
        oss << "plane " << static_cast<int>(p.layer) << p.axis << " masked fraction "
            << FormatDoubleC(p.masked_frac * 100.0, 2) << "% exceeds max budget "
            << FormatDoubleC(policy.plane_max_masked_frac * 100.0, 1) << "% (" << p.masked_count
            << "/" << p.connected_count << ")";
        result.budget_failures.push_back(oss.str());
      } else {
        if (p.axis == 'X') ++healthy_x;
        if (p.axis == 'Y') ++healthy_y;
      }
      plane_budgets.push_back(p);
    }

    for (const auto& [axis, tot] : view_totals) {
      if (tot.first == 0U) continue;
      const double vf = static_cast<double>(tot.second) / static_cast<double>(tot.first);
      if (vf > policy.view_max_masked_frac) {
        budget_passed = false;
        std::ostringstream oss;
        oss << "view " << axis << " masked fraction " << FormatDoubleC(vf * 100.0, 2)
            << "% exceeds view max budget "
            << FormatDoubleC(policy.view_max_masked_frac * 100.0, 1) << "%";
        result.budget_failures.push_back(oss.str());
      }
    }

    if (healthy_x < policy.min_healthy_x_planes) {
      budget_passed = false;
      result.budget_failures.push_back("healthy X planes (" + std::to_string(healthy_x) +
                                       ") < min required (" +
                                       std::to_string(policy.min_healthy_x_planes) + ")");
    }
    if (healthy_y < policy.min_healthy_y_planes) {
      budget_passed = false;
      result.budget_failures.push_back("healthy Y planes (" + std::to_string(healthy_y) +
                                       ") < min required (" +
                                       std::to_string(policy.min_healthy_y_planes) + ")");
    }
  } else if (all_keys.size() > 0U) {
    const double overall = static_cast<double>(masked_total) / static_cast<double>(all_keys.size());
    max_plane_masked_frac = overall;
    if (overall > policy.plane_max_masked_frac) {
      budget_passed = false;
      result.budget_failures.push_back("overall masked fraction exceeds plane_max_masked_frac");
    }
  }

  const muon::edm::HostTimestamp now_ts = CaptureHostTimestamp();
  TriggerThresholdConfigMeta meta{};
  meta.schema_version = 1;
  meta.snapshot_id = options.snapshot_id.empty()
                         ? MakeDefaultSnapshotId("th", now_ts.utc_ns)
                         : options.snapshot_id;
  meta.device_id = options.device_id.empty() ? std::string("muon-daq") : options.device_id;
  meta.campaign_id = options.campaign_id;
  meta.threshold_epoch_id = std::max<std::uint64_t>(1U, options.threshold_epoch_id);
  meta.pedestal_calibration_sha256 = options.pedestal_calibration_sha256;
  meta.channel_map_sha256 = options.channel_map_sha256;
  meta.created_at = now_ts;
  meta.firmware_convention = policy.firmware_convention;
  meta.preset_origin = policy.preset_origin;
  meta.k_sigma = policy.k_sigma;
  meta.min_delta_adc = policy.min_delta_adc;
  meta.max_delta_adc = policy.max_delta_adc;
  meta.mask_wire_value = mask_wire;
  meta.fired_strips =
      (trigger_logic != nullptr && trigger_logic->fired_strips_min > 0U)
          ? trigger_logic->fired_strips_min
          : policy.fired_strips;
  meta.trigger_layers =
      (trigger_logic != nullptr && trigger_logic->trigger_chambers_min > 0U)
          ? trigger_logic->trigger_chambers_min
          : policy.trigger_layers;
  meta.channel_count = static_cast<std::uint32_t>(entries.size());
  meta.masked_total_count = masked_total;
  meta.masked_unconnected_count = masked_unconnected;
  meta.masked_noisy_count = masked_noisy;
  meta.masked_hot_overlay_count = masked_hot_overlay;
  meta.max_plane_masked_frac = max_plane_masked_frac;
  meta.budget_passed = budget_passed;

  const std::string csv_payload = SerializeThresholdCsv(entries);
  meta.payload_format = "csv.v1";
  meta.payload_sha256 = muon::edm::ComputeSha256Hex(csv_payload);

  result.snapshot.meta = std::move(meta);
  result.snapshot.channels = std::move(entries);
  result.plane_budgets = std::move(plane_budgets);
  result.healthy_x_planes = healthy_x;
  result.healthy_y_planes = healthy_y;
  result.ok = true;
  return result;
}

bool ToPlanarTriggerThresholdConditionDocument(
    const TriggerThresholdConfigSnapshot& snapshot,
    const std::vector<std::string>& source_files,
    const std::map<std::string, std::string>& upstream_conditions,
    std::string_view detector_model,
    muon::conditions::v3::ConditionDocument& doc_out,
    std::string& error_out) {
  namespace v3 = muon::conditions::v3;
  v3::RegisterBuiltinConditionTypes();
  const auto codec =
      v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarTriggerThreshold::kTypeId);
  if (!codec) {
    error_out = "missing v3 codec for planar.trigger_threshold";
    return false;
  }

  v3::PlanarTriggerThreshold thr{};
  thr.entries.reserve(snapshot.channels.size());
  for (const auto& c : snapshot.channels) {
    v3::PlanarTriggerThresholdEntry e{};
    e.adm = c.adm;
    e.chip = c.chip;
    e.ch = c.ch;
    e.pedestal_mean_adc = c.pedestal_mean_adc;
    e.threshold_delta_adc = c.threshold_delta_adc;
    e.masked = c.masked;
    e.mask_reason = c.reason.empty() ? (c.masked ? "masked" : "ok") : c.reason;
    thr.entries.push_back(std::move(e));
  }

  v3::ConditionMeta meta{};
  meta.author = "muon-calibration";
  meta.created_utc =
      detail::FormatUtcRfc3339Z(static_cast<std::int64_t>(snapshot.meta.created_at.utc_ns));
  meta.detector_model =
      detector_model.empty() ? snapshot.meta.device_id : std::string(detector_model);
  meta.pedigree = "CALIBRATED";
  meta.label = snapshot.meta.snapshot_id.empty() ? std::string("threshold-calib")
                                                 : snapshot.meta.snapshot_id;
  meta.description = "ThresholdBuilder board-independent planar.trigger_threshold table";

  if (!codec->Decompile(&thr, meta, doc_out, error_out)) {
    return false;
  }

  std::map<std::string, std::string> up = upstream_conditions;
  if (up.find(v3::PlanarPedestal::kTypeId) == up.end() &&
      IsValidSha256Hex(snapshot.meta.pedestal_calibration_sha256)) {
    up[v3::PlanarPedestal::kTypeId] = snapshot.meta.pedestal_calibration_sha256;
  }
  if (up.find(v3::PlanarChannelMap::kTypeId) == up.end() &&
      IsValidSha256Hex(snapshot.meta.channel_map_sha256)) {
    up[v3::PlanarChannelMap::kTypeId] = snapshot.meta.channel_map_sha256;
  }

  const nlohmann::json solver_params{
      {"k_sigma", snapshot.meta.k_sigma},
      {"min_delta_adc", snapshot.meta.min_delta_adc},
      {"max_delta_adc", snapshot.meta.max_delta_adc},
      {"preset_origin", snapshot.meta.preset_origin},
      {"hot_strip_overlay_count", snapshot.meta.masked_hot_overlay_count},
  };
  const nlohmann::json diag{
      {"channel_count", snapshot.meta.channel_count},
      {"masked_total_count", snapshot.meta.masked_total_count},
      {"masked_unconnected_count", snapshot.meta.masked_unconnected_count},
      {"masked_noisy_count", snapshot.meta.masked_noisy_count},
      {"masked_hot_overlay_count", snapshot.meta.masked_hot_overlay_count},
      {"max_plane_masked_frac", snapshot.meta.max_plane_masked_frac},
      {"budget_passed", snapshot.meta.budget_passed},
  };
  std::vector<std::string> warnings;
  if (!snapshot.meta.budget_passed) {
    warnings.push_back("masked_fraction_budget_exceeded");
  }
  const std::string grade = snapshot.meta.budget_passed ? "PASS" : "FAIL";
  auto cert = detail::BuildCalibrationCertificate(
      source_files, snapshot.meta.snapshot_id, up, "ThresholdBuilder", solver_params, grade,
      warnings, diag);
  doc_out.set_calibration(std::move(cert));
  return codec->Validate(doc_out, error_out);
}

bool WriteCandidateThresholdDocument(
    const muon::conditions::v3::ConditionDocument& doc,
    const std::string& out_file_or_dir,
    const std::string& out_candidate_overlay_db,
    std::int64_t valid_from_utc_ns,
    std::string& written_file_out,
    std::string& payload_sha256_out,
    std::string& error_out) {
  return detail::WriteCandidateDocumentAndOverlay(
      doc, out_file_or_dir, out_candidate_overlay_db, valid_from_utc_ns,
      doc.meta().detector_model, written_file_out, payload_sha256_out, error_out);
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

  const std::string csv_text = SerializeThresholdCsv(snapshot.channels);
  std::string format = "csv.v1";
  if (compress_zstd) {
    if (!CompressZstdStr(csv_text, payload_out, error_out)) return false;
    format = "csv.zst.v1";
  } else {
    payload_out = csv_text;
  }

  TriggerThresholdConfigMeta meta_copy = snapshot.meta;
  meta_copy.schema_version = 1;
  meta_copy.threshold_epoch_id = std::max<std::uint64_t>(1U, meta_copy.threshold_epoch_id);
  meta_copy.channel_count = static_cast<std::uint32_t>(snapshot.channels.size());
  meta_copy.payload_format = format;
  meta_copy.payload_sha256 = muon::edm::ComputeSha256Hex(payload_out);
  if (meta_copy.snapshot_id.empty()) {
    meta_copy.snapshot_id = MakeDefaultSnapshotId("th", meta_copy.created_at.utc_ns);
  }
  if (meta_copy.device_id.empty()) meta_copy.device_id = "muon-daq";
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
    error_out = "cannot export DAQ wire CSV from empty TriggerThresholdConfigSnapshot";
    return false;
  }
  std::ostringstream oss;
  oss << "adm,chip,ch,wire_threshold\n";
  for (const auto& e : snapshot.channels) {
    oss << static_cast<unsigned>(e.adm) << ',' << static_cast<unsigned>(e.chip) << ','
        << static_cast<unsigned>(e.ch) << ',' << e.wire_threshold << '\n';
  }
  csv_out = oss.str();
  return true;
}

bool LoadTriggerThresholdEntriesFromCsv(std::string_view csv_text,
                                        std::vector<ChannelThresholdEntry>& entries_out,
                                        std::string& error_out) {
  error_out.clear();
  entries_out.clear();
  std::istringstream iss{std::string(csv_text)};
  std::string line;
  bool checked_header = false;
  std::size_t row_idx = 0U;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line.front() == '#') continue;
    std::vector<std::string> row;
    std::stringstream ss(line);
    std::string cell;
    while (std::getline(ss, cell, ',')) row.push_back(cell);
    if (!checked_header) {
      checked_header = true;
      if (row == CanonicalThresholdCsvHeaders()) continue;
      error_out = "unexpected threshold CSV header";
      return false;
    }
    if (row.size() != 7U) {
      error_out = "malformed threshold CSV column count at row " + std::to_string(row_idx);
      return false;
    }
    std::int64_t adm = 0, chip = 0, ch = 0, wire = 0, abs_t = 0, masked = 0;
    if (!ParseInt64C(row[0], adm) || !ParseInt64C(row[1], chip) || !ParseInt64C(row[2], ch) ||
        !ParseInt64C(row[3], wire) || !ParseInt64C(row[4], abs_t) ||
        !ParseInt64C(row[5], masked)) {
      error_out = "malformed threshold CSV row " + std::to_string(row_idx);
      return false;
    }
    if (adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 127 || wire < 0 ||
        wire > static_cast<std::int64_t>(kMaxWireThreshold24) || abs_t < 0 ||
        abs_t > static_cast<std::int64_t>(kMaxWireThreshold24) ||
        (masked != 0 && masked != 1) || row[6].empty()) {
      error_out = "out-of-range threshold CSV row " + std::to_string(row_idx);
      return false;
    }
    ChannelThresholdEntry entry{};
    entry.adm = static_cast<std::uint8_t>(adm);
    entry.chip = static_cast<std::uint8_t>(chip);
    entry.ch = static_cast<std::uint8_t>(ch);
    entry.wire_threshold = static_cast<std::uint32_t>(wire);
    entry.abs_threshold = static_cast<std::uint32_t>(abs_t);
    entry.masked = (masked == 1);
    entry.reason = row[6];
    entries_out.push_back(std::move(entry));
    ++row_idx;
  }
  return checked_header;
}

bool LoadTriggerThresholdConfigFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    TriggerThresholdConfigSnapshot& out,
    std::string& error_out) {
  error_out.clear();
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
    if (!ParseHostTimestampJson(j.at("created_at"), meta.created_at, error_out)) return false;
    if (!ParseFirmwareConvention(j.at("firmware_convention").get<std::string>(),
                                 meta.firmware_convention)) {
      error_out = "invalid firmware_convention";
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

  const std::string actual_sha256 = muon::edm::ComputeSha256Hex(payload);
  if (actual_sha256 != meta.payload_sha256) {
    error_out = "TriggerThresholdConfig payload SHA-256 mismatch";
    return false;
  }

  std::string csv_text;
  if (meta.payload_format == "csv.zst.v1") {
    if (!DecompressZstdStr(payload, csv_text, error_out)) return false;
  } else if (meta.payload_format == "csv.v1") {
    csv_text.assign(payload.data(), payload.size());
  } else {
    error_out = "unsupported TriggerThresholdConfig payload_format: " + meta.payload_format;
    return false;
  }

  std::vector<ChannelThresholdEntry> entries;
  if (!LoadTriggerThresholdEntriesFromCsv(csv_text, entries, error_out)) return false;
  if (entries.size() != meta.channel_count) {
    error_out = "TriggerThresholdConfig channel_count metadata mismatch";
    return false;
  }

  out.meta = std::move(meta);
  out.channels = std::move(entries);
  return true;
}

}  // namespace muon::calibration
