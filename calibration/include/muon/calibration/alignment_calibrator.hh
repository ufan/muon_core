#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/recon/cosmic_track_aligner.hh"

namespace muon::calibration {

struct AlignmentCalibrationOptions {
  std::vector<std::string> input_files{};
  std::string config_path{};
  std::string run_id{};
  std::string detector_model{};
  // Read-only v3 conditions binding inputs (--db always opened SQLITE_OPEN_READONLY).
  std::string conditions_db_path{};
  std::string conditions_package_dir{};
  std::vector<std::string> candidate_overlays{};
  std::vector<std::string> cli_overrides{};
  std::optional<muon::conditions::v3::ConditionsBindingConfig> conditions_binding{};

  std::vector<std::int32_t> dut_layers{};
  std::vector<std::int32_t> disabled_layers{};
  std::string hot_mask_spec{};
  double hot_strip_occupancy_limit{0.0};
  std::string clip_box{};
  bool has_mount_rotation_deg{false};
  std::array<double, 3> mount_rotation_deg{{0.0, 0.0, 0.0}};
  std::string trigger_reason{"manual_calibration"};
  std::int64_t valid_from_utc_ns{-1};
  std::size_t max_iterations{10U};
  std::size_t target_tracks{0U};

  // Stage-2 qualification gates & candidate outputs (never mutates live --db):
  std::size_t min_tracks_for_qualification{50U};
  double max_condition_number{1.0e6};
  std::string out_candidate_file_or_dir{};
  std::string out_candidate_overlay_db{};
  bool force_candidate{false};
  bool restrict_to_calib_core{true};
  bool enable_two_pass_refinement{true};
  bool from_base_survey{false};

  std::optional<muon::conditions::v3::PlanarAlignment> seed_alignment{};
  std::function<std::shared_ptr<muon::pipeline::IDataSource>(
      const muon::pipeline::SourceSpec&, std::string&)>
      source_factory{};
};

struct AlignmentCalibrationReport {
  bool ok{false};
  bool shadow_canary_passed{false};
  bool candidate_written{false};
  std::string written_file{};
  std::string blob_sha256{};
  std::string quality_grade{"FAIL"};
  std::vector<std::string> residual_warnings{};
  std::map<std::string, std::string> upstream_conditions{};
  std::size_t files_processed{0U};
  std::string stop_reason{"all_files_processed"};
  std::string error{};
  muon::recon::CosmicAlignmentSolution solution{};
  std::string payload_toml{};
};

// Shared calibration-scoped cosmic alignment driver:
// opens --db strictly SQLITE_OPEN_READONLY, enforces Stage-2 dataset qualification gates
// (`min_tracks_for_qualification` inside `calib_core` + `condition_number` observability +
// Shadow-Canary gate), builds a schema-validated `planar.alignment` ConditionDocument with
// ADR-029 `[calibration]` certificate, and optionally emits `.cond.toml` / `--out-candidate`.
[[nodiscard]] AlignmentCalibrationReport RunAlignmentCalibration(
    const AlignmentCalibrationOptions& opts);

}  // namespace muon::calibration
