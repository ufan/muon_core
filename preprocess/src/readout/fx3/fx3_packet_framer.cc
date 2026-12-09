#include "readout/fx3/fx3_packet_framer.hh"

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/preprocess/raw_chunk_source.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor Fx3PacketFramer::Describe() const {
  return {
      "Fx3PacketFramer",
      NodeKind::kParallelTransform,
      StageConcurrency::kSerial,
      "Extracts complete FX3 USB frames from raw byte chunks using Muon::WireFx3::Fx3StreamDemuxer",
      {
          {"raw_bytes", "raw.bytes", RawBytesSlice::kTypeName, true, false},
          {"frames", "fx3.frames", Fx3FrameRef::kTypeName, true, true},
      },
  };
}

bool Fx3PacketFramer::Configure(const StageConfig& cfg,
                                const ConditionsBundle& /*conds*/,
                                const BatchSchema& schema,
                                std::string& error_out) {
  const auto desc = Describe();
  raw_slot_ = ResolveConfiguredSlot(cfg, desc, "raw_bytes", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "frames", schema, true, error_out);
  demuxer_.Reset();
  for (auto& u : adm_unwrappers_) {
    u.Reset();
  }
  ext_unwrappers_.clear();
  return raw_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool Fx3PacketFramer::Process(BatchFrame& frame,
                              StageExecContext& /*ctx*/,
                              std::string& /*error_out*/) {
  const auto& raw_col = frame.ConstColumn<RawBytesSlice>(raw_slot_);
  auto& out_col = frame.MutableColumn<Fx3FrameRef>(out_slot_);
  out_col.clear_keep_capacity();

  struct Sink final : muon::wire::fx3::IDemuxSink {
    FlatTable<Fx3FrameRef>& dst;
    std::array<muon::wire::fx3::WrappingTickUnwrapper32, muon::wire::fx3::kMaxAdms>& adm_unwrappers;
    std::unordered_map<std::uint8_t, muon::wire::fx3::WrappingTickUnwrapper32>& ext_unwrappers;
    std::uint64_t base_offset{0};
    std::uint64_t host_mono_ns{0};
    std::uint32_t source_idx{0};

    Sink(FlatTable<Fx3FrameRef>& d,
         std::array<muon::wire::fx3::WrappingTickUnwrapper32, muon::wire::fx3::kMaxAdms>& adms,
         std::unordered_map<std::uint8_t, muon::wire::fx3::WrappingTickUnwrapper32>& ext)
        : dst(d), adm_unwrappers(adms), ext_unwrappers(ext) {}

    void OnControlStatusBytes(muon::wire::fx3::ByteSpan bytes, std::uint64_t) override {
      base_offset += bytes.size;
    }

    void OnAcquisitionFrame(muon::wire::fx3::ByteSpan bytes,
                            const muon::wire::fx3::DemuxFrameMeta& meta,
                            std::uint64_t) override {
      const auto [off, len] = dst.append_bytes(bytes.data, bytes.size);
      Fx3FrameRef ref;
      ref.byte_offset = off;
      ref.byte_length = len;
      ref.stream_offset_bytes = base_offset;
      ref.host_mono_ns = host_mono_ns;
      ref.device_timestamp_ticks = meta.device_timestamp_ticks;
      ref.frame_index = meta.frame_index;
      ref.crc_ok = meta.crc_ok;
      ref.index_gap = meta.index_gap;
      if (bytes.size >= 8U) {
        ref.trigger_mode = static_cast<std::uint8_t>(bytes.data[3]);
        ref.source_index = static_cast<std::uint8_t>(bytes.data[7]);
      } else {
        ref.source_index = static_cast<std::uint8_t>(source_idx);
      }
      // Gate 32-bit timestamp unwrapper strictly on valid CRC-32 so bit-flipped corrupt frames
      // never poison subsequent valid frames with a phantom 34.36 s wrap increment (HIGH-10).
      if (meta.crc_ok) {
        auto& unwrapper = (ref.source_index < muon::wire::fx3::kMaxAdms)
                              ? adm_unwrappers[ref.source_index]
                              : ext_unwrappers[ref.source_index];
        ref.unwrapped_ticks =
            unwrapper.UnwrapWithHostMono(meta.device_timestamp_ticks, host_mono_ns);
      } else {
        ref.unwrapped_ticks = 0U;
      }
      base_offset += bytes.size;
      dst.push_back(ref);
    }
  } sink(out_col, adm_unwrappers_, ext_unwrappers_);

  for (const auto& slice : raw_col.rows()) {
    const std::byte* ptr = raw_col.bytes_at(slice.byte_offset, slice.byte_length);
    if (ptr == nullptr || slice.byte_length == 0U) {
      continue;
    }
    if (slice.flags != 0U) {
      demuxer_.ResetStreamBoundary();
      if ((slice.flags & kRawChunkFlagRunStart) != 0U) {
        for (auto& u : adm_unwrappers_) {
          u.Reset();
        }
        ext_unwrappers_.clear();
      }
    }
    sink.base_offset = slice.stream_offset_bytes;
    sink.host_mono_ns = slice.host_mono_ns;
    sink.source_idx = slice.source_index;
    demuxer_.IngestChunk(muon::wire::fx3::ByteSpan{ptr, slice.byte_length},
                         slice.host_mono_ns, sink);
  }
  return true;
}

void RegisterFx3PacketFramerStage() {
  StageRegistry::Instance().RegisterType<Fx3PacketFramer>();
}

}  // namespace muon::preprocess
