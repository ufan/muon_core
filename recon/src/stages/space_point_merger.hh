#pragma once

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Merges heterogeneous detector hits (planar SpacePoint3Ds and/or TpcHit3Ds) into a
// single canonical SpacePoint3D table grouped per event for universal TrackFitters.
class SpacePointMerger final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Process(muon::edm::BatchFrame& frame,
                             muon::pipeline::StageExecContext& ctx,
                             std::string& error_out) override;

  [[nodiscard]] bool SupportsMultiFrameJoin() const noexcept override { return true; }
  [[nodiscard]] std::uint64_t ExtractJoinKey(const muon::edm::FrameLease& lease,
                                             std::size_t input_idx) const override;
  [[nodiscard]] bool ProcessJoin(const std::vector<muon::edm::FrameLease>& inputs,
                                 muon::edm::FrameLease& out_lease,
                                 muon::pipeline::StageExecContext& ctx,
                                 std::string& error_out) override;

 private:
  muon::edm::SlotId events_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_a_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId sp_b_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId tpc_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
};

void RegisterSpacePointMergerStage();

}  // namespace muon::recon
