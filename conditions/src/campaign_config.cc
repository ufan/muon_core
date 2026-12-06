#include "muon/conditions/campaign_config.hh"

#include <fstream>
#include <locale>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>
#include <toml.hpp>

#include "muon/conditions/tabular_csv.hh"

namespace muon::conditions {
namespace {

constexpr std::string_view kCampaignConfigSchemaRelPath =
    "science/conditions/campaign_config.schema.json";

bool ParseDeploymentProfile(const std::string& s, DeploymentProfile& out) {
  if (s == "lab_bench") {
    out = DeploymentProfile::kLabBench;
    return true;
  }
  if (s == "field_tbm") {
    out = DeploymentProfile::kFieldTbm;
    return true;
  }
  if (s == "field_open_sky") {
    out = DeploymentProfile::kFieldOpenSky;
    return true;
  }
  if (s == "custom") {
    out = DeploymentProfile::kCustom;
    return true;
  }
  return false;
}

bool ParseFirmwareConvention(const std::string& s, FirmwareConvention& out) {
  if (s == "field_relative") {
    out = FirmwareConvention::kFieldRelative;
    return true;
  }
  if (s == "lab_absolute") {
    out = FirmwareConvention::kLabAbsolute;
    return true;
  }
  return false;
}

bool ParseHardwareThresholdPolicy(const std::string& s, HardwareThresholdPolicy& out) {
  if (s == "frozen") {
    out = HardwareThresholdPolicy::kFrozen;
    return true;
  }
  if (s == "safety_guard_only") {
    out = HardwareThresholdPolicy::kSafetyGuardOnly;
    return true;
  }
  if (s == "drift_trend") {
    out = HardwareThresholdPolicy::kDriftTrend;
    return true;
  }
  if (s == "rate_stabilized") {
    out = HardwareThresholdPolicy::kRateStabilized;
    return true;
  }
  return false;
}

bool ParseRethresholdPolicy(const std::string& s, RethresholdPolicy& out) {
  if (s == "frozen") {
    out = RethresholdPolicy::kFrozen;
    return true;
  }
  if (s == "drift_deadband") {
    out = RethresholdPolicy::kDriftDeadband;
    return true;
  }
  if (s == "monitor_only") {
    out = RethresholdPolicy::kMonitorOnly;
    return true;
  }
  return false;
}

bool ParseMotionPolicy(const std::string& s, MotionPolicy& out) {
  if (s == "split_run_on_move") {
    out = MotionPolicy::kSplitRunOnMove;
    return true;
  }
  if (s == "track_continuous_iov") {
    out = MotionPolicy::kTrackContinuousIov;
    return true;
  }
  return false;
}

bool ParseHotStripPolicy(const std::string& s, HotStripPolicy& out) {
  if (s == "alert_only") {
    out = HotStripPolicy::kAlertOnly;
    return true;
  }
  if (s == "bounded_mask_overlay") {
    out = HotStripPolicy::kBoundedMaskOverlay;
    return true;
  }
  return false;
}

bool ParseThresholdPreset(const std::string& s, ThresholdPreset& out) {
  if (s == "lab_3sigma") {
    out = ThresholdPreset::kLab3Sigma;
    return true;
  }
  if (s == "field_tbm_4sigma") {
    out = ThresholdPreset::kFieldTbm4Sigma;
    return true;
  }
  if (s == "custom") {
    out = ThresholdPreset::kCustom;
    return true;
  }
  return false;
}

bool ParseMicrophonicsMode(const std::string& s, MicrophonicsMode& out) {
  if (s == "record_and_tag") {
    out = MicrophonicsMode::kRecordAndTag;
    return true;
  }
  if (s == "dual_profile") {
    out = MicrophonicsMode::kDualProfile;
    return true;
  }
  if (s == "standby_vibration_backoff") {
    out = MicrophonicsMode::kStandbyVibrationBackoff;
    return true;
  }
  return false;
}

template <typename T>
void FillIfMissing(nlohmann::json& obj, const char* key, const T& val) {
  if (!obj.contains(key)) {
    obj[key] = val;
  }
}

void ExpandNamedThresholdPreset(nlohmann::json& root) {
  if (!root.is_object() || !root.contains("thresholds") || !root["thresholds"].is_object()) {
    return;
  }
  auto& th = root["thresholds"];
  if (!th.contains("preset") || !th["preset"].is_string()) {
    return;
  }
  const std::string preset = th["preset"].get<std::string>();
  if (preset == "lab_3sigma") {
    FillIfMissing(th, "k_sigma", 3.0);
    FillIfMissing(th, "min_delta_adc", 128);
    FillIfMissing(th, "max_delta_adc", 8192);
    FillIfMissing(th, "field_relative_mask_wire", 16384);
    FillIfMissing(th, "lab_absolute_mask_wire", 0);
    FillIfMissing(th, "drift_deadband_mean_adc", 40.0);
    FillIfMissing(th, "drift_deadband_sigma_ratio", 0.15);
  } else if (preset == "field_tbm_4sigma") {
    FillIfMissing(th, "k_sigma", 4.0);
    FillIfMissing(th, "min_delta_adc", 256);
    FillIfMissing(th, "max_delta_adc", 12288);
    FillIfMissing(th, "field_relative_mask_wire", 16384);
    FillIfMissing(th, "lab_absolute_mask_wire", 0);
    FillIfMissing(th, "drift_deadband_mean_adc", 40.0);
    FillIfMissing(th, "drift_deadband_sigma_ratio", 0.15);
  }
}

nlohmann::json CampaignConfigToJsonObject(const CampaignConfig& cfg) {
  nlohmann::json manual_masks = nlohmann::json::array();
  for (const auto& ch : cfg.thresholds.manual_mask_channels) {
    manual_masks.push_back({
        {"adm", ch.adm},
        {"chip", ch.chip},
        {"ch", ch.ch},
    });
  }

  return nlohmann::json{
      {"schema_version", cfg.schema_version},
      {"campaign_name", cfg.campaign_name},
      {"deployment_profile", ToString(cfg.deployment_profile)},
      {"firmware_convention", ToString(cfg.firmware_convention)},
      {"hardware_threshold_policy", ToString(cfg.hardware_threshold_policy)},
      {"rethreshold_policy", ToString(cfg.rethreshold_policy)},
      {"motion_policy", ToString(cfg.motion_policy)},
      {"hot_strip_policy", ToString(cfg.hot_strip_policy)},
      {"trigger",
       {
           {"fired_strips", cfg.trigger.fired_strips},
           {"trigger_layers", cfg.trigger.trigger_layers},
       }},
      {"thresholds",
       {
           {"preset", ToString(cfg.thresholds.preset)},
           {"k_sigma", cfg.thresholds.k_sigma},
           {"min_delta_adc", cfg.thresholds.min_delta_adc},
           {"max_delta_adc", cfg.thresholds.max_delta_adc},
           {"field_relative_mask_wire", cfg.thresholds.field_relative_mask_wire},
           {"lab_absolute_mask_wire", cfg.thresholds.lab_absolute_mask_wire},
           {"drift_deadband_mean_adc", cfg.thresholds.drift_deadband_mean_adc},
           {"drift_deadband_sigma_ratio", cfg.thresholds.drift_deadband_sigma_ratio},
           {"manual_mask_channels", std::move(manual_masks)},
       }},
      {"baseline_schedule",
       {
           {"startup_baseline", cfg.baseline_schedule.startup_baseline},
           {"interval_seconds", cfg.baseline_schedule.interval_seconds},
           {"duration_seconds", cfg.baseline_schedule.duration_seconds},
           {"min_frames_per_adm", cfg.baseline_schedule.min_frames_per_adm},
           {"cooldown_seconds", cfg.baseline_schedule.cooldown_seconds},
           {"max_deferral_seconds", cfg.baseline_schedule.max_deferral_seconds},
           {"max_deadtime_fraction", cfg.baseline_schedule.max_deadtime_fraction},
       }},
      {"health_budgets",
       {
           {"plane_warn_masked_frac", cfg.health_budgets.plane_warn_masked_frac},
           {"plane_max_masked_frac", cfg.health_budgets.plane_max_masked_frac},
           {"chi2_ndf_max", cfg.health_budgets.chi2_ndf_max},
           {"sigma_inflation_max_ratio", cfg.health_budgets.sigma_inflation_max_ratio},
       }},
      {"rate_bands",
       {
           {"abs_min_hz", cfg.rate_bands.abs_min_hz},
           {"abs_max_hz", cfg.rate_bands.abs_max_hz},
           {"canary_duration_seconds", cfg.rate_bands.canary_duration_seconds},
           {"relative_warn_ratio", cfg.rate_bands.relative_warn_ratio},
           {"runaway_hz", cfg.rate_bands.runaway_hz},
           {"runaway_hold_seconds", cfg.rate_bands.runaway_hold_seconds},
       }},
      {"microphonics",
       {
           {"policy", ToString(cfg.microphonics.policy)},
           {"coherent_strip_threshold", cfg.microphonics.coherent_strip_threshold},
           {"excavating_burst_rate_hz", cfg.microphonics.excavating_burst_rate_hz},
           {"excavating_enter_seconds", cfg.microphonics.excavating_enter_seconds},
           {"quiet_exit_seconds", cfg.microphonics.quiet_exit_seconds},
           {"excavating_k_sigma", cfg.microphonics.excavating_k_sigma},
           {"backoff_max_mb_per_s", cfg.microphonics.backoff_max_mb_per_s},
       }},
      {"control_lease",
       {
           {"manual_auto_revert_enabled", cfg.control_lease.manual_auto_revert_enabled},
           {"manual_auto_revert_seconds", cfg.control_lease.manual_auto_revert_seconds},
           {"lease_ttl_seconds", cfg.control_lease.lease_ttl_seconds},
       }},
      {"feedback_control",
       {
           {"ewma_alpha", cfg.feedback_control.ewma_alpha},
           {"cusum_slack_sigma", cfg.feedback_control.cusum_slack_sigma},
           {"cusum_threshold_sigma", cfg.feedback_control.cusum_threshold_sigma},
           {"settling_blank_seconds", cfg.feedback_control.settling_blank_seconds},
       }},
  };
}

bool ValidateCrossFieldInvariants(const CampaignConfig& cfg, std::string& error_out) {
  if (cfg.thresholds.min_delta_adc > cfg.thresholds.max_delta_adc) {
    error_out = "thresholds.min_delta_adc exceeds thresholds.max_delta_adc";
    return false;
  }
  if (cfg.health_budgets.plane_warn_masked_frac > cfg.health_budgets.plane_max_masked_frac) {
    error_out = "health_budgets.plane_warn_masked_frac exceeds plane_max_masked_frac";
    return false;
  }
  if (cfg.rate_bands.abs_min_hz > cfg.rate_bands.abs_max_hz) {
    error_out = "rate_bands.abs_min_hz exceeds rate_bands.abs_max_hz";
    return false;
  }
  if (cfg.rate_bands.abs_max_hz > cfg.rate_bands.runaway_hz) {
    error_out = "rate_bands.abs_max_hz exceeds rate_bands.runaway_hz";
    return false;
  }
  return true;
}

bool ParseValidatedJsonObject(const nlohmann::json& j,
                              CampaignConfig& out,
                              std::string& error_out) {
  CampaignConfig cfg{};
  try {
    cfg.schema_version = j.at("schema_version").get<int>();
    cfg.campaign_name = j.at("campaign_name").get<std::string>();

    if (!ParseDeploymentProfile(j.at("deployment_profile").get<std::string>(),
                                cfg.deployment_profile)) {
      error_out = "invalid deployment_profile";
      return false;
    }
    if (!ParseFirmwareConvention(j.at("firmware_convention").get<std::string>(),
                                 cfg.firmware_convention)) {
      error_out = "invalid firmware_convention";
      return false;
    }
    if (!ParseHardwareThresholdPolicy(
            j.value("hardware_threshold_policy", std::string("frozen")),
            cfg.hardware_threshold_policy)) {
      error_out = "invalid hardware_threshold_policy";
      return false;
    }
    if (!ParseRethresholdPolicy(j.value("rethreshold_policy", std::string("frozen")),
                                cfg.rethreshold_policy)) {
      error_out = "invalid rethreshold_policy";
      return false;
    }
    // Synchronize legacy rethreshold_policy <-> hardware_threshold_policy when only one is given.
    if (j.contains("rethreshold_policy") && !j.contains("hardware_threshold_policy")) {
      cfg.hardware_threshold_policy =
          (cfg.rethreshold_policy == RethresholdPolicy::kDriftDeadband)
              ? HardwareThresholdPolicy::kDriftTrend
              : HardwareThresholdPolicy::kFrozen;
    } else if (j.contains("hardware_threshold_policy") && !j.contains("rethreshold_policy")) {
      cfg.rethreshold_policy =
          (cfg.hardware_threshold_policy == HardwareThresholdPolicy::kDriftTrend ||
           cfg.hardware_threshold_policy == HardwareThresholdPolicy::kRateStabilized)
              ? RethresholdPolicy::kDriftDeadband
              : RethresholdPolicy::kFrozen;
    }
    if (!ParseMotionPolicy(j.value("motion_policy", std::string("split_run_on_move")),
                           cfg.motion_policy)) {
      error_out = "invalid motion_policy";
      return false;
    }
    if (!ParseHotStripPolicy(j.value("hot_strip_policy", std::string("bounded_mask_overlay")),
                             cfg.hot_strip_policy)) {
      error_out = "invalid hot_strip_policy";
      return false;
    }

    const auto& trig = j.at("trigger");
    cfg.trigger.fired_strips = trig.at("fired_strips").get<std::uint32_t>();
    cfg.trigger.trigger_layers = trig.at("trigger_layers").get<std::uint32_t>();

    const auto& th = j.at("thresholds");
    if (!ParseThresholdPreset(th.at("preset").get<std::string>(), cfg.thresholds.preset)) {
      error_out = "invalid thresholds.preset";
      return false;
    }
    cfg.thresholds.k_sigma = th.at("k_sigma").get<double>();
    cfg.thresholds.min_delta_adc = th.at("min_delta_adc").get<std::uint32_t>();
    cfg.thresholds.max_delta_adc = th.at("max_delta_adc").get<std::uint32_t>();
    cfg.thresholds.field_relative_mask_wire =
        th.value("field_relative_mask_wire", static_cast<std::uint32_t>(16384));
    cfg.thresholds.lab_absolute_mask_wire =
        th.value("lab_absolute_mask_wire", static_cast<std::uint32_t>(0));
    cfg.thresholds.drift_deadband_mean_adc = th.value("drift_deadband_mean_adc", 40.0);
    cfg.thresholds.drift_deadband_sigma_ratio = th.value("drift_deadband_sigma_ratio", 0.15);
    cfg.thresholds.manual_mask_channels.clear();
    if (th.contains("manual_mask_channels")) {
      for (const auto& item : th.at("manual_mask_channels")) {
        ChannelAddress addr{};
        addr.adm = static_cast<std::uint8_t>(item.at("adm").get<std::uint32_t>());
        addr.chip = static_cast<std::uint8_t>(item.at("chip").get<std::uint32_t>());
        addr.ch = static_cast<std::uint8_t>(item.at("ch").get<std::uint32_t>());
        cfg.thresholds.manual_mask_channels.push_back(addr);
      }
    }

    const auto& bs = j.at("baseline_schedule");
    cfg.baseline_schedule.startup_baseline = bs.at("startup_baseline").get<bool>();
    cfg.baseline_schedule.interval_seconds = bs.at("interval_seconds").get<std::uint32_t>();
    cfg.baseline_schedule.duration_seconds = bs.at("duration_seconds").get<std::uint32_t>();
    cfg.baseline_schedule.min_frames_per_adm = bs.at("min_frames_per_adm").get<std::uint32_t>();
    cfg.baseline_schedule.cooldown_seconds = bs.at("cooldown_seconds").get<std::uint32_t>();
    cfg.baseline_schedule.max_deferral_seconds =
        bs.value("max_deferral_seconds", static_cast<std::uint32_t>(3600));
    cfg.baseline_schedule.max_deadtime_fraction = bs.at("max_deadtime_fraction").get<double>();

    const auto& hb = j.at("health_budgets");
    cfg.health_budgets.plane_warn_masked_frac = hb.at("plane_warn_masked_frac").get<double>();
    cfg.health_budgets.plane_max_masked_frac = hb.at("plane_max_masked_frac").get<double>();
    cfg.health_budgets.chi2_ndf_max = hb.at("chi2_ndf_max").get<double>();
    cfg.health_budgets.sigma_inflation_max_ratio =
        hb.at("sigma_inflation_max_ratio").get<double>();

    const auto& rb = j.at("rate_bands");
    cfg.rate_bands.abs_min_hz = rb.at("abs_min_hz").get<double>();
    cfg.rate_bands.abs_max_hz = rb.at("abs_max_hz").get<double>();
    cfg.rate_bands.canary_duration_seconds = rb.at("canary_duration_seconds").get<std::uint32_t>();
    cfg.rate_bands.relative_warn_ratio = rb.at("relative_warn_ratio").get<double>();
    cfg.rate_bands.runaway_hz = rb.at("runaway_hz").get<double>();
    cfg.rate_bands.runaway_hold_seconds = rb.at("runaway_hold_seconds").get<std::uint32_t>();

    const auto& mp = j.at("microphonics");
    if (!ParseMicrophonicsMode(mp.at("policy").get<std::string>(), cfg.microphonics.policy)) {
      error_out = "invalid microphonics.policy";
      return false;
    }
    cfg.microphonics.coherent_strip_threshold =
        mp.at("coherent_strip_threshold").get<std::uint32_t>();
    cfg.microphonics.excavating_burst_rate_hz = mp.value("excavating_burst_rate_hz", 5.0);
    cfg.microphonics.excavating_enter_seconds =
        mp.at("excavating_enter_seconds").get<std::uint32_t>();
    cfg.microphonics.quiet_exit_seconds = mp.at("quiet_exit_seconds").get<std::uint32_t>();
    cfg.microphonics.excavating_k_sigma = mp.value("excavating_k_sigma", 5.0);
    cfg.microphonics.backoff_max_mb_per_s = mp.value("backoff_max_mb_per_s", 2.0);

    const auto& cl = j.at("control_lease");
    cfg.control_lease.manual_auto_revert_enabled = cl.at("manual_auto_revert_enabled").get<bool>();
    cfg.control_lease.manual_auto_revert_seconds =
        cl.at("manual_auto_revert_seconds").get<std::uint32_t>();
    cfg.control_lease.lease_ttl_seconds = cl.at("lease_ttl_seconds").get<std::uint32_t>();

    if (j.contains("feedback_control")) {
      const auto& fc = j.at("feedback_control");
      cfg.feedback_control.ewma_alpha = fc.value("ewma_alpha", 0.05);
      cfg.feedback_control.cusum_slack_sigma = fc.value("cusum_slack_sigma", 0.5);
      cfg.feedback_control.cusum_threshold_sigma = fc.value("cusum_threshold_sigma", 5.0);
      cfg.feedback_control.settling_blank_seconds =
          fc.value("settling_blank_seconds", static_cast<std::uint32_t>(60));
    }
  } catch (const std::exception& ex) {
    error_out = std::string("failed decoding CampaignConfig fields: ") + ex.what();
    return false;
  }

  if (!ValidateCrossFieldInvariants(cfg, error_out)) {
    return false;
  }

  cfg.canonical_json = SerializeCampaignConfigToCanonicalJson(cfg);
  cfg.content_sha256 = ComputeSha256Hex(cfg.canonical_json);
  out = std::move(cfg);
  return true;
}

bool ReadWholeFile(const std::string& path, std::string& out, std::string& error_out) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "failed to open file: " + path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (!ifs.good() && !ifs.eof()) {
    error_out = "failed reading file: " + path;
    return false;
  }
  out = oss.str();
  return true;
}

}  // namespace

