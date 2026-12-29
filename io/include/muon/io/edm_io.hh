#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/edm/column_schema.hh"
#include "muon/pipeline/data_endpoint.hh"

namespace muon::io {

struct EdmInspectSummary {
  std::string file_path{};
  std::uint64_t byte_size{0};
  std::uint32_t format_version{0};
  std::uint64_t frame_count{0};
  std::vector<muon::edm::ColumnSpec> columns{};
  bool has_provenance{false};
  std::string provenance_json{};
};

// Reads Zstd-compressed + CRC-32/MPEG-2 checked `.edm` BatchFrame streams for `--from` resume.
class EdmFileSource final : public muon::pipeline::IDataSource {
 public:
  explicit EdmFileSource(std::string edm_path);
  ~EdmFileSource() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "EdmFileSource"; }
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
  [[nodiscard]] std::string SourceProvenanceJson() const override;
  [[nodiscard]] std::string SourcePath() const override { return edm_path_; }
  [[nodiscard]] std::optional<std::int64_t> InitialTimestampUtcNs() const noexcept override;

 private:
  struct Impl;
  std::string edm_path_;
  std::unique_ptr<Impl> impl_;
};

// Writes Zstd-compressed + CRC-32/MPEG-2 protected `.edm` BatchFrame checkpoints/outputs
// enabling zero-recomputation `--until` / `--keep` -> `--from` pipeline resumption.
class EdmBinarySink final : public muon::pipeline::IDataSink {
 public:
  explicit EdmBinarySink(std::string edm_path, std::vector<std::string> filter_columns = {});
  ~EdmBinarySink() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "EdmBinarySink"; }
  [[nodiscard]] bool Open(const muon::edm::BatchSchema& schema,
                          std::string& error_out) override;
  [[nodiscard]] bool Consume(const muon::edm::BatchFrame& frame,
                             std::string& error_out) override;
  void SetProvenanceJson(std::string provenance_json) override;
  [[nodiscard]] bool Close(std::string& error_out) override;

  [[nodiscard]] std::uint64_t frames_written() const noexcept;

 private:
  struct Impl;
  std::string edm_path_;
  std::vector<std::string> filter_columns_;
  std::unique_ptr<Impl> impl_;
};

[[nodiscard]] bool InspectEdmFile(const std::string& edm_path,
                                  EdmInspectSummary& out,
                                  std::string& error_out);

}  // namespace muon::io
