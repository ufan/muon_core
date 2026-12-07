#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::io {

// Reads Foxglove MCAP captures (matching core/contracts/science/persistence/mcap_segment_profile.yaml)
// as an IRawChunkSource for PreprocessRunner & offline replay.
class McapChunkSource final : public muon::preprocess::IRawChunkSource {
 public:
  explicit McapChunkSource(std::string mcap_path, std::string run_id_override = {});
  ~McapChunkSource() override;

  [[nodiscard]] bool Open() override;
  void Close() noexcept override;
  [[nodiscard]] muon::preprocess::RawReadStatus Read(muon::preprocess::RawStreamChunk& chunk_out,
                                                   int timeout_ms) override;
  [[nodiscard]] muon::preprocess::RawSourceMetadata metadata() const override;
  [[nodiscard]] std::string last_error() const override;

 private:
  struct Impl;
  std::string mcap_path_;
  std::string run_id_override_;
  std::unique_ptr<Impl> impl_;
};

// Pipeline IDataSource reading raw FX3 frames from an MCAP file into ReadoutDepot ("raw.bytes").
class McapFileSource final : public muon::pipeline::IDataSource {
 public:
  McapFileSource(std::string mcap_path,
                 std::size_t frames_per_batch = 64U,
                 std::string run_id_override = {},
                 std::string column_tag = "raw.bytes");
  ~McapFileSource() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "McapFileSource"; }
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
  std::string mcap_path_;
  std::size_t frames_per_batch_;
  std::string run_id_override_;
  std::string column_tag_;
  std::unique_ptr<Impl> impl_;
};

// Pipeline IDataSink writing BatchFrames into Foxglove MCAP (Zstd compressed):
// emits /daq/raw_frames when raw.bytes is present/selected, /edm/<tag> JSON topics
// for selected reflected EDM columns, and /core/summary.
class McapFileSink final : public muon::pipeline::IDataSink {
 public:
  McapFileSink(std::string mcap_path,
               std::string run_id = "offline-run",
               std::vector<std::string> columns_filter = {});
  ~McapFileSink() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "McapFileSink"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override;
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame,
                             std::string& error_out) override;
  [[nodiscard]] bool Close(std::string& error_out) override;

 private:
  struct Impl;
  std::string mcap_path_;
  std::string run_id_;
  std::vector<std::string> columns_filter_;
  std::unique_ptr<Impl> impl_;
};

struct McapInspectSummary {
  std::string file_path{};
  std::uint64_t byte_size{0};
  std::string run_id{};
  std::string format_id{};
  std::uint64_t total_messages{0};
  std::uint64_t raw_frame_messages{0};
  std::uint64_t raw_bytes_total{0};
  std::uint64_t fx3_frames{0};
  std::vector<std::string> topics{};
};

// Converts a raw FX3 `.dat` file into a spec-compliant Zstd `.mcap` segment (`mcap.v1`)
// using IRawStreamFramer ("fx3_raw") and real per-ADM unwrapped timestamps (+ optional start_utc_ns).
[[nodiscard]] bool ConvertDatToMcap(const std::string& dat_path,
                                    const std::string& mcap_path,
                                    const std::string& run_id,
                                    std::size_t frames_per_message,
                                    std::string& error_out,
                                    std::uint64_t start_utc_ns = 0U);

[[nodiscard]] bool InspectMcapFile(const std::string& mcap_path,
                                   McapInspectSummary& out,
                                   std::string& error_out);

}  // namespace muon::io
