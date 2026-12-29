#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/threshold_builder.hh"

namespace muon::cli {

inline constexpr int kCalibExitOk = 0;
inline constexpr int kCalibExitFail = 1;
inline constexpr int kCalibExitUsage = 2;

struct ExtractCliOptions {
  std::string input_path{};
  std::vector<std::string> input_paths{};
  std::string out_file{};
  std::string out_csv{};
  std::string out_meta{};
  std::string out_candidate_db{};
  std::string channel_map_path{};
  std::string conditions_db_path{};
  std::string conditions_package_dir{};
  std::vector<std::string> candidate_overlays{};
  std::vector<std::string> cli_overrides{};
  std::string bind_file{};
  std::string condition_set{"LATEST_RECONCILED"};
  std::string detector_model{};
  std::string polarity{"negative"};
  std::int64_t valid_from_utc_ns{-1};
  std::string regime_str{};
  std::string hv_str{};
  std::size_t threads{1U};
  muon::calibration::BaselineExtractorConfig cfg{};
};

struct BuildThresholdsCliOptions {
  std::string pedestal_path{};
  std::string policy_preset{"field_tbm_4sigma"};
  bool has_explicit_policy{false};
  std::string convention_str{};
  std::string out_file{};
  std::string out_csv{};
  std::string out_meta{};
  std::string daq_th_csv{};
  std::string out_candidate_db{};
  std::string channel_map_path{};
  std::string conditions_db_path{};
  std::string conditions_package_dir{};
  std::vector<std::string> candidate_overlays{};
  std::vector<std::string> cli_overrides{};
  std::string bind_file{};
  std::string condition_set{"LATEST_RECONCILED"};
  std::string detector_model{};
  std::string hot_mask_arg{};
  std::string field_relative_mode_str{};
  double k_sigma_override{-1.0};
  bool has_k_sigma_override{false};
  std::int64_t valid_from_utc_ns{-1};
  muon::calibration::ThresholdBuilderOptions opts{};
};

struct PublishPoseCliOptions {
  std::string out_file{};
  std::string out_candidate_db{};
  std::string conditions_db_path{};
  std::string conditions_package_dir{};
  std::string mount_rotation_csv{};
  std::string origin_m_csv{"0,0,0"};
  std::string detector_model{};
  std::string source{"static_survey"};
  std::string author{"muon-cli"};
  std::int64_t valid_from_utc_ns{-1};
};

struct InspectCalibCliOptions {
  std::string input_path{};
};

int RunCalibExtract(const ExtractCliOptions& opt);
int RunCalibBuildThresholds(const BuildThresholdsCliOptions& opt);
int RunCalibPublishPose(const PublishPoseCliOptions& opt);
int RunCalibInspect(const InspectCalibCliOptions& opt);

}  // namespace muon::cli
