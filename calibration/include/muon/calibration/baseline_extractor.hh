#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "muon/calibration/pedestal_fitter.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/edm/time.hh"
#include "muon/preprocess/preprocess_runner.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::calibration {

inline constexpr std::string_view kPedestalCalibrationMetaSchemaRelPath =
    "science/conditions/pedestal_calibration_meta.schema.json";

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

// Metadata envelope matching science/conditions/pedestal_calibration_meta.schema.json.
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
  bool require_baseline_trigger_mode{true};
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
// via PreprocessRunner + IDecodedFrameSink, fits pedestals across all populated channels,
// cross-checks against an optional authoritative ChannelMap, and builds a canonical
// PedestalCalibrationSnapshot.
class BaselineExtractor {
 public:
  explicit BaselineExtractor(BaselineExtractorConfig config = {});

  [[nodiscard]] const BaselineExtractorConfig& config() const noexcept { return config_; }

  [[nodiscard]] BaselineExtractionResult Extract(
      muon::preprocess::IRawChunkSource& source,
      const muon::conditions::ChannelMap* channel_map = nullptr,
      bool manage_source_lifecycle = true) const;

 private:
  BaselineExtractorConfig config_{};
};

// Serializes a PedestalCalibrationSnapshot into canonical JSON metadata + LF-only RFC 4180 CSV
// (`csv.v1` or Zstd-compressed `csv.zst.v1`).
[[nodiscard]] bool SerializePedestalCalibration(const PedestalCalibrationSnapshot& snapshot,
                                                bool compress_zstd,
                                                std::string& meta_json_out,
                                                std::string& payload_out,
                                                std::string& error_out);

// Parses canonical PedestalCalibration CSV rows (header:
// adm,chip,ch,n_samples,underflows,fit_mean,fit_sigma,fit_chi2_ndf,median,mad_sigma,quality,open_bond,unconn_noise).
[[nodiscard]] bool LoadPedestalCalibrationFromCsv(std::string_view csv_text,
                                                  std::vector<ChannelPedestalResult>& channels_out,
                                                  std::string& error_out);

// Loads and verifies a canonical PedestalCalibrationSnapshot (optional Draft 2020-12 schema check,
// payload SHA-256 verification, and CSV/Zstd decoding).
[[nodiscard]] bool LoadPedestalCalibrationFromCanonicalPayload(
    std::string_view meta_json,
    std::string_view payload,
    const muon::conditions::SchemaValidator* validator,
    PedestalCalibrationSnapshot& out,
    std::string& error_out);

// Serializes, optionally validates against pedestal_calibration_meta.schema.json, and commits
// the snapshot into IConditionsStore as kind="pedestal_calibration".
[[nodiscard]] bool StorePedestalCalibration(const PedestalCalibrationSnapshot& snapshot,
                                            muon::conditions::IConditionsStore& store,
                                            const muon::conditions::SchemaValidator* validator,
                                            bool compress_zstd,
                                            std::string& blob_sha256_out,
                                            std::string& error_out);

// IOV coordinates consumed by muon::preprocess::HitCalibrator (HitCalibratorOptions defaults).
inline constexpr const char* kPedestalIovSubsystem = "pedestal";
inline constexpr const char* kPedestalIovDefaultTag = "default";

// Publishes an open-ended, append-only revision-1 `pedestal/<tag>` IOV pointing at an already
// stored `pedestal_calibration` blob so downstream HitCalibrator resolves PedestalCalibration(t)
// (ADR-018 D4). `valid_from_utc_ns <= 0` falls back to snapshot.meta.created_at.utc_ns.
[[nodiscard]] bool PublishPedestalCalibrationIov(const PedestalCalibrationSnapshot& snapshot,
                                                 muon::conditions::IConditionsStore& store,
                                                 std::string_view blob_sha256,
                                                 std::int64_t valid_from_utc_ns,
                                                 std::string_view tag,
                                                 std::int64_t& iov_id_out,
                                                 std::int64_t& effective_valid_from_out,
                                                 std::string& error_out);

// Captures current UTC + CLOCK_MONOTONIC + /proc/sys/kernel/random/boot_id into HostTimestamp.
[[nodiscard]] muon::edm::HostTimestamp CaptureHostTimestamp();

}  // namespace muon::calibration
