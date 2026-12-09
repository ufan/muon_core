#include "stages/space_point_merger.hh"

#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/tpc_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor SpacePointMerger::Describe() const {
  return {
      "SpacePointMerger",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Merges planar SpacePoints and/or TpcHit3D drift hits into canonical SpacePoint3D",
      {
          {"events", "events", EventHeader::kTypeName, false, false},
          {"spacepoints_a", "spacepoints.planar", SpacePoint::kTypeName, false, false},
          {"spacepoints_b", "spacepoints.extra", SpacePoint::kTypeName, false, false},
          {"tpc_hits", "hits.tpc", TpcHit3D::kTypeName, false, false},
          {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, true},
      },
  };
}

bool SpacePointMerger::Configure(const StageConfig& cfg,
                                 const ConditionsBundle& /*conds*/,
                                 const BatchSchema& schema,
                                 std::string& error_out) {
  const auto desc = Describe();
  events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, false, error_out);
  sp_a_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints_a", schema, false, error_out);
  sp_b_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints_b", schema, false, error_out);
  tpc_slot_ = ResolveConfiguredSlot(cfg, desc, "tpc_hits", schema, false, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
  return out_slot_ != kInvalidSlotId;
}

bool SpacePointMerger::Process(BatchFrame& frame,
                               StageExecContext& /*ctx*/,
                               std::string& /*error_out*/) {
  auto& out = frame.MutableColumn<SpacePoint>(out_slot_);
  out.clear_keep_capacity();

  std::map<std::uint64_t, std::vector<SpacePoint>> by_event;
  std::vector<std::uint64_t> event_order;
  if (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_)) {
    const auto& evs = frame.ConstColumn<EventHeader>(events_slot_);
    event_order.reserve(evs.size());
    for (const auto& ev : evs.rows()) {
      event_order.push_back(ev.event_key);
      (void)by_event[ev.event_key];
    }
  }

  auto ingest_sp = [&](SlotId slot) {
    if (slot == kInvalidSlotId || !frame.SlotWritten(slot)) return;
    const auto& tbl = frame.ConstColumn<SpacePoint>(slot);
    for (const auto& sp : tbl.rows()) {
      by_event[sp.event_key].push_back(sp);
    }
  };
  ingest_sp(sp_a_slot_);
  ingest_sp(sp_b_slot_);

  if (tpc_slot_ != kInvalidSlotId && frame.SlotWritten(tpc_slot_)) {
    const auto& tpc = frame.ConstColumn<TpcHit3D>(tpc_slot_);
    for (const auto& h : tpc.rows()) {
      SpacePoint sp;
      sp.event_key = h.event_key;
      sp.trigger_id = static_cast<std::uint32_t>(h.event_key);
      sp.x_mm = h.x_mm;
      sp.y_mm = h.y_mm;
      sp.z_mm = h.z_mm;
      const float sxy2 = h.sigma_xy_mm * h.sigma_xy_mm;
      const float sz2 = h.sigma_z_mm * h.sigma_z_mm;
      sp.cov_xx = (sxy2 > 0.0f) ? sxy2 : 0.36f;
      sp.cov_yy = (sxy2 > 0.0f) ? sxy2 : 0.36f;
      sp.cov_zz = (sz2 > 0.0f) ? sz2 : 1.0f;
      sp.time_ns = h.timestamp_ns;
      sp.charge_fc = h.charge_fc;
      sp.layer = IsValidDetId32(h.det_id) ? DetIdLayer(h.det_id) : static_cast<std::int8_t>(3);
      sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kTpcPad);
      sp.quality_flags = kSpacePointTpcDrift;
      by_event[sp.event_key].push_back(sp);
    }
  }

  const bool has_explicit_events =
      (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_));
  if (has_explicit_events) {
    for (const std::uint64_t ek : event_order) {
      out.begin_event();
      auto it = by_event.find(ek);
      if (it != by_event.end()) {
        for (const auto& sp : it->second) {
          out.push_back(sp);
        }
        by_event.erase(it);
      }
      out.end_event();
    }
  } else {
    for (auto& [ek, vec] : by_event) {
      (void)ek;
      out.begin_event();
      for (const auto& sp : vec) {
        out.push_back(sp);
      }
      out.end_event();
    }
  }
  return true;
}

std::uint64_t SpacePointMerger::ExtractJoinKey(const FrameLease& lease,
                                               std::size_t /*input_idx*/) const {
  return lease.valid() ? lease.batch_id() : 0U;
}

