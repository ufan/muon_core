#pragma once

#include <cstdint>
#include <string>

#include "muon/pipeline/stage.hh"

namespace muon::recon {

// Multi-source stream join supporting both join_mode="event_key" (or batch_id via join_on)
// and join_mode="timestamp_ns" (with configurable window_ns).
class MultiSourceSynchronizer final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] std::int64_t JoinTimestampWindowNs() const noexcept override;
  [[nodiscard]] std::uint64_t ExtractJoinTimestampNs(
      const muon::edm::FrameLease& lease,
      std::size_t input_idx) const override;
  [[nodiscard]] std::uint64_t ExtractJoinKey(const muon::edm::FrameLease& lease,
                                             std::size_t input_idx) const override;

  [[nodiscard]] bool ProcessJoin(const std::vector<muon::edm::FrameLease>& inputs,
                                 muon::edm::FrameLease& out_lease,
                                 muon::pipeline::StageExecContext& ctx,
                                 std::string& error_out) override;

 private:
  muon::edm::SlotId tracks_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId aux_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId fused_slot_{muon::edm::kInvalidSlotId};
  std::string join_on_{"batch_id"};
  std::string join_mode_{};
  std::int64_t window_ns_{1000000};
};

void RegisterMultiSourceSynchronizerStage();

}  // namespace muon::recon
