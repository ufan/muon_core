#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/pipeline/stage.hh"

namespace muon::calibration {

// Run-level Guo LM 3x3 pedestal extractor & fitter keyed by ElecID32
// (eliminating hardcoded [adm, chip, ch] table limits).
class PedestalCalibrator final : public muon::pipeline::IStage {
 public:
  [[nodiscard]] muon::pipeline::StageDescriptor Describe() const override;

  [[nodiscard]] bool Configure(const muon::pipeline::StageConfig& cfg,
                               const muon::pipeline::ConditionsBundle& conds,
                               const muon::edm::BatchSchema& schema,
                               std::string& error_out) override;

  [[nodiscard]] bool Accumulate(const muon::edm::BatchFrame& frame,
                                muon::pipeline::StageExecContext& ctx,
                                std::string& error_out) override;

  [[nodiscard]] bool FinalizeRun(muon::edm::FrameLease& out_lease,
                                 muon::pipeline::StageExecContext& ctx,
                                 std::string& error_out) override;

 private:
  muon::edm::SlotId digis_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  bool input_is_raw_{false};
  std::string output_csv_path_{};
  std::string snapshot_id_{"calib-run"};
  std::string device_id_{"shentie"};
  std::shared_ptr<const muon::conditions::v3::PlanarChannelMap> cmap_{};
  std::unordered_map<std::uint32_t, std::vector<std::int32_t>> samples_{};
  std::uint64_t total_frames_{0};
  std::uint64_t total_digis_{0};
};

void RegisterPedestalCalibratorStage();

}  // namespace muon::calibration
