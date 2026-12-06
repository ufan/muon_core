#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/edm/time.hh"

namespace muon::preprocess {

inline constexpr std::uint32_t kRawChunkFlagRunStart = 1U << 0U;

struct RawSourceMetadata {
  std::string mode{"replay"};
  std::string run_id{};
  std::string source_id{};
  muon::edm::RawClockPolicy clock_policy{muon::edm::RawClockPolicy::kReplayRecordedTime};
};

struct RawStreamChunk {
  std::vector<std::byte> bytes{};
  std::uint64_t sequence_no{0};
  std::uint64_t dropped_chunks_before{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t observed_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  muon::edm::RawClockPolicy clock_policy{muon::edm::RawClockPolicy::kReplayRecordedTime};
  std::uint32_t flags{0};
  std::string run_id{};
  std::string source_id{};
};

enum class RawReadStatus : std::uint8_t {
  kOk = 0,
  kTimeout = 1,
  kEndOfStream = 2,
  kError = 3,
};

// Hardware-free raw FX3 stream chunk reader used by PreprocessRunner and calibration tools.
class IRawChunkSource {
 public:
  virtual ~IRawChunkSource() = default;

  [[nodiscard]] virtual bool Open() = 0;
  virtual void Close() noexcept = 0;
  [[nodiscard]] virtual RawReadStatus Read(RawStreamChunk& chunk_out, int timeout_ms) = 0;
  [[nodiscard]] virtual RawSourceMetadata metadata() const = 0;
  [[nodiscard]] virtual std::string last_error() const = 0;
};

// Reads raw FX3 `.dat` files into RawStreamChunk blocks without any hardware or network dependencies.
class RawDatChunkSource final : public IRawChunkSource {
 public:
  RawDatChunkSource(std::string file_path,
                    std::size_t chunk_bytes = 262144U,
                    std::string run_id = {});
  ~RawDatChunkSource() override;

  [[nodiscard]] bool Open() override;
  void Close() noexcept override;
  [[nodiscard]] RawReadStatus Read(RawStreamChunk& chunk_out, int timeout_ms) override;
  [[nodiscard]] RawSourceMetadata metadata() const override;
  [[nodiscard]] std::string last_error() const override;

 private:
  struct Impl;
  std::string file_path_;
  std::size_t chunk_bytes_;
  std::string run_id_;
  std::unique_ptr<Impl> impl_;
};

// In-memory raw chunk source for unit tests and synthetic parity checks.
class MemoryChunkSource final : public IRawChunkSource {
 public:
  explicit MemoryChunkSource(RawSourceMetadata meta, std::vector<RawStreamChunk> chunks);

  [[nodiscard]] bool Open() override;
  void Close() noexcept override;
  [[nodiscard]] RawReadStatus Read(RawStreamChunk& chunk_out, int timeout_ms) override;
  [[nodiscard]] RawSourceMetadata metadata() const override { return meta_; }
  [[nodiscard]] std::string last_error() const override { return {}; }

 private:
  RawSourceMetadata meta_;
  std::vector<RawStreamChunk> chunks_;
  std::size_t cursor_{0};
};

}  // namespace muon::preprocess
