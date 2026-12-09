#pragma once

#include <tbb/enumerable_thread_specific.h>

#include <muon/wire/fx3/codec.hh>

#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Parallel ADAS1128 frame decoder emitting RawDigi (with ElecID32) and ChipDiag tables.
class Adas1128Decoder final : public muon::pipeline::IStage {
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
  muon::edm::SlotId frames_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId digis_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId diags_slot_{muon::edm::kInvalidSlotId};
  bool drop_crc_errors_{true};
  std::uint8_t accept_trigger_mode_{0};  // 0 = accept all modes; 0x0B = cosmic; 0x0F = baseline
  tbb::enumerable_thread_specific<muon::wire::fx3::DecodedUsbFrame> tls_decoded_{};
};

void RegisterAdas1128DecoderStage();

}  // namespace muon::preprocess
