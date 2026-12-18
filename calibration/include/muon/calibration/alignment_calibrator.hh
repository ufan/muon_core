#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "muon/conditions/detector_alignment.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/recon/cosmic_track_aligner.hh"

namespace muon::calib {

struct AlignmentCalibrationOptions {
  std::vector<std::string> input_files{};
  std::string config_path{};
  std::string site_config_dir{};
  std::string detector_model{};
  std::string conditions_db_dir{};
  std::string contracts_dir{};
  std::vector<std::int8_t> dut_layers{};
  std::vector<std::int8_t> disabled_layers{};
  std::string hot_mask_spec{};
  double hot_strip_occupancy_limit{0.0};
  std::string clip_box{};
  bool has_mount_rotation_deg{false};
  std::array<double, 3> mount_rotation_deg{{0.0, 0.0, 0.0}};
  std::string trigger_reason{"manual_calibration"};
  std::string iov_tag{muon::conditions::kDetectorAlignmentDefaultTag};
  std::int64_t valid_from_utc_ns{-1};  // <0 defaults to now(); >=0 (including 0) honored literally
  std::size_t max_iterations{10U};
  std::size_t target_tracks{0U};  // 0 = process all input_files; >0 = stop early once reached
  bool publish_conditions{false};
  bool force_publish{false};
  bool restrict_to_calib_core{true};
  bool enable_two_pass_refinement{true};
  // Optional coarse alignment seed (e.g. from a companion nominal-gain epoch reference run)
  // to skip unaligned Pass-1 search and perform fine closest-inlier refinement directly.
  std::optional<muon::conditions::DetectorAlignmentPayload> seed_alignment{};
  std::function<std::shared_ptr<muon::pipeline::IDataSource>(
      const muon::pipeline::SourceSpec&, std::string&)>
      source_factory{};
};

struct AlignmentCalibrationReport {
  bool ok{false};
  bool shadow_canary_passed{false};
  bool published{false};
  std::uint64_t geometry_epoch_id{1U};
  std::int64_t iov_id{0};
  std::string blob_sha256{};
  std::size_t files_processed{0U};
  std::string stop_reason{"all_files_processed"};
  std::string error{};
  muon::recon::CosmicAlignmentSolution solution{};
  std::string payload_json{};
};

// Shared calibration-scoped cosmic alignment driver used by both `muon_calib align` and
// `muon-pipe align --publish-conditions`. Collects clean core-restricted full-plane tracks,
// runs generalized N-layer Z-extremum-pinned SolveCosmicLayerAlignment + Shadow-Canary Gate,
// and optionally publishes a validated `detector_alignment` IOV into `conditions.db`.
[[nodiscard]] AlignmentCalibrationReport RunAlignmentCalibration(
    const AlignmentCalibrationOptions& opts);

}  // namespace muon::calib