const char* ToString(DeploymentProfile v) noexcept {
  switch (v) {
    case DeploymentProfile::kLabBench:
      return "lab_bench";
    case DeploymentProfile::kFieldTbm:
      return "field_tbm";
    case DeploymentProfile::kFieldOpenSky:
      return "field_open_sky";
    case DeploymentProfile::kCustom:
      return "custom";
  }
  return "custom";
}

const char* ToString(FirmwareConvention v) noexcept {
  switch (v) {
    case FirmwareConvention::kFieldRelative:
      return "field_relative";
    case FirmwareConvention::kLabAbsolute:
      return "lab_absolute";
  }
  return "lab_absolute";
}

const char* ToString(HardwareThresholdPolicy v) noexcept {
  switch (v) {
    case HardwareThresholdPolicy::kFrozen:
      return "frozen";
    case HardwareThresholdPolicy::kSafetyGuardOnly:
      return "safety_guard_only";
    case HardwareThresholdPolicy::kDriftTrend:
      return "drift_trend";
    case HardwareThresholdPolicy::kRateStabilized:
      return "rate_stabilized";
  }
  return "frozen";
}

const char* ToString(RethresholdPolicy v) noexcept {
  switch (v) {
    case RethresholdPolicy::kFrozen:
      return "frozen";
    case RethresholdPolicy::kDriftDeadband:
      return "drift_deadband";
    case RethresholdPolicy::kMonitorOnly:
      return "monitor_only";
  }
  return "frozen";
}

