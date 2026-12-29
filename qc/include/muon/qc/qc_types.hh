#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/conditions/v3/exposure.hh"
#include "muon/pipeline/node_metrics.hh"

namespace muon::qc {

enum class QcSeverity : std::uint8_t {
  kPass = 0,
  kInfo = 1,
  kWarn = 2,
  kFail = 3,
  kInconclusiveLowStats = 4,
};

[[nodiscard]] inline const char* QcSeverityName(QcSeverity s) noexcept {
  switch (s) {
    case QcSeverity::kPass:
      return "PASS";
    case QcSeverity::kInfo:
      return "INFO";
    case QcSeverity::kWarn:
      return "WARN";
    case QcSeverity::kFail:
      return "FAIL";
    case QcSeverity::kInconclusiveLowStats:
      return "INCONCLUSIVE_LOW_STATS";
  }
  return "INFO";
}

// Self-describing operational run usability status (ADR-021 §5 & telemetry.proto).
enum class UsabilityStatus : std::uint8_t {
  kScienceReady = 0,
  kRecalibrationNeeded = 1,
  kDegradedUsable = 2,
  kRejectUnusable = 3,
  kInconclusiveLowStats = 4,
};

[[nodiscard]] inline const char* UsabilityStatusName(UsabilityStatus s) noexcept {
  switch (s) {
    case UsabilityStatus::kScienceReady:
      return "SCIENCE_READY";
    case UsabilityStatus::kRecalibrationNeeded:
      return "RECALIBRATION_NEEDED";
    case UsabilityStatus::kDegradedUsable:
      return "DEGRADED_USABLE";
    case UsabilityStatus::kRejectUnusable:
      return "REJECT_UNUSABLE";
    case UsabilityStatus::kInconclusiveLowStats:
      return "INCONCLUSIVE_LOW_STATS";
  }
  return "INCONCLUSIVE_LOW_STATS";
}

struct QcCheckFinding {
  std::string component_id{};
  std::string check_id{};
  QcSeverity severity{QcSeverity::kPass};
  double observed_value{0.0};
  std::string threshold_expr{};
  std::string message{};
};

struct PlaneEfficiencySummary {
  std::int32_t layer{0};
  char axis{'X'};
  std::string plane_name{};
  std::uint64_t tags_2d{0U};
  double raw_eff_2d{0.0};
  double acc_prob_2d{0.0};
  double net_eff_2d{0.0};
  double stat_err_2d{0.0};
  std::uint64_t tags_single_axis{0U};
  double raw_eff_single_axis{0.0};
  double acc_prob_single_axis{0.0};
  double net_eff_single_axis{0.0};
  double stat_err_single_axis{0.0};
};

struct LayerPullSummary {
  std::int32_t layer{0};
  std::uint64_t entries_x{0U};
  std::uint64_t entries_y{0U};
  double pull_mean_x{0.0};
  double pull_mean_y{0.0};
  double pull_mad_sigma_x{1.0};
  double pull_mad_sigma_y{1.0};
  double res_mean_x_mm{0.0};
  double res_mean_y_mm{0.0};
  double rot_shear_x_per_m{0.0};
};

struct DutCalibrationSummary {
  std::int32_t layer{0};
  std::string variant_id{};
  std::uint64_t fiducial_tracks{0U};
  std::uint64_t matched_2d{0U};
  std::uint64_t sideband_2d{0U};
  double raw_eff_2d{0.0};
  double acc_prob_2d{0.0};
  double eff_2d{0.0};
  double eff_2d_err{0.0};
  std::uint64_t matched_x{0U};
  std::uint64_t sideband_x{0U};
  double eff_x{0.0};
  double eff_x_err{0.0};
  std::uint64_t matched_y{0U};
  std::uint64_t sideband_y{0U};
  double eff_y{0.0};
  double eff_y_err{0.0};
  double res_mean_x_mm{0.0};
  double res_mean_y_mm{0.0};
  double sigma_res_x_mm{0.0};
  double sigma_res_y_mm{0.0};
  double sigma_tele_x_mm{0.0};
  double sigma_tele_y_mm{0.0};
  double sigma_dut_x_mm{0.0};
  double sigma_dut_y_mm{0.0};
  double mean_cluster_width_x{0.0};
  double mean_cluster_width_y{0.0};
  double mpv_charge_x_fc{0.0};
  double mpv_charge_y_fc{0.0};
  double uniformity_2d_cv{0.0};
  double uniformity_2d_min_cell_eff{0.0};
  std::uint32_t dead_strips_x{0U};
  std::uint32_t dead_strips_y{0U};
  std::uint32_t hot_strips_x{0U};
  std::uint32_t hot_strips_y{0U};
};

struct HotStripEntry {
  std::int8_t layer{-1};
  char axis{'-'};
  std::int32_t strip{-1};
  std::uint64_t count{0U};
  double occupancy{0.0};
  std::int16_t adm{-1};
  std::int16_t chip{-1};
  std::int16_t ch{-1};
};

struct QcProfile {
  std::string profile_id{"open_sky_bench"};
  std::string description{"Default open-sky / lab bench QC profile"};

  // Statistical floors preventing shot-noise false failures on micro-runs:
  std::uint64_t min_events_qc{200U};
  std::uint64_t min_tracks_qc{100U};
  std::uint64_t min_tags_efficiency{30U};

