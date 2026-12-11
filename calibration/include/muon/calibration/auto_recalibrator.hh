#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/qc/qc_types.hh"

namespace muon::calib {

struct AutoRecalibrationOptions {
  std::string target_run_dir{};
  std::size_t max_target_segments{0U};  // 0 = all files in target_run_dir
  std::string config_path{};
  std::string qc_profile_name{"open_sky_bench"};
  std::string qc_configs_dir{};
  std::string site_config_dir{};
  std::string detector_model{};
  std::string conditions_db_dir{};
  std::string contracts_dir{};
  std::vector<std::int8_t> dut_layers{};
  bool has_mount_rotation_deg{false};
  std::array<double, 3> mount_rotation_deg{{0.0, 0.0, 0.0}};

  // Candidate archive search directories (e.g. station archive root, device_X/run/Y, testbench/).
  // Target directory, its parent, and its grandparent are also searched automatically when local.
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

  // Diagnosis flags derived from initial_qc findings:
  bool need_pedestal{false};
  bool need_alignment{false};
  bool need_tuning{false};
  std::vector<std::string> trigger_checks{};

  // Discovered archive sources & published IOV provenance:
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

// Closed-loop offline/field auto-recalibration engine:
//   1. Evaluates `Muon::Qc` on `target_run_dir`.
//   2. If `usability_status == RECALIBRATION_NEEDED`, diagnoses which conditions (`pedestal`,
//      `detector_alignment`, `layer_tuning_profile`) are missing or drifted.
//   3. Discovers suitable companion calibration datasets (`0x0F` baseline captures and
//      high-statistics quiet cosmic runs from the same physical installation epoch) across
//      `calib_search_dirs` + ancestor archive directories.
//   4. Runs Shadow-Canary-gated 2-pass `RunAlignmentCalibration`, `BaselineExtractor`, and
//      `RunOfflineLayerParameterTuning`, publishing qualified IOVs to `conditions_db_dir` with
//      snapshot rollback protection if post-recalibration QC regresses.
[[nodiscard]] AutoRecalibrationReport RunAutoRecalibration(
    const AutoRecalibrationOptions& opts);

// Serializes an AutoRecalibrationReport (including embedded before/after QC summaries and
// calibration provenance) to pretty-printed JSON.
[[nodiscard]] std::string AutoRecalibrationReportToJsonString(
    const AutoRecalibrationReport& report,
    bool include_histograms = false);

}  // namespace muon::calib
