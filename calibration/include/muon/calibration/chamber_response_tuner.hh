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

namespace muon::calibration {

struct ChamberResponseTuningOptions {
  std::vector<std::string> input_files{};
  std::vector<std::string> negative_control_files{};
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
  std::string profile_id{"tuned-profile"};
  std::string scorer_mode{"analytic_baseline"};
  std::int64_t valid_from_utc_ns{-1};

  // Stage-2 qualification & T5 health gates:
  std::uint64_t min_tracks_for_qualification{100U};
  double max_top_strip_occupancy{0.15};
  double min_tag_probe_eff{0.50};
  std::uint64_t min_tag_probe_tags{20U};
  double max_vertical_spike_fraction{0.15};

  std::string out_candidate_file_or_dir{};
  std::string out_candidate_overlay_db{};
  std::string out_alignment_file{};
  bool polish_alignment{true};
  bool force_candidate{false};

  std::function<std::shared_ptr<muon::pipeline::IDataSource>(
      const muon::pipeline::SourceSpec&, std::string&)>
      source_factory{};
};

struct ChamberPullDiagnostics {
  std::int32_t chamber_id{0};
  double mpv_charge_fc{0.0};
  double loo_pull_mad_x{1.0};
  double loo_pull_mad_y{1.0};
  double tag_probe_eff_x{1.0};
  double tag_probe_eff_y{1.0};
  muon::conditions::v3::ChamberApertures empirical_apertures{};
};

struct ChamberResponseTuningReport {
  bool ok{false};
  bool qualified{false};
  bool candidate_written{false};
  std::string written_file{};
  std::string blob_sha256{};
  std::string quality_grade{"FAIL"};
  std::string qualification_reason{"UNINITIALIZED"};
  std::vector<std::string> residual_warnings{};
  std::map<std::string, std::string> upstream_conditions{};

  std::uint64_t tracks_evaluated{0U};
  std::uint64_t neg_control_events{0U};
  std::uint64_t neg_control_fake_tracks{0U};
  double top_strip_occupancy{0.0};
  double min_tracker_tag_probe_eff{1.0};
  double vertical_spike_fraction{0.0};
  double pull_condition_number{1.0};
  std::string error{};

  muon::conditions::v3::PlanarChamberResponse response{};
  std::vector<ChamberPullDiagnostics> chamber_diagnostics{};
  std::string payload_toml{};
  bool alignment_polished{false};
  std::string alignment_written_file{};
  std::string alignment_blob_sha256{};
  std::string alignment_payload_toml{};
};

// Executes the 5-stage T1..T5 chamber-response tuning procedure on v3 ConditionsSlice /
// PlanarEffectiveGeometry, outputting a schema-validated `planar.chamber_response`
// ConditionDocument with full ADR-029 [calibration] certificate into `.cond.toml` / `--out-candidate`.
[[nodiscard]] ChamberResponseTuningReport RunChamberResponseTuning(
    const ChamberResponseTuningOptions& opts);

}  // namespace muon::calibration
