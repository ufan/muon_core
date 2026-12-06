#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "muon/daq/buffer/slab_store.hh"

namespace muon::daq {

// Bit flags carried in RawTapFrameHeader::flags / RawStreamChunk::flags.
// Uses upper byte so flags never collide with RawSegFlags (bits 0..1).
inline constexpr std::uint16_t kRawTapFlagRunStart = 1U << 8U;

// Compact fixed-size binary metadata frame sent ahead of the zero-copy payload frame
// on the ZeroMQ raw stream tap (daq:ADR-009, daq:ADR-010, daq:FR-011).
struct RawTapFrameHeader {
  std::uint32_t magic{0x54415031U};  // "TAP1"
  std::uint32_t version{1U};
  std::uint64_t sequence_no{0};
  std::uint64_t host_mono_ns{0};
  std::uint32_t byte_length{0};
  std::uint16_t first_frame_index{0};
  std::uint16_t frame_count{0};
  std::uint16_t flags{0};
  std::uint16_t reserved{0};
  std::uint64_t dropped_before{0};
};

struct RawStreamTapConfig {
  std::string endpoint{"ipc:///tmp/muon_daq_raw.ipc"};
  std::string topic{"muon.daq.raw"};
  int sndhwm{512};
  int io_threads{1};
};

struct RawStreamTapStats {
  std::uint64_t published_chunks{0};
  std::uint64_t published_bytes{0};
  std::uint64_t dropped_chunks{0};
};

// Boundary interface for cross-process live raw stream distribution (daq:ADR-010).
// P1: ZmqStreamTap (ZeroMQ PUB/SUB with zero-copy SlabStore leases);
// P2: NNG; P3: Eclipse iceoryx2 / FairMQ hybrid.
class IRawStreamTap {
 public:
  virtual ~IRawStreamTap() = default;
  virtual bool Start() = 0;
  virtual void Stop() noexcept = 0;

  // Publishes a zero-copy SlabLease (takes ownership of one refcount share; returns
  // immediately without blocking even if subscribers stall or die via SIGKILL).
  virtual bool TryPublish(SlabLease lease) noexcept = 0;

  [[nodiscard]] virtual RawStreamTapStats stats() const noexcept = 0;
};

class ZmqStreamTap final : public IRawStreamTap {
 public:
  explicit ZmqStreamTap(RawStreamTapConfig config = {});
  ~ZmqStreamTap() override;

  ZmqStreamTap(const ZmqStreamTap&) = delete;
  ZmqStreamTap& operator=(const ZmqStreamTap&) = delete;

  bool Start() override;
  void Stop() noexcept override;
  bool TryPublish(SlabLease lease) noexcept override;
  [[nodiscard]] RawStreamTapStats stats() const noexcept override;

  [[nodiscard]] const std::string& endpoint() const noexcept { return config_.endpoint; }

 private:
  struct Impl;
  RawStreamTapConfig config_;
  std::unique_ptr<Impl> impl_;
};

// Companion subscriber helper for downstream consumers (muon_preprocess) and IPC tests.
class ZmqStreamSubscriber {
 public:
  ZmqStreamSubscriber(std::string endpoint, std::string topic = "muon.daq.raw", int rcvhwm = 64);
  ~ZmqStreamSubscriber();

  ZmqStreamSubscriber(const ZmqStreamSubscriber&) = delete;
  ZmqStreamSubscriber& operator=(const ZmqStreamSubscriber&) = delete;

  bool Connect();
  void Close() noexcept;

  // Receives the next multipart chunk within timeout_ms (-1 = block, 0 = non-blocking).
  bool Receive(RawTapFrameHeader& header_out,
               std::vector<std::byte>& payload_out,
               int timeout_ms = 500);

 private:
  struct Impl;
  std::string endpoint_;
  std::string topic_;
  int rcvhwm_{64};
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::daq