const char* ToString(MotionPolicy v) noexcept {
  switch (v) {
    case MotionPolicy::kSplitRunOnMove:
      return "split_run_on_move";
    case MotionPolicy::kTrackContinuousIov:
      return "track_continuous_iov";
  }
  return "split_run_on_move";
}

const char* ToString(HotStripPolicy v) noexcept {
  switch (v) {
    case HotStripPolicy::kAlertOnly:
      return "alert_only";
    case HotStripPolicy::kBoundedMaskOverlay:
      return "bounded_mask_overlay";
  }
  return "bounded_mask_overlay";
}

const char* ToString(ThresholdPreset v) noexcept {
  switch (v) {
    case ThresholdPreset::kLab3Sigma:
      return "lab_3sigma";
    case ThresholdPreset::kFieldTbm4Sigma:
      return "field_tbm_4sigma";
    case ThresholdPreset::kCustom:
      return "custom";
  }
  return "custom";
}

const char* ToString(MicrophonicsMode v) noexcept {
  switch (v) {
    case MicrophonicsMode::kRecordAndTag:
      return "record_and_tag";
    case MicrophonicsMode::kDualProfile:
      return "dual_profile";
    case MicrophonicsMode::kStandbyVibrationBackoff:
      return "standby_vibration_backoff";
  }
  return "record_and_tag";
}

