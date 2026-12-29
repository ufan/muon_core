#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"

namespace muon::io {

// Reads raw FX3 `.dat` captures into reusable ReadoutDepot BatchFrames ("raw.bytes")
// framing complete FX3 acquisition packets via Muon::WireFx3::Fx3StreamDemuxer.
class RawDatFileSource final : public muon::pipeline::IDataSource {
 public:
  RawDatFileSource(std::string file_path,
                   std::size_t frames_per_batch = 64U,
                   std::string run_id = {},
                   std::string column_tag = "raw.bytes");
  ~RawDatFileSource() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "RawDatFileSource"; }
  [[nodiscard]] bool DeclareOutputColumns(muon::edm::BatchSchema& schema,
                                          std::string_view owner_name,
                                          std::string& error_out) const override;
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override;
  [[nodiscard]] bool NextBatch(muon::edm::BatchFrame& frame_out,
                               std::uint64_t& batch_id_out,
                               std::uint64_t& seq_no_out,
                               std::uint64_t& event_key_out,
                               bool& eof_out,
                               std::string& error_out) override;
  void Close() noexcept override;
  [[nodiscard]] std::uint64_t TotalBatchesRead() const noexcept override;
  [[nodiscard]] std::string SourcePath() const override { return file_path_; }
  [[nodiscard]] std::optional<std::int64_t> InitialTimestampUtcNs() const noexcept override;

  void SetTimeManifestPath(std::string manifest_path);
  void SetTzOffsetHours(double tz_offset_hours) noexcept;
  void SetBaseTimestampUtcNsOverride(std::optional<std::uint64_t> base_utc_ns) noexcept;

  [[nodiscard]] std::uint64_t total_fx3_frames_read() const noexcept;
  [[nodiscard]] std::uint64_t total_status_frames_skipped() const noexcept;

 private:
  struct Impl;
  std::string file_path_;
  std::size_t frames_per_batch_;
  std::string run_id_;
  std::string column_tag_;
  std::string time_manifest_path_{};
  double tz_offset_hours_{0.0};
  std::optional<std::uint64_t> base_utc_override_ns_{};
  std::unique_ptr<Impl> impl_;
};

// Reads auxiliary sensor telemetry CSV (`sync_key,timestamp_ns,sensor_id,...`) into
// AuxSensorSample columns ("aux.samples") for T5 multi-source key_matching fusion.
class AuxCsvSource final : public muon::pipeline::IDataSource {
 public:
  AuxCsvSource(std::string csv_path,
               bool loop = false,
               std::string column_tag = "aux.samples");
  ~AuxCsvSource() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "AuxCsvSource"; }
  [[nodiscard]] bool DeclareOutputColumns(muon::edm::BatchSchema& schema,
                                          std::string_view owner_name,
                                          std::string& error_out) const override;
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override;
  [[nodiscard]] bool NextBatch(muon::edm::BatchFrame& frame_out,
                               std::uint64_t& batch_id_out,
                               std::uint64_t& seq_no_out,
                               std::uint64_t& event_key_out,
                               bool& eof_out,
                               std::string& error_out) override;
  void Close() noexcept override;
  [[nodiscard]] std::uint64_t TotalBatchesRead() const noexcept override;

 private:
  struct Impl;
  std::string csv_path_;
  bool loop_;
  std::string column_tag_;
  std::unique_ptr<Impl> impl_;
};

struct DatInspectSummary {
  std::string file_path{};
  std::uint64_t byte_size{0};
  std::uint64_t fx3_frames{0};
  std::uint64_t status_frames{0};
  std::uint64_t crc_errors{0};
  std::uint64_t continuity_gaps{0};
  std::uint64_t timestamp_wraps{0};
  std::uint8_t observed_mode{0};
};

[[nodiscard]] bool InspectDatFile(const std::string& path,
                                  DatInspectSummary& out,
                                  std::string& error_out);

// Instantiates the appropriate concrete IDataSource from SourceSpec / CLI input extension.
[[nodiscard]] std::shared_ptr<muon::pipeline::IDataSource> CreateDataSourceFromSpec(
    const muon::pipeline::SourceSpec& spec,
    std::string& error_out);

}  // namespace muon::io
