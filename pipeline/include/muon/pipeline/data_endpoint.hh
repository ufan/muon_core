#pragma once

#include <cstddef>
#include <cstdint>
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
  [[nodiscard]] virtual bool Close(std::string& error_out) = 0;
};

}  // namespace muon::pipeline