std::string SerializeCampaignConfigToCanonicalJson(const CampaignConfig& config) {
  return CampaignConfigToJsonObject(config).dump();
}

CampaignConfig MakeDefaultLab3SigmaConfig() {
  CampaignConfig cfg{};
  cfg.schema_version = 1;
  cfg.campaign_name = "lab_3sigma_default";
  cfg.deployment_profile = DeploymentProfile::kLabBench;
  cfg.firmware_convention = FirmwareConvention::kLabAbsolute;
  cfg.hardware_threshold_policy = HardwareThresholdPolicy::kFrozen;
  cfg.rethreshold_policy = RethresholdPolicy::kFrozen;
  cfg.motion_policy = MotionPolicy::kSplitRunOnMove;
  cfg.hot_strip_policy = HotStripPolicy::kBoundedMaskOverlay;

  cfg.trigger.fired_strips = 2;
  cfg.trigger.trigger_layers = 3;

  cfg.thresholds.preset = ThresholdPreset::kLab3Sigma;
  cfg.thresholds.k_sigma = 3.0;
  cfg.thresholds.min_delta_adc = 128;
  cfg.thresholds.max_delta_adc = 8192;
  cfg.thresholds.field_relative_mask_wire = 16384;
  cfg.thresholds.lab_absolute_mask_wire = 0;
  cfg.thresholds.drift_deadband_mean_adc = 40.0;
  cfg.thresholds.drift_deadband_sigma_ratio = 0.15;
  cfg.thresholds.manual_mask_channels.clear();

  cfg.baseline_schedule.startup_baseline = true;
  cfg.baseline_schedule.interval_seconds = 3600;
  cfg.baseline_schedule.duration_seconds = 10;
  cfg.baseline_schedule.min_frames_per_adm = 500;
  cfg.baseline_schedule.cooldown_seconds = 300;
  cfg.baseline_schedule.max_deferral_seconds = 3600;
  cfg.baseline_schedule.max_deadtime_fraction = 0.02;

  cfg.health_budgets.plane_warn_masked_frac = 0.05;
  cfg.health_budgets.plane_max_masked_frac = 0.15;
  cfg.health_budgets.chi2_ndf_max = 10.0;
  cfg.health_budgets.sigma_inflation_max_ratio = 2.0;

  cfg.rate_bands.abs_min_hz = 0.5;
  cfg.rate_bands.abs_max_hz = 200.0;
  cfg.rate_bands.canary_duration_seconds = 20;
  cfg.rate_bands.relative_warn_ratio = 3.0;
  cfg.rate_bands.runaway_hz = 500.0;
  cfg.rate_bands.runaway_hold_seconds = 30;

  cfg.microphonics.policy = MicrophonicsMode::kRecordAndTag;
  cfg.microphonics.coherent_strip_threshold = 48;
  cfg.microphonics.excavating_burst_rate_hz = 5.0;
  cfg.microphonics.excavating_enter_seconds = 10;
  cfg.microphonics.quiet_exit_seconds = 60;
  cfg.microphonics.excavating_k_sigma = 5.0;
  cfg.microphonics.backoff_max_mb_per_s = 2.0;

  cfg.control_lease.manual_auto_revert_enabled = false;
  cfg.control_lease.manual_auto_revert_seconds = 0;
  cfg.control_lease.lease_ttl_seconds = 300;

  cfg.canonical_json = SerializeCampaignConfigToCanonicalJson(cfg);
  cfg.content_sha256 = ComputeSha256Hex(cfg.canonical_json);
  return cfg;
}