bool SpacePointMerger::ProcessJoin(const std::vector<FrameLease>& inputs,
                                   FrameLease& out_lease,
                                   StageExecContext& ctx,
                                   std::string& error_out) {
  if (inputs.empty() || !inputs[0].valid()) {
    error_out = "SpacePointMerger::ProcessJoin missing primary input";
    return false;
  }
  if (ctx.join_depot == nullptr) {
    error_out = "SpacePointMerger::ProcessJoin missing join_depot";
    return false;
  }
  out_lease = ctx.join_depot->AcquireOrGrow();
  if (!out_lease.valid()) {
    return false;
  }
  out_lease->set_batch_id(inputs[0].batch_id());
  out_lease->set_event_key(inputs[0].event_key());
  out_lease->set_seq_no(inputs[0].seq_no());
  out_lease->set_timestamp_ns(inputs[0]->timestamp_ns());
  out_lease->set_run_id(ctx.run_id);

  std::map<std::uint64_t, std::vector<SpacePoint>> by_event;
  std::vector<std::uint64_t> event_order;
  if (events_slot_ != kInvalidSlotId) {
    for (const auto& in : inputs) {
      if (in.valid() && in->SlotWritten(events_slot_)) {
        const auto& evs = in->ConstColumn<EventHeader>(events_slot_);
        auto& out_ev = out_lease->MutableColumn<EventHeader>(events_slot_);
        out_ev.clear_keep_capacity();
        for (const auto& ev : evs.rows()) {
          out_ev.push_back(ev);
          event_order.push_back(ev.event_key);
          (void)by_event[ev.event_key];
        }
        break;
      }
    }
  }

  for (const auto& in : inputs) {
    if (!in.valid()) continue;
    auto ingest_sp = [&](SlotId slot) {
      if (slot == kInvalidSlotId || !in->SlotWritten(slot)) return;
      const auto& tbl = in->ConstColumn<SpacePoint>(slot);
      for (const auto& sp : tbl.rows()) {
        by_event[sp.event_key].push_back(sp);
      }
    };
    ingest_sp(sp_a_slot_);
    ingest_sp(sp_b_slot_);

    if (tpc_slot_ != kInvalidSlotId && in->SlotWritten(tpc_slot_)) {
      const auto& tpc = in->ConstColumn<TpcHit3D>(tpc_slot_);
      for (const auto& h : tpc.rows()) {
        SpacePoint sp;
        sp.event_key = h.event_key;
        sp.trigger_id = static_cast<std::uint32_t>(h.event_key);
        sp.x_mm = h.x_mm;
        sp.y_mm = h.y_mm;
        sp.z_mm = h.z_mm;
        const float sxy2 = h.sigma_xy_mm * h.sigma_xy_mm;
        const float sz2 = h.sigma_z_mm * h.sigma_z_mm;
        sp.cov_xx = (sxy2 > 0.0f) ? sxy2 : 0.36f;
        sp.cov_yy = (sxy2 > 0.0f) ? sxy2 : 0.36f;
        sp.cov_zz = (sz2 > 0.0f) ? sz2 : 1.0f;
        sp.time_ns = h.timestamp_ns;
        sp.charge_fc = h.charge_fc;
        sp.layer = IsValidDetId32(h.det_id) ? DetIdLayer(h.det_id) : static_cast<std::int8_t>(3);
        sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kTpcPad);
        sp.quality_flags = kSpacePointTpcDrift;
        by_event[sp.event_key].push_back(sp);
      }
    }
  }

  auto& out = out_lease->MutableColumn<SpacePoint>(out_slot_);
  out.clear_keep_capacity();
  if (!event_order.empty()) {
    for (const std::uint64_t ek : event_order) {
      out.begin_event();
      auto it = by_event.find(ek);
      if (it != by_event.end()) {
        for (const auto& sp : it->second) {
          out.push_back(sp);
        }
        by_event.erase(it);
      }
      out.end_event();
    }
  } else {
    for (auto& [ek, vec] : by_event) {
      (void)ek;
      out.begin_event();
      for (const auto& sp : vec) {
        out.push_back(sp);
      }
      out.end_event();
    }
  }
  return true;
}

void RegisterSpacePointMergerStage() {
  StageRegistry::Instance().RegisterType<SpacePointMerger>();
}

}  // namespace muon::recon
