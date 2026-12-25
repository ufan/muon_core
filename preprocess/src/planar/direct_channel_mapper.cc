#include "planar/direct_channel_mapper.hh"

#include <cstdlib>
#include <sstream>

#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

StripHit MakeMappedStripHit(const CalibDigi& digi,
                            const detail::MappedChannelEntry& entry,
                            const PlanarEffectiveGeometry* eff_geom,
                            bool is_mux_resolved) {
  StripHit h;
  h.event_key = digi.event_key;
  h.unwrapped_ticks = digi.unwrapped_ticks;
  h.trigger_id = digi.trigger_id;
  h.det_id32 = MakeDetId32(static_cast<int>(entry.chamber_id), entry.axis, entry.strip,
                           SubdetKind::kPlanarStrip);
  h.elec_id32 =
      (digi.elec_id32 != 0U) ? digi.elec_id32 : MakeFx3ElecId(digi.adm, digi.chip, digi.ch);
  h.charge_fc = digi.charge_fc;
  h.signal_adc = digi.signal_adc;
  h.sn_ratio = digi.sn_ratio;
  h.strip_pos_mm = static_cast<float>(
      detail::StripToLocalPosMm(eff_geom, entry.chamber_id, entry.axis, entry.strip));
  h.strip = static_cast<std::int16_t>(entry.strip);
  h.layer = static_cast<std::int8_t>(entry.chamber_id);
  h.axis = entry.axis;
  h.adm = digi.adm;
  h.chip = digi.chip;
  h.ch = digi.ch;
  h.is_seed = (digi.flags & kCalibFlagSeed) != 0U;
  h.is_mux_resolved = is_mux_resolved;
  h.calib_flags = digi.flags;
  return h;
}

std::unordered_set<int> ParseChipFilterCsv(const std::string& csv) {
  std::unordered_set<int> out;
  if (csv.empty()) {
    return out;
  }
  std::stringstream ss(csv);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (!item.empty()) {
      out.insert(std::atoi(item.c_str()));
    }
  }
  return out;
}

StageDescriptor DirectChannelMapper::Describe() const {
  return {
      "DirectChannelMapper",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Maps CalibDigi (elec_id) -> StripHit using v3 PlanarChannelMap & PlanarEffectiveGeometry",
      {
          {"digis", "digis.zs", CalibDigi::kTypeName, true, false},
          {"hits", "hits.strip", StripHit::kTypeName, true, true},
      },
  };
}

bool DirectChannelMapper::Configure(const StageConfig& cfg,
                                    const ConditionsBundle& /*conds*/,
                                    const BatchSchema& schema,
                                    std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }
  cmap_slot_ = ConditionTypeRegistry::Instance().SlotForType(PlanarChannelMap::kTypeId);
  chip_filter_ = ParseChipFilterCsv(cfg.params.GetString("adm_chips"));
  return true;
}

bool DirectChannelMapper::Process(BatchFrame& frame,
                                  StageExecContext& ctx,
                                  std::string& error_out) {
  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  if (slice == nullptr) {
    error_out = "DirectChannelMapper missing ConditionsSlice (kFailFastProduction)";
    return false;
  }
  const auto cmap = cmap_cache_.Get(slice->Get<PlanarChannelMap>(cmap_slot_));
  if (!cmap) {
    error_out = "DirectChannelMapper missing PlanarChannelMap in ConditionsSlice";
    return false;
  }
  const auto eff_geom = slice->GetDerived<PlanarEffectiveGeometry>();

  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<StripHit>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  for (const auto& d : in.rows()) {
    if (!chip_filter_.empty() && chip_filter_.count(static_cast<int>(d.chip)) == 0U) {
      continue;
    }
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const auto* entry = cmap->LookupByElecId(eid);
    if (entry == nullptr || !entry->connected || entry->chamber_id < 0 || entry->strip < 0) {
      continue;
    }
    out.push_back(MakeMappedStripHit(d, *entry, eff_geom.get(), false));
  }
  return true;
}

void RegisterDirectChannelMapperStage() {
  StageRegistry::Instance().RegisterType<DirectChannelMapper>();
}

}  // namespace muon::preprocess
