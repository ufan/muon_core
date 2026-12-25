#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "muon/calibration/pedestal_fitter.hh"
#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/edm/time.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::calibration {

enum class HvState : std::uint8_t {
  kOnNominal = 0,
  kOnReduced = 1,
  kOff = 2,
  kUnknown = 3,
};

enum class OperatingRegime : std::uint8_t {
  kQuiet = 0,
  kExcavating = 1,
};

[[nodiscard]] const char* ToString(HvState state) noexcept;
[[nodiscard]] bool ParseHvState(std::string_view text, HvState& out) noexcept;

[[nodiscard]] const char* ToString(OperatingRegime regime) noexcept;
[[nodiscard]] bool ParseOperatingRegime(std::string_view text, OperatingRegime& out) noexcept;

struct PedestalCalibrationMeta {
  int schema_version{1};
  std::string snapshot_id{};
  std::string device_id{"muon-daq"};
  std::string campaign_id{};
  std::string source_baseline_run_id{};
  std::string channel_map_sha256{};
  muon::edm::HostTimestamp created_at{};
  HvState hv_state{HvState::kOnNominal};
  OperatingRegime regime{OperatingRegime::kQuiet};
  PedestalEstimator estimator{PedestalEstimator::kGuoLm3x3};
  std::uint32_t frames_per_adm_min{0};
  std::uint32_t channel_count{0};
  std::uint32_t good_count{0};
  std::uint32_t unconnected_count{0};
  std::uint32_t masked_candidate_count{0};
  std::uint32_t possible_open_bond_count{0};
  std::uint32_t unexpected_unconnected_noise_count{0};
  double median_noise_sigma_adc{0.0};
  std::string payload_format{"csv.v1"};
  std::string payload_sha256{};
};

struct PedestalCalibrationSnapshot {
  PedestalCalibrationMeta meta{};
  std::vector<ChannelPedestalResult> channels{};
};

struct BaselineExtractorConfig {
  PedestalFitterConfig fitter{};
  std::string snapshot_id{};
  std::string device_id{"muon-daq"};
  std::string campaign_id{};
  std::string source_baseline_run_id_override{};
  HvState hv_state{HvState::kOnNominal};
  OperatingRegime regime{OperatingRegime::kQuiet};
  std::size_t num_threads{1};
  // Stage-2 Input Dataset Qualification Gates (ADR-029):
  bool require_baseline_trigger_mode{true};
  std::uint32_t min_frames_per_adm{5};
  double max_median_noise_sigma_adc{2500.0};
  double possible_open_bond_sigma_adc{200.0};
  double unexpected_unconnected_noise_sigma_adc{500.0};
  muon::preprocess::PreprocessRunnerConfig preprocess_config{};
};

struct BaselineExtractionResult {
  bool ok{false};
  std::string error{};
  PedestalCalibrationSnapshot snapshot{};
  muon::preprocess::PreprocessSummary preprocess_summary{};
};

// Consumes any muon::preprocess::IRawChunkSource (e.g. RawDatChunkSource on a 0x0F baseline run)
// via PreprocessRunner + IDecodedFrameSink, enforces Stage-2 dataset qualification gates
// (0x0F forced-trigger baseline mode + min frames/ADM + non-extreme noise), fits pedestals
// across all populated channels, and builds a canonical PedestalCalibrationSnapshot.
class BaselineExtractor {
 public:
  explicit BaselineExtractor(BaselineExtractorConfig config = {});

  [[nodiscard]] const BaselineExtractorConfig& config() const noexcept { return config_; }

  [[nodiscard]] BaselineExtractionResult Extract(
      muon::preprocess::IRawChunkSource& source,
      const muon::conditions::v3::PlanarChannelMap* channel_map = nullptr,
      bool manage_source_lifecycle = true,
      std::string_view channel_map_sha256 = {}) const;

 private:
  BaselineExtractorConfig config_{};
};

// Converts PedestalCalibrationSnapshot to a schema-validated v3 ConditionDocument (`planar.pedestal`)
// carrying a full ADR-029 [calibration] certificate.
[[nodiscard]] bool ToPlanarPedestalConditionDocument(
    const PedestalCalibrationSnapshot& snapshot,
    const std::vector<std::string>& source_files,
    const std::map<std::string, std::string>& upstream_conditions,
    std::string_view detector_model,
    std::string_view polarity,
    muon::conditions::v3::ConditionDocument& doc_out,
    std::string& error_out);

// Exports canonical planar.pedestal.cond.ecsv to `out_file_or_dir` and optionally stages into
// `--out-candidate` overlay SQLite DB (timeline = staged; never mutates live DB).
[[nodiscard]] bool WriteCandidatePedestalDocument(
    const muon::conditions::v3::ConditionDocument& doc,
    const std::string& out_file_or_dir,
    const std::string& out_candidate_overlay_db,
    std::int64_t valid_from_utc_ns,
    std::string& written_file_out,
    std::string& payload_sha256_out,
    std::string& error_out);

[[nodiscard]] bool SerializePedestalCalibration(const PedestalCalibrationSnapshot& snapshot,
                                                bool compress_zstd,
                                                std::string& meta_json_out,
                                                std::string& payload_out,
                                                std::string& error_out);

[[nodiscard]] bool LoadPedestalCalibrationFromCsv(std::string_view csv_text,
                                                  std::vector<ChannelPedestalResult>& channels_out,
                                                  std::string& error_out);

[[nodiscard]] bool LoadPedestalCalibrationFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    PedestalCalibrationSnapshot& out,
    std::string& error_out);

[[nodiscard]] muon::edm::HostTimestamp CaptureHostTimestamp();

}  // namespace muon::calibration
