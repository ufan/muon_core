#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace muon::io {

struct FramedRawChunk {
  std::vector<std::byte> bytes{};
  std::uint32_t frame_count{0};
  std::uint16_t first_frame_index{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t timestamp_ns{0};
  std::uint64_t host_mono_ns{0};
  bool is_control_status{false};
};

// Format-agnostic streaming raw frame extractor decoupling transport/container I/O
// (RawDatFileSource, McapFileSource, ConvertDatToMcap) from hardware wire framing.
class IRawStreamFramer {
 public:
  virtual ~IRawStreamFramer() = default;

  virtual void Reset() = 0;
  virtual void SetBaseTimestampUtcNs(std::uint64_t base_utc_ns) noexcept = 0;
  virtual void SetMaxFramesPerBatch(std::size_t max_frames) noexcept = 0;
  virtual void SetEmitControlStatus(bool emit) noexcept = 0;
  virtual void IngestBytes(const std::byte* data,
                           std::size_t size,
                           std::uint64_t observed_mono_ns,
                           std::vector<FramedRawChunk>& out_chunks) = 0;
  virtual void Finish(std::vector<FramedRawChunk>& out_chunks) = 0;

  [[nodiscard]] virtual std::uint64_t total_frames_read() const noexcept = 0;
  [[nodiscard]] virtual std::uint64_t total_status_skipped() const noexcept = 0;
};

class RawStreamFramerRegistry {
 public:
  using Factory = std::function<std::unique_ptr<IRawStreamFramer>()>;

  static RawStreamFramerRegistry& Instance();

  void Register(std::string format_name, Factory factory);
  [[nodiscard]] std::unique_ptr<IRawStreamFramer> Create(std::string_view format_name) const;
};

// Extracts UTC start timestamp (ns) if path or parent directory contains YYYYMMDD_HHMM[SS].
// Returns 0 if no timestamp pattern is found.
[[nodiscard]] std::uint64_t ParseRunStartUtcNsFromPath(const std::string& path) noexcept;

void RegisterBuiltinRawStreamFramers();

}  // namespace muon::io
