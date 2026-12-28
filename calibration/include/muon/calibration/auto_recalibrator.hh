#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/v3/provider.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/qc/qc_types.hh"

namespace muon::calibration {

struct AutoRecalibrationOptions {
  std::string target_run_dir{};
  std::size_t max_target_segments{0U};
  std::string config_path{};
  std::string qc_profile_name{"open_sky_bench"};
  std::string qc_configs_dir{};
  std::string detector_model{};
  // Read-only v3 conditions DB / package inputs + staged overlay candidate output (ADR-029):
  std::string conditions_db_path{};
  std::string conditions_package_dir{};
  std::string out_candidate_overlay_db{};
  std::string out_candidate_dir{};
  std::optional<muon::conditions::v3::ConditionsBindingConfig> conditions_binding{};
  std::vector<std::int32_t> dut_layers{};
  bool has_mount_rotation_deg{false};
  std::array<double, 3> mount_rotation_deg{{0.0, 0.0, 0.0}};

  std::vector<std::string> calib_search_dirs{};
  std::size_t max_calib_segments{24U};
  std::size_t min_calib_tracks{200U};
  bool include_histograms{false};

  std::function<std::shared_ptr<muon::pipeline::IDataSource>(
      const muon::pipeline::SourceSpec&, std::string&)>
      source_factory{};
};

struct AutoRecalibrationReport {
  bool ok{false};
  bool recalibration_needed{false};
  bool recalibration_attempted{false};
  bool promoted{false};
  bool improved{false};
  bool rolled_back{false};
  std::string error{};

  bool need_pedestal{false};
  bool need_alignment{false};
  bool need_tuning{false};
  std::vector<std::string> trigger_checks{};

  std::string selected_baseline_source{};
  std::string selected_alignment_source{};
  std::string selected_tuning_source{};
  bool pedestal_published{false};
  std::int64_t pedestal_iov_id{0};
  std::string pedestal_sha256{};
  bool alignment_published{false};
  std::int64_t alignment_iov_id{0};
  std::string alignment_sha256{};
  std::uint64_t alignment_tracks_used{0U};
  bool tuning_published{false};
  std::int64_t tuning_iov_id{0};
  std::string tuning_sha256{};
  std::uint64_t tuning_tracks_used{0U};

  muon::qc::QcReport initial_qc{};
  muon::qc::QcReport final_qc{};
};

[[nodiscard]] AutoRecalibrationReport RunAutoRecalibration(
    const AutoRecalibrationOptions& opts);

[[nodiscard]] std::string AutoRecalibrationReportToJsonString(
    const AutoRecalibrationReport& report,
    bool include_histograms = false);

}  // namespace muon::calibration
