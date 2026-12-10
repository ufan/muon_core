#include "stages/trigger_event_builder.hh"

#include <algorithm>
#include <cmath>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor TriggerEventBuilder::Describe() const {
  return {
      "TriggerEventBuilder",
      NodeKind::kOrderedWindow,
      StageConcurrency::kSerial,
      "M:1 ordered window builder assembling readout-level clusters into complete EventDepot frames",
      {
          {"clusters", "clusters", Cluster1D::kTypeName, true, false},
          {"events", "events", EventHeader::kTypeName, true, true},
          {"event_clusters", "event.clusters", Cluster1D::kTypeName, true, true},
      },
  };
}

bool TriggerEventBuilder::Configure(const StageConfig& cfg,
                                      const ConditionsBundle& conds,
                                      const BatchSchema& schema,
                                      std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, true, error_out);
  ev_clusters_slot_ =
      ResolveConfiguredSlot(cfg, desc, "event_clusters", schema, true, error_out);
  window_triggers_ = static_cast<std::size_t>(
      std::max<std::int64_t>(4, cfg.params.GetInt("window_triggers", 256)));
  events_per_frame_ = static_cast<std::size_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("events_per_frame", 16)));
  tick_ns_ = cfg.params.GetDouble("tick_ns", 8.0);
  if (tick_ns_ <= 0.0) {
    tick_ns_ = 8.0;
  }
  max_retired_keys_ = std::max<std::size_t>(4096U, window_triggers_ * 8U);
  expected_layers_ = conds.geometry ? conds.geometry->layer_count() : 3U;
  open_events_.clear();
  open_order_.clear();
  retired_set_.clear();
  retired_fifo_.clear();
  buffered_events_.clear();
  emitted_batches_ = 0U;
  last_run_id_.clear();
  return in_slot_ != kInvalidSlotId && events_slot_ != kInvalidSlotId &&
         ev_clusters_slot_ != kInvalidSlotId;
}

void TriggerEventBuilder::MarkRetired(std::uint64_t event_key) {
  if (retired_set_.insert(event_key).second) {
    retired_fifo_.push_back(event_key);
    while (retired_fifo_.size() > max_retired_keys_) {
      retired_set_.erase(retired_fifo_.front());
      retired_fifo_.pop_front();
    }
  }
}

bool TriggerEventBuilder::ProcessWindowed(const FrameLease& in_lease,
                                            std::vector<FrameLease>& out_leases,
                                            StageExecContext& ctx,
                                            std::string& error_out) {
  if (!in_lease.valid()) {
    return true;
  }
  // If run_id changed mid-stream (e.g. online campaign transition), flush open window and clear
  // retired event keys so trigger_ids restarting from 0 in the new run are never suppressed.
  if (!in_lease->run_id().empty() && !last_run_id_.empty() &&
      in_lease->run_id() != last_run_id_) {
    if (!FlushWindowed(out_leases, ctx, error_out)) {
      return false;
    }
    retired_set_.clear();
    retired_fifo_.clear();
  }
  if (!in_lease->run_id().empty()) {
    last_run_id_ = in_lease->run_id();
  }
  if (in_lease->timestamp_ns() > 0U) {
    last_input_timestamp_ns_ = in_lease->timestamp_ns();
  }
  const auto& in_clusters = in_lease->ConstColumn<Cluster1D>(in_slot_);
  for (const auto& c : in_clusters.rows()) {
    if (retired_set_.count(c.event_key) > 0U) {
      continue;
    }
    auto it = open_events_.find(c.event_key);
    if (it == open_events_.end()) {
      OpenEvent oe;
      oe.event_key = c.event_key;
      oe.trigger_id = c.trigger_id;
      oe.t0_ns = (c.unwrapped_ticks > 0U)
                     ? static_cast<std::uint64_t>(
                           std::llround(static_cast<double>(c.unwrapped_ticks) * tick_ns_))
                     : 0U;
      it = open_events_.emplace(c.event_key, std::move(oe)).first;
      open_order_.push_back(c.event_key);
    }
    auto& oe = it->second;
    if (c.unwrapped_ticks > 0U) {
      const auto t_c = static_cast<std::uint64_t>(
          std::llround(static_cast<double>(c.unwrapped_ticks) * tick_ns_));
      if (oe.t0_ns == 0U || t_c < oe.t0_ns) {
        oe.t0_ns = t_c;
      }
    }
    oe.clusters.push_back(c);
  }

  if (open_order_.size() > window_triggers_) {
    std::vector<OpenEvent> ready;
    while (open_order_.size() > window_triggers_) {
      const std::uint64_t key = open_order_.front();
      open_order_.pop_front();
      MarkRetired(key);
      auto it = open_events_.find(key);
      if (it != open_events_.end()) {
        ready.push_back(std::move(it->second));
        open_events_.erase(it);
      }
    }
    if (!EmitEventBatches(ready, /*flush_partial=*/false, out_leases, ctx, error_out)) {
      return false;
    }
  }
  return true;
}

