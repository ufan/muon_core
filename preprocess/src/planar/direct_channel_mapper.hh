#pragma once

#include <string>
#include <unordered_set>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/types.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage.hh"
#include "v3_slice_lookup.hh"

namespace muon::preprocess {

[[nodiscard]] muon::edm::StripHit MakeMappedStripHit(
    const muon::edm::CalibDigi& digi,
    const detail::MappedChannelEntry& entry,
    const muon::conditions::v3::PlanarEffectiveGeometry* eff_geom,
    bool is_mux_resolved);

[[nodiscard]] std::unordered_set<int> ParseChipFilterCsv(const std::string& csv);

// Direct 1-to-1 channel mapper from CalibDigi -> StripHit via v3 ConditionsSlice.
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
  muon::conditions::v3::CondSlotId cmap_slot_{muon::conditions::v3::kInvalidCondSlotId};
  detail::EpochChannelMapHolder cmap_cache_{};
  std::unordered_set<int> chip_filter_{};
};

void RegisterDirectChannelMapperStage();

}  // namespace muon::preprocess
