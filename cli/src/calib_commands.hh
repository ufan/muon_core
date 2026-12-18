#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "muon/calibration/baseline_extractor.hh"
#include "muon/calibration/threshold_builder.hh"

namespace muon::cli {

inline constexpr int kCalibExitOk = 0;
inline constexpr int kCalibExitFail = 1;
inline constexpr int kCalibExitUsage = 2;

struct ExtractCliOptions {
  std::string input_path{};
  std::string out_csv{};
  std::string out_meta{};
  std::string channel_map_path{};
  std::string conditions_db_dir{};
  std::string contracts_dir{};
  std::string iov_tag{muon::calibration::kPedestalIovDefaultTag};
  std::int64_t valid_from_utc_ns{-1};  // <0 defaults to snapshot/now; >=0 (incl. 0) honored literally
  std::string regime_str{};
  std::string hv_str{};
  std::size_t threads{1U};
  muon::calibration::BaselineExtractorConfig cfg{};
};

struct BuildThresholdsCliOptions {
  std::string pedestal_csv_path{};
  std::string pedestal_meta_path{};
  std::string campaign_config_path{};
  std::string out_csv{};
  std::string out_meta{};
  std::string daq_th_csv{};
  std::string channel_map_path{};
  std::string conditions_db_dir{};
  std::string contracts_dir{};
  std::string hot_mask_arg{};
  std::string field_relative_mode_str{};
  muon::calibration::ThresholdBuilderOptions opts{};
};

struct PublishPoseCliOptions {
  std::string conditions_db_dir{};
  std::string mount_rotation_csv{};
  std::string origin_m_csv{"0,0,0"};
  std::string iov_tag{"default"};
  std::string source{"manual_survey"};
  std::int64_t valid_from_utc_ns{-1};  // <0 defaults to now(); >=0 (incl. 0) honored literally
  std::int64_t valid_to_utc_ns{0};
};

struct InspectCalibCliOptions {
  std::string input_path{};
  std::string contracts_dir{};
};

int RunCalibExtract(const ExtractCliOptions& opt);
int RunCalibBuildThresholds(const BuildThresholdsCliOptions& opt);
int RunCalibPublishPose(const PublishPoseCliOptions& opt);
int RunCalibInspect(const InspectCalibCliOptions& opt);

}  // namespace muon::cli
