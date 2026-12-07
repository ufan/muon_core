#pragma once

#include <array>
#include <unordered_map>

#include <muon/wire/fx3/common.hh>
#include <muon/wire/fx3/protocol.hh>
#include <muon/wire/fx3/stream_demuxer.hh>

#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Serial-per-stream demuxer extracting complete FX3 USB frames with independent
// per-ADM 32-bit device timestamp unwrapping.
class Fx3PacketFramer final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

 private:
  muon::edm::SlotId raw_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  muon::wire::fx3::Fx3StreamDemuxer demuxer_{};
  std::array<muon::wire::fx3::WrappingTickUnwrapper32, muon::wire::fx3::kMaxAdms>
      adm_unwrappers_{};
  std::unordered_map<std::uint8_t, muon::wire::fx3::WrappingTickUnwrapper32> ext_unwrappers_{};
};

void RegisterFx3PacketFramerStage();

}  // namespace muon::preprocess
