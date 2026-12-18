#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"

namespace muon::calib {

// Options for the dedicated 5-stage offline/testbench parameter-tuning procedure (T1..T5),
// cleanly separated from runtime Preprocess and Recon stages.
struct LayerTuningOptions {
  std::vector<std::string> input_files{};
  std::vector<std::string> negative_control_files{};  // optional HV-off / baseline captures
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
  std::string profile_id{"tuned-profile"};
  std::string scorer_mode{"analytic_baseline"};
  std::string iov_tag{muon::conditions::kLayerTuningDefaultTag};
  std::int64_t valid_from_utc_ns{-1};  // <0 defaults to now(); >=0 (including 0) honored literally
  std::uint64_t min_tracks_for_qualification{100U};
  // T5 intrinsic data-health qualification gates (set <= 0.0 to disable an individual gate):
  double max_top_strip_occupancy{0.15};
  double min_tag_probe_eff{0.50};
  std::uint64_t min_tag_probe_tags{20U};
  double max_vertical_spike_fraction{0.15};
  bool publish_conditions{false};
  bool force_publish{false};
  std::function<std::shared_ptr<muon::pipeline::IDataSource>(
      const muon::pipeline::SourceSpec&, std::string&)>
      source_factory{};
};

struct LayerTuningReport {
  bool ok{false};
  bool qualified{false};
  bool published{false};
  std::uint64_t tuning_epoch_id{1U};
  std::int64_t iov_id{0};
  std::string blob_sha256{};
  std::uint64_t neg_control_events{0U};
  std::uint64_t neg_control_fake_tracks{0U};
  double top_strip_occupancy{0.0};
  double min_tracker_tag_probe_eff{1.0};
  double vertical_spike_fraction{0.0};
  std::string error{};
  muon::conditions::LayerTuningProfilePayload payload{};
  std::string payload_json{};
};

// Executes the 5-stage offline/testbench parameter-tuning procedure (T1..T5):
//   T1: Unconstrained live-strip & 3-zone spatial aperture profiling (readout/fiducial/calib_core)
//   T2: Per-layer core avalanche Landau MPV Q_mpv_l estimation
//   T3: Per-layer studentized pull sigma_MAD calibration (pos_sigma_scale -> pull MAD ~ 1.00)
//   T4: Optional HV-off negative-control fake-track audit
//   T5: Qualification gate + LayerTuningProfilePayload JSON & optional conditions.db IOV publish
[[nodiscard]] LayerTuningReport RunOfflineLayerParameterTuning(const LayerTuningOptions& opts);

}  // namespace muon::calib