  // Plane balance & strip occupancy bounds:
  double min_plane_balance_ratio{0.55};
  double reject_plane_balance_ratio{0.25};
  bool area_normalize_plane_balance{true};
  double max_top_strip_occupancy{0.15};
  double max_ped_fallback_fraction{0.01};

  // Full-plane fraction, MIP charge & tracking bounds:
  double min_full_plane_fraction{0.65};
  double reject_full_plane_fraction{0.35};
  double max_rmse_p90_mm{2.5};
  double min_ontrack_charge_mpv_fc{15.0};
  double max_ontrack_charge_mpv_fc{220.0};

  // Unbiased Tag-and-Probe efficiency bounds:
  bool enable_tag_and_probe{true};
  double min_eff_2d_science{0.80};
  double min_eff_2d_degraded{0.55};
  double min_eff_2d_active_layer{0.25};
  double min_eff_single_axis_science{0.88};

  // Studentized pull & alignment residual bounds:
  bool enable_pull_and_alignment_qc{true};
  double max_abs_pull_mean{0.12};
  double min_pull_mad_sigma{0.80};
  double max_pull_mad_sigma{1.25};
  double max_abs_align_residual_mm{0.20};

  // Angular acceptance bounds (disabled for underground/tunnel overburden profiles):
  bool enable_angular_tvd_check{true};
  double max_angular_tvd_vs_cos2{0.18};
  double reject_angular_tvd_vs_cos2{0.40};

  // Reference-telescope + DUT calibration bench bounds (active when geometry has DUT layers):
  bool enable_dut_calibration_qc{true};
  double dut_match_radius_mm{0.0};  // 0 = auto from pitch/geometry
  double dut_min_eff_2d{0.80};
  double dut_degraded_eff_2d{0.50};
  double dut_max_abs_res_mean_mm{0.50};

  // Optional explicit list of enabled component IDs (empty = all registered built-ins).
  std::vector<std::string> enabled_components{};
};

struct QcReport {
  std::string profile_id{"open_sky_bench"};
  std::string run_id{};
  std::string run_dir{};
  std::uint64_t geometry_epoch_id{1U};
  std::size_t segments_checked{0U};

  UsabilityStatus usability_status{UsabilityStatus::kInconclusiveLowStats};
  bool overall_pass{false};

  std::uint64_t events_evaluated{0U};
  std::uint64_t clusters_evaluated{0U};
  std::uint64_t tracks_total{0U};
  std::uint64_t tracks_full_planes{0U};
  std::uint64_t tracks_missing_plane{0U};
  std::uint64_t tracks_tier1_tight{0U};
  std::uint64_t tracks_tier2_mva{0U};
  std::uint64_t tracks_tier2_guarded{0U};
  double full_plane_fraction{0.0};

  std::unordered_map<std::string, std::uint64_t> plane_clusters{};
  double plane_min_max_ratio{0.0};
  double top_strip_occupancy{0.0};
  double rmse_p50_mm{0.0};
  double rmse_p90_mm{0.0};
  double rmse_p99_mm{0.0};
  double theta_p50_deg{0.0};
  double angular_tvd_vs_cos2{0.0};
  double chi2_median{0.0};
  double chi2_pvalue_tvd{0.0};

  // On-track cluster charge & ADAS1128 single-strip negative-rail clipping diagnostics:
  std::uint64_t on_track_charge_entries{0U};
  std::uint64_t on_track_adc_clip_entries{0U};
  double on_track_adc_clip_fraction{0.0};
  double on_track_charge_mpv_fc{0.0};

  // Active tracker geometry summary for online acceptance/reference overlays:
  double detector_aperture_x_mm{0.0};
  double detector_aperture_y_mm{0.0};
  double detector_lever_arm_z_mm{0.0};
  double detector_pitch_tilt_deg{0.0};
  double adc_clip_charge_fc{0.0};
  std::uint32_t observed_adc_gain_code_f{0U};
  std::uint64_t reg0_gain_mismatch_digis{0U};

  // Backward-compatible legacy 4 boolean gates:
  bool plane_balance_ok{false};
  bool six_plane_fraction_ok{false};
  bool hot_strip_ok{false};
  bool angular_tvd_ok{true};

  std::vector<PlaneEfficiencySummary> plane_efficiencies{};
  std::vector<LayerPullSummary> layer_pulls{};
  std::vector<DutCalibrationSummary> dut_calibrations{};
  std::vector<HotStripEntry> hot_strips{};
  std::vector<QcCheckFinding> findings{};
  std::vector<muon::conditions::v3::ExposureEpochSummary> exposure_epochs{};
  std::vector<muon::pipeline::ExportedHist1D> histograms_1d{};
  std::vector<muon::pipeline::ExportedHist2D> histograms_2d{};
};

// Loads a declarative QC profile from a TOML file or built-in preset name
// ("field_target" | "open_sky_bench" | "tunnel_quiet" | "tunnel_excavating" | "canary_fast" |
//  "mixed_testbench" | "dut_calibration_bench").
[[nodiscard]] bool LoadQcProfile(std::string_view name_or_path,
                                 QcProfile& out,
                                 std::string& error_out,
                                 std::string_view configs_root = {});

// Serializes a QcReport to JSON, preserving all 21 legacy muon-pipe qc keys plus new
// findings, tag_and_probe_efficiency, pull_statistics, and optional histogram summaries.
[[nodiscard]] std::string QcReportToJsonString(const QcReport& report,
                                               bool include_histograms = false);

}  // namespace muon::qc
