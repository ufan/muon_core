#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/column_schema.hh"

namespace muon::pipeline {

// Abstract readout/batch source feeding FrameDepot slots inside Pipeline graphs.
class IDataSource {
 public:
  virtual ~IDataSource() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;

  // Declares the columns this source populates (e.g., "raw.bytes" -> RawBytesSlice).
  // Called before BatchSchema construction so Stage/Source schemas align.
  [[nodiscard]] virtual bool DeclareOutputColumns(muon::edm::BatchSchema& schema,
                                                  std::string_view owner_name,
                                                  std::string& error_out) const = 0;

  [[nodiscard]] virtual bool Open(const muon::edm::BatchSchema& schema,
                                  std::string& error_out) = 0;

  // Fills one reusable BatchFrame from the depot. Sets `eof_out = true` when finished.
  [[nodiscard]] virtual bool NextBatch(muon::edm::BatchFrame& frame_out,
                                       std::uint64_t& batch_id_out,
                                       std::uint64_t& seq_no_out,
                                       std::uint64_t& event_key_out,
                                       bool& eof_out,
                                       std::string& error_out) = 0;

  virtual void Close() noexcept = 0;
  [[nodiscard]] virtual std::uint64_t TotalBatchesRead() const noexcept = 0;

  // Optional Tier P1b self-contained bundle (e.g., MCAP attachment or sibling .cond.db.zst)
  // and embedded provenance JSON / file path for L0..L2 lineage & `--from` continuity guards.
  [[nodiscard]] virtual std::optional<std::string> EmbeddedConditionsBundleZstd() const {
    return std::nullopt;
  }
  [[nodiscard]] virtual std::string SourceProvenanceJson() const { return {}; }
  [[nodiscard]] virtual std::string SourcePath() const { return {}; }
  // Optional earliest authoritative UTC timestamp (>= 2000-01-01Z) for seeding initial
  // ConditionsSlice acquisition during PipelineCompiler::Compile (TD-QUAL-09).
  [[nodiscard]] virtual std::optional<std::int64_t> InitialTimestampUtcNs() const noexcept {
    return std::nullopt;
  }
};

// Abstract sink consuming completed BatchFrames at terminal or --until/-o endpoints.
class IDataSink {
 public:
  virtual ~IDataSink() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual bool Open(const muon::edm::BatchSchema& schema,
                                  std::string& error_out) = 0;
  [[nodiscard]] virtual bool Consume(const muon::edm::BatchFrame& frame,
                                     std::string& error_out) = 0;
  virtual void SetProvenanceJson(std::string /*provenance_json*/) {}
  [[nodiscard]] virtual bool Close(std::string& error_out) = 0;
};

}  // namespace muon::pipeline
