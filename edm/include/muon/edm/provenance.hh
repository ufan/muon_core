#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace muon::edm {

inline constexpr const char* kProvenanceSchemaIdV1 = "muon.provenance.v1";

struct ProvenanceTransform3d {
  std::array<double, 4> q_xyzw{{0.0, 0.0, 0.0, 1.0}};
  std::array<double, 3> t_m{{0.0, 0.0, 0.0}};
};

struct ProvenanceConditionsReceipt {
  std::string condition_type{};
  std::string tier{"P1"};  // P1 | P2 | P3
  std::string source_alias{};
  std::string condition_set{};
  std::string timeline{};
  std::string authority_status{"AUTHORITATIVE_STORE"};
  std::string eval_mode{"step_hold"};
  std::uint64_t window_count{0U};
  std::vector<std::string> payload_sha256s{};
  std::optional<std::string> overridden_store_window_sha256{};
};

struct ProvenanceProcessingLayer {
  std::vector<ProvenanceConditionsReceipt> receipts{};
  std::string pre_iov_clamp_status{"NONE"};  // NONE | CLAMPED_FORWARD
  bool reproducible_grade{false};
  std::string algo_config_sha256{};
};

struct ProvenanceSegmentFile {
  std::string path{};
  std::string sha256{};
};

struct ProvenanceL0Acquisition {
  std::string run_id{};
  std::vector<ProvenanceSegmentFile> segment_files{};
  std::string daq_hardware_state_json{};
  std::vector<ProvenanceConditionsReceipt> conditions_receipts{};
  std::string as_acquired_cut_json{};
};

struct ProvenanceL3Imaging {
  ProvenanceProcessingLayer target{};
  ProvenanceProcessingLayer open_sky_reference{};
  std::string imaging_algo_config_sha256{};
  bool reproducible_grade{false};
};

struct ProvenanceExposureEpoch {
  std::uint32_t epoch_idx{0U};
  std::int64_t valid_from_utc_ns{0};
  std::int64_t valid_to_utc_ns{0};
  double valid_live_seconds{0.0};
  double daq_deadtime_seconds{0.0};
  std::string slice_digest_sha256{};
  ProvenanceTransform3d T_level_from_det{};
  ProvenanceTransform3d T_site_from_det{};
  std::string acceptance_model{"planar.acceptance.v1"};
  std::string acceptance_state_json{"{}"};
};

struct RunProvenanceV1 {
  std::string schema{kProvenanceSchemaIdV1};
  std::optional<ProvenanceL0Acquisition> l0_acquisition{};
  std::optional<ProvenanceProcessingLayer> l1_preprocess{};
  std::optional<ProvenanceProcessingLayer> l2_recon{};
  std::optional<ProvenanceL3Imaging> l3_imaging{};
  std::vector<ProvenanceExposureEpoch> exposure_epochs{};
};

}  // namespace muon::edm