CampaignConfig MakeDefaultFieldTbm4SigmaConfig() {
  CampaignConfig cfg = MakeDefaultLab3SigmaConfig();
  cfg.campaign_name = "field_tbm_4sigma_default";
  cfg.deployment_profile = DeploymentProfile::kFieldTbm;
  cfg.firmware_convention = FirmwareConvention::kFieldRelative;
  cfg.motion_policy = MotionPolicy::kTrackContinuousIov;

  cfg.thresholds.preset = ThresholdPreset::kFieldTbm4Sigma;
  cfg.thresholds.k_sigma = 4.0;
  cfg.thresholds.min_delta_adc = 256;
  cfg.thresholds.max_delta_adc = 12288;

  cfg.baseline_schedule.interval_seconds = 14400;
  cfg.baseline_schedule.duration_seconds = 15;
  cfg.baseline_schedule.min_frames_per_adm = 1000;
  cfg.baseline_schedule.cooldown_seconds = 600;
  cfg.baseline_schedule.max_deadtime_fraction = 0.01;

  cfg.rate_bands.abs_min_hz = 0.05;
  cfg.rate_bands.abs_max_hz = 100.0;
  cfg.rate_bands.canary_duration_seconds = 30;
  cfg.rate_bands.runaway_hz = 300.0;

  cfg.microphonics.quiet_exit_seconds = 120;

  cfg.control_lease.manual_auto_revert_enabled = true;
  cfg.control_lease.manual_auto_revert_seconds = 1800;
  cfg.control_lease.lease_ttl_seconds = 60;

  cfg.canonical_json = SerializeCampaignConfigToCanonicalJson(cfg);
  cfg.content_sha256 = ComputeSha256Hex(cfg.canonical_json);
  return cfg;
}

