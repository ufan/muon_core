#pragma once

#include <cstdint>
#include <string_view>

#include "muon/daq/stream/raw_stream_source.hh"
#include "muon/daq/types/common.hh"
#include "muon/daq/types/time.hh"
#include "muon/preprocess/decoded_board_frame.hh"

namespace muon::preprocess {

// Per-frame transport/provenance metadata supplied by the stream runner into
// Level-2 FX3 board frame decoding.
struct Fx3DecodeContext {
  std::string_view run_id{};
  std::string_view stream_id{};
  std::uint64_t host_receive_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  muon::daq::RawClockPolicy clock_policy{muon::daq::RawClockPolicy::kLiveEdge};
  std::uint64_t raw_stream_offset{0};
  bool index_gap{false};
};

// Stateful Level-2 FX3 Gen1 USBFrame -> ADMFrame -> ChipFrame[] decoder.
// Unwraps the 32-bit 8 ns device timestamp counter monotonically and validates
// USB/ADM/Chip headers, trailers, CRC-32/MPEG-2, sync IDs, 1-based channel IDs,
// and 24-bit signed ADC underflows.
class Fx3BoardFrameDecoder {
 public:
  void Reset() noexcept;

  // Decodes a complete FX3 USB acquisition frame into `out`.
  // Returns true iff all validation checks pass (`out.validation_flags == kValidOk`).
  // On non-fatal errors (CRC mismatch, sync mismatch, bad hit channel, etc.), `out`
  // is still populated with all safely parseable fields and error bitmasks for diagnostics.
  [[nodiscard]] bool DecodeFrame(muon::daq::ByteSpan usb_frame,
                                 const Fx3DecodeContext& ctx,
                                 DecodedBoardFrame& out);

  [[nodiscard]] std::uint64_t timestamp_wraps() const noexcept {
    return tick_unwrapper_.wrap_count();
  }

 private:
  muon::daq::WrappingTickUnwrapper32 tick_unwrapper_{};
};

}  // namespace muon::preprocess