bool TriggerEventBuilder::FlushWindowed(std::vector<FrameLease>& out_leases,
                                          StageExecContext& ctx,
                                          std::string& error_out) {
  std::vector<OpenEvent> remaining;
  remaining.reserve(open_order_.size());
  while (!open_order_.empty()) {
    const std::uint64_t key = open_order_.front();
    open_order_.pop_front();
    MarkRetired(key);
    auto it = open_events_.find(key);
    if (it != open_events_.end()) {
      remaining.push_back(std::move(it->second));
      open_events_.erase(it);
    }
  }
  for (auto& kv : open_events_) {
    MarkRetired(kv.first);
    remaining.push_back(std::move(kv.second));
  }
  open_events_.clear();
  return EmitEventBatches(remaining, /*flush_partial=*/true, out_leases, ctx, error_out);
}

bool TriggerEventBuilder::EmitEventBatches(std::vector<OpenEvent>& newly_ready,
                                             bool flush_partial,
                                             std::vector<FrameLease>& out_leases,
                                             StageExecContext& ctx,
                                             std::string& error_out) {
  if (ctx.event_depot == nullptr) {
    error_out = "TriggerEventBuilder requires StageExecContext::event_depot";
    return false;
  }
  for (auto& oe : newly_ready) {
    buffered_events_.push_back(std::move(oe));
  }
  while (buffered_events_.size() >= events_per_frame_ ||
         (flush_partial && !buffered_events_.empty())) {
    const std::size_t take = std::min(events_per_frame_, buffered_events_.size());
    FrameLease out_lease = ctx.event_depot->AcquireOrGrow();
    if (!out_lease.valid()) {
      error_out = "TriggerEventBuilder failed to acquire EventDepot FrameLease";
      return false;
    }
    auto& ev_tbl = out_lease->MutableColumn<EventHeader>(events_slot_);
    auto& cl_tbl = out_lease->MutableColumn<Cluster1D>(ev_clusters_slot_);
    ev_tbl.clear_keep_capacity();
    cl_tbl.clear_keep_capacity();
    ev_tbl.reserve(take);

    const std::uint64_t idx = emitted_batches_++;
    out_lease->set_batch_id(idx);
    out_lease->set_seq_no(idx);
    out_lease->set_event_key(buffered_events_.front().event_key);
    out_lease->set_timestamp_ns(
        last_input_timestamp_ns_ > 0U ? last_input_timestamp_ns_ : buffered_events_.front().t0_ns);
    out_lease->set_run_id(ctx.run_id);

    for (std::size_t i = 0; i < take; ++i) {
      const auto& oe = buffered_events_[i];
      EventHeader eh;
      eh.event_key = oe.event_key;
      eh.t0_ns = oe.t0_ns;
      eh.trigger_id = oe.trigger_id;
      eh.cluster_count = static_cast<std::uint32_t>(oe.clusters.size());

      std::uint16_t x_mask = 0U;
      std::uint16_t y_mask = 0U;
      float qsum = 0.0f;

      cl_tbl.begin_event();
      for (const auto& c : oe.clusters) {
        cl_tbl.push_back(c);
        qsum += c.total_charge_fc;
        if (c.layer >= 0 && c.layer < 16) {
          const auto bit = static_cast<std::uint16_t>(1U << c.layer);
          eh.fired_layer_mask |= bit;
          if (c.axis == 'X') x_mask |= bit;
          if (c.axis == 'Y') y_mask |= bit;
        }
      }
      cl_tbl.end_event();

      auto popcnt16 = [](std::uint16_t m) {
        std::uint8_t c = 0U;
        while (m != 0U) {
          c = static_cast<std::uint8_t>(c + (m & 1U));
          m >>= 1U;
        }
        return c;
      };
      eh.x_plane_count = popcnt16(x_mask);
      eh.y_plane_count = popcnt16(y_mask);
      eh.event_status = (expected_layers_ > 0U &&
                         (eh.x_plane_count < expected_layers_ ||
                          eh.y_plane_count < expected_layers_))
                            ? 1U
                            : 0U;
      eh.total_charge_fc = qsum;
      ev_tbl.push_back(eh);
    }
    buffered_events_.erase(buffered_events_.begin(),
                           buffered_events_.begin() + static_cast<std::ptrdiff_t>(take));
    if (ctx.window_emit) {
      ctx.window_emit(std::move(out_lease));
    } else {
      out_leases.push_back(std::move(out_lease));
    }
  }
  return true;
}

void RegisterTriggerEventBuilderStage() {
  StageRegistry::Instance().RegisterType<TriggerEventBuilder>();
}

}  // namespace muon::recon