bool LoadCampaignConfigFromJsonString(std::string_view json_text,
                                      const SchemaValidator* validator,
                                      CampaignConfig& out,
                                      std::string& error_out) {
  error_out.clear();
  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(json_text.begin(), json_text.end());
  } catch (const std::exception& ex) {
    error_out = std::string("CampaignConfig JSON parse error: ") + ex.what();
    return false;
  }

  ExpandNamedThresholdPreset(parsed);
  if (validator != nullptr) {
    const std::string expanded_json = parsed.dump();
    if (!validator->ValidateJsonString(kCampaignConfigSchemaRelPath, expanded_json, error_out)) {
      return false;
    }
  }

  return ParseValidatedJsonObject(parsed, out, error_out);
}

bool LoadCampaignConfigFromJsonString(std::string_view json_text,
                                      const SchemaValidator& validator,
                                      CampaignConfig& out,
                                      std::string& error_out) {
  return LoadCampaignConfigFromJsonString(json_text, &validator, out, error_out);
}

bool LoadCampaignConfigFromTomlString(std::string_view toml_text,
                                      const SchemaValidator& validator,
                                      CampaignConfig& out,
                                      std::string& error_out) {
  error_out.clear();
  std::string json_text;
  try {
    const toml::table tbl = toml::parse(toml_text);
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << toml::json_formatter{tbl};
    json_text = oss.str();
  } catch (const toml::parse_error& ex) {
    std::ostringstream oss;
    oss << "CampaignConfig TOML parse error: " << ex.description() << " (line "
        << ex.source().begin.line << ", col " << ex.source().begin.column << ")";
    error_out = oss.str();
    return false;
  } catch (const std::exception& ex) {
    error_out = std::string("CampaignConfig TOML conversion error: ") + ex.what();
    return false;
  }

  return LoadCampaignConfigFromJsonString(json_text, validator, out, error_out);
}

bool LoadCampaignConfigFromJsonFile(const std::string& path,
                                    const SchemaValidator& validator,
                                    CampaignConfig& out,
                                    std::string& error_out) {
  std::string text;
  if (!ReadWholeFile(path, text, error_out)) {
    return false;
  }
  return LoadCampaignConfigFromJsonString(text, validator, out, error_out);
}

bool LoadCampaignConfigFromTomlFile(const std::string& path,
                                    const SchemaValidator& validator,
                                    CampaignConfig& out,
                                    std::string& error_out) {
  std::string text;
  if (!ReadWholeFile(path, text, error_out)) {
    return false;
  }
  return LoadCampaignConfigFromTomlString(text, validator, out, error_out);
}

}  // namespace muon::conditions
