#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include "muon/edm/time.hh"
#include "muon/preprocess/decoded_board_frame.hh"

namespace muon::preprocess {

// Per-frame transport/provenance metadata supplied into Level-2 FX3 board frame decoding.
struct Fx3DecodeContext {
  std::string_view run_id{};
  std::string_view stream_id{};
  std::uint64_t host_receive_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  muon::edm::RawClockPolicy clock_policy{muon::edm::RawClockPolicy::kLiveEdge};
  std::uint64_t raw_stream_offset{0};
  bool index_gap{false};
};

// Stateful Level-2 FX3 Gen1 USBFrame -> ADMFrame -> ChipFrame[] decoder delegating
// wire parsing to Muon::WireFx3 behind pImpl.
class Fx3BoardFrameDecoder {
 public:
  Fx3BoardFrameDecoder();
  ~Fx3BoardFrameDecoder();

  Fx3BoardFrameDecoder(const Fx3BoardFrameDecoder&) = delete;
  Fx3BoardFrameDecoder& operator=(const Fx3BoardFrameDecoder&) = delete;

  void Reset() noexcept;

  [[nodiscard]] bool DecodeFrame(muon::edm::ByteSpan usb_frame,
                                 const Fx3DecodeContext& ctx,
                                 DecodedBoardFrame& out);

  [[nodiscard]] std::uint64_t timestamp_wraps() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace muon::preprocess
