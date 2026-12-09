#include "planar/hit_combiner.hh"

#include <algorithm>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor HitCombiner::Describe() const {
  return {
      "HitCombiner",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Combines multiple parallel StripHit branch tables into one deterministically sorted StripHit table",
      {
          {"hits_a", "hits.direct", StripHit::kTypeName, true, false},
          {"hits_b", "hits.mux", StripHit::kTypeName, false, false},
          {"hits", "hits.strip", StripHit::kTypeName, true, true},
      },
  };
}

bool HitCombiner::Configure(const StageConfig& cfg,
                            const ConditionsBundle& /*conds*/,
                            const BatchSchema& schema,
                            std::string& error_out) {
  const auto desc = Describe();
  slot_a_ = ResolveConfiguredSlot(cfg, desc, "hits_a", schema, true, error_out);
  slot_b_ = ResolveConfiguredSlot(cfg, desc, "hits_b", schema, false, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  return slot_a_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool HitCombiner::Process(BatchFrame& frame,
                          StageExecContext& /*ctx*/,
                          std::string& /*error_out*/) {
  const auto& a = frame.ConstColumn<StripHit>(slot_a_);
  auto& out = frame.MutableColumn<StripHit>(out_slot_);
  out.clear_keep_capacity();

  std::size_t total = a.size();
  const FlatTable<StripHit>* b = nullptr;
  if (slot_b_ != kInvalidSlotId && frame.SlotWritten(slot_b_)) {
    b = &frame.ConstColumn<StripHit>(slot_b_);
    total += b->size();
  }
  out.reserve(total);
  for (const auto& h : a.rows()) {
    out.push_back(h);
  }
  if (b != nullptr) {
    for (const auto& h : b->rows()) {
      out.push_back(h);
    }
  }

  std::sort(out.rows().begin(), out.rows().end(), [](const StripHit& x, const StripHit& y) {
    if (x.event_key != y.event_key) return x.event_key < y.event_key;
    if (x.layer != y.layer) return x.layer < y.layer;
    if (x.axis != y.axis) return x.axis < y.axis;
    if (x.strip != y.strip) return x.strip < y.strip;
    // Prefer higher charge_fc / sn_ratio first so unique() keeps the stronger duplicate hit.
    if (x.charge_fc != y.charge_fc) return x.charge_fc > y.charge_fc;
    return x.sn_ratio > y.sn_ratio;
  });

  // Deduplicate identical (event_key, layer, axis, strip) rows across overlapping direct/mux configs.
  auto& rows = out.rows();
  rows.erase(std::unique(rows.begin(), rows.end(),
                         [](const StripHit& x, const StripHit& y) noexcept {
                           return x.event_key == y.event_key && x.layer == y.layer &&
                                  x.axis == y.axis && x.strip == y.strip;
                         }),
             rows.end());
  return true;
}

void RegisterHitCombinerStage() {
  StageRegistry::Instance().RegisterType<HitCombiner>();
}

}  // namespace muon::preprocess
