#pragma once

#include <memory>
#include <unordered_set>

#include "muon/conditions/channel_map.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage.hh"

namespace muon::preprocess {

// Shared helper building a StripHit from a CalibDigi and a ChannelMappingEntry
// with valid generalized DetID32 (`MakeDetId32(entry.layer, entry.axis, entry.strip)`).
[[nodiscard]] muon::edm::StripHit MakeMappedStripHit(
    const muon::edm::CalibDigi& digi,
    const muon::conditions::ChannelMappingEntry& entry,
    const muon::conditions::DetectorGeometry* geom,
    bool is_mux_resolved);

[[nodiscard]] std::unordered_set<int> ParseChipFilterCsv(const std::string& csv);

// Direct 1-to-1 channel mapper from CalibDigi -> StripHit via ChannelMap & DetectorGeometry.
class DirectChannelMapper final : public muon::pipeline::IStage {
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
  muon::edm::SlotId in_slot_{muon::edm::kInvalidSlotId};
  muon::edm::SlotId out_slot_{muon::edm::kInvalidSlotId};
  std::shared_ptr<const muon::conditions::ChannelMap> cmap_{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::unordered_set<int> chip_filter_{};
};

void RegisterDirectChannelMapperStage();

}  // namespace muon::preprocess
