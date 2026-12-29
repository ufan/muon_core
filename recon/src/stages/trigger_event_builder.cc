#include "stages/trigger_event_builder.hh"

#include <algorithm>
#include <cmath>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "v3_recon_helpers.hh"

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
          {"diags", "chips.diag", ChipDiag::kTypeName, false, false},
          {"events", "events", EventHeader::kTypeName, true, true},
          {"event_clusters", "event.clusters", Cluster1D::kTypeName, true, true},
          {"event_diags", "event.chips.diag", ChipDiag::kTypeName, false, true},
      },
  };
}

bool TriggerEventBuilder::Configure(const StageConfig& cfg,
                                      const ConditionsBundle& conds,
                                      const BatchSchema& schema,
                                      std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  diags_in_slot_ = ResolveConfiguredSlot(cfg, desc, "diags", schema, false, error_out);
  events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, true, error_out);
  ev_clusters_slot_ =
      ResolveConfiguredSlot(cfg, desc, "event_clusters", schema, true, error_out);
  ev_diags_slot_ =
      ResolveConfiguredSlot(cfg, desc, "event_diags", schema, false, error_out);
  window_triggers_ = static_cast<std::size_t>(
      std::max<std::int64_t>(4, cfg.params.GetInt("window_triggers", 256)));
  events_per_frame_ = static_cast<std::size_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("events_per_frame", 16)));
  tick_ns_ = cfg.params.GetDouble("tick_ns", 8.0);
  if (tick_ns_ <= 0.0) {
    tick_ns_ = 8.0;
  }
  max_retired_keys_ = std::max<std::size_t>(4096U, window_triggers_ * 8U);
  dut_chambers_.clear();
  for (std::int32_t c : conds.tuning.dut_chambers) dut_chambers_.insert(c);
  disabled_chambers_.clear();
  for (std::int32_t c : conds.tuning.disabled_chambers) disabled_chambers_.insert(c);
  has_explicit_expected_layers_ = cfg.params.Has("expected_layers");
  expected_layers_ = 3U;
  if (has_explicit_expected_layers_) {
    expected_layers_ = static_cast<std::size_t>(
        std::max<std::int64_t>(0, cfg.params.GetInt("expected_layers", 3)));
  } else if (const auto g = detail::ResolveEffectiveGeometry(conds.initial_slice.get())) {
    const std::size_t trk = detail::CountTrackerChambers(g.get(), dut_chambers_, disabled_chambers_);
    if (trk > 0U) {
      expected_layers_ = trk;
    }
  }
  burst_plane_cluster_threshold_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("burst_plane_cluster_threshold", 20)));
  burst_plane_strip_threshold_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("burst_plane_strip_threshold", 64)));
  burst_min_saturated_planes_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("burst_min_saturated_planes", 3)));
  burst_total_cluster_threshold_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("burst_total_cluster_threshold", 192)));
  max_open_dwell_ns_ = static_cast<std::uint64_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("max_open_dwell_ms", 500))) *
      1'000'000ULL;
  open_events_.clear();
  open_order_.clear();
  retired_set_.clear();
  retired_fifo_.clear();
  buffered_events_.clear();
  open_cluster_events_ = 0U;
  saw_input_diags_ = false;
  emitted_batches_ = 0U;
  last_input_timestamp_ns_ = 0U;
  last_emit_wall_ns_ = 0U;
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
    last_emit_wall_ns_ = 0U;
  }
  if (!in_lease->run_id().empty()) {
    last_run_id_ = in_lease->run_id();
  }
  constexpr std::uint64_t kMinUtcEpochNs = 946'684'800'000'000'000ULL;  // 2000-01-01T00:00:00Z
  const std::uint64_t wall_ns = in_lease->timestamp_ns();
  const bool is_utc_online = (wall_ns >= kMinUtcEpochNs) && (max_open_dwell_ns_ > 0U);
  if (wall_ns > 0U) {
    last_input_timestamp_ns_ = wall_ns;
  }

  auto find_or_open = [&](std::uint64_t ekey,
                          std::uint32_t trig_id,
                          std::uint64_t unwrapped_ticks) -> OpenEvent& {
    auto it = open_events_.find(ekey);
    if (it == open_events_.end()) {
      OpenEvent oe;
      oe.event_key = ekey;
      oe.trigger_id = trig_id;
      oe.t0_ns = (unwrapped_ticks > 0U)
                     ? static_cast<std::uint64_t>(
                           std::llround(static_cast<double>(unwrapped_ticks) * tick_ns_))
                     : 0U;
      oe.first_seen_wall_ns = is_utc_online ? wall_ns : 0U;
      oe.batch_timestamp_ns = wall_ns;
      oe.exposure_epoch_idx = in_lease->exposure_epoch_idx();
      oe.slice_opaque = in_lease->conditions_slice_opaque();
      it = open_events_.emplace(ekey, std::move(oe)).first;
      open_order_.push_back(ekey);
    }
    auto& oe = it->second;
    if (unwrapped_ticks > 0U) {
      const auto t_c = static_cast<std::uint64_t>(
          std::llround(static_cast<double>(unwrapped_ticks) * tick_ns_));
      if (oe.t0_ns == 0U || t_c < oe.t0_ns) {
        oe.t0_ns = t_c;
      }
    }
    return oe;
  };

  const auto& in_clusters = in_lease->ConstColumn<Cluster1D>(in_slot_);
  for (const auto& c : in_clusters.rows()) {
    if (retired_set_.count(c.event_key) > 0U) {
      continue;
    }
    auto& oe = find_or_open(c.event_key, c.trigger_id, c.unwrapped_ticks);
    if (!oe.has_clusters) {
      oe.has_clusters = true;
      oe.trigger_id = c.trigger_id;
      oe.batch_timestamp_ns = wall_ns;
      oe.exposure_epoch_idx = in_lease->exposure_epoch_idx();
      oe.slice_opaque = in_lease->conditions_slice_opaque();
      ++open_cluster_events_;
    }
    oe.clusters.push_back(c);
  }

  if (diags_in_slot_ != kInvalidSlotId && in_lease->SlotWritten(diags_in_slot_)) {
    saw_input_diags_ = true;
    const auto& in_diags = in_lease->ConstColumn<ChipDiag>(diags_in_slot_);
    for (const auto& cd : in_diags.rows()) {
      std::uint64_t diag_key = cd.event_key;
      if (diag_key == 0U && cd.trigger_id != 0U &&
          open_events_.find(0U) == open_events_.end() &&
          open_events_.find(static_cast<std::uint64_t>(cd.trigger_id)) != open_events_.end()) {
        diag_key = static_cast<std::uint64_t>(cd.trigger_id);
      }
      if (retired_set_.count(diag_key) > 0U) {
        continue;
      }
      auto& oe = find_or_open(diag_key, cd.trigger_id, cd.unwrapped_ticks);
      oe.diags.push_back(cd);
    }
  }

  const std::size_t max_open_total = std::max<std::size_t>(window_triggers_ * 4U, 32U);
  std::vector<OpenEvent> ready;
  while (!open_order_.empty()) {
    bool should_pop =
        (open_cluster_events_ > window_triggers_) || (open_order_.size() > max_open_total);
    if (!should_pop && is_utc_online) {
      auto front_it = open_events_.find(open_order_.front());
      if (front_it != open_events_.end() && front_it->second.first_seen_wall_ns > 0U &&
          wall_ns >= front_it->second.first_seen_wall_ns + max_open_dwell_ns_) {
        should_pop = true;
      }
    }
    if (!should_pop) {
      break;
    }
    const std::uint64_t key = open_order_.front();
    open_order_.pop_front();
    MarkRetired(key);
    auto it = open_events_.find(key);
    if (it != open_events_.end()) {
      if (it->second.has_clusters && !it->second.clusters.empty()) {
        if (open_cluster_events_ > 0U) --open_cluster_events_;
        ready.push_back(std::move(it->second));
      }
      open_events_.erase(it);
    }
  }
  const bool time_flush =
      is_utc_online && (!ready.empty() || !buffered_events_.empty()) &&
      (last_emit_wall_ns_ == 0U || wall_ns >= last_emit_wall_ns_ + max_open_dwell_ns_);
  if (!ready.empty() || time_flush) {
    const std::uint64_t before_emitted = emitted_batches_;
    if (!EmitEventBatches(ready, /*flush_partial=*/time_flush, out_leases, ctx, error_out)) {
      return false;
    }
    if (is_utc_online && emitted_batches_ > before_emitted) {
      last_emit_wall_ns_ = wall_ns;
    }
  }
  return true;
}

bool TriggerEventBuilder::FlushWindowed(std::vector<FrameLease>& out_leases,
                                          StageExecContext& ctx,
                                          std::string& error_out) {
  std::vector<OpenEvent> remaining;
  remaining.reserve(open_cluster_events_);
  while (!open_order_.empty()) {
    const std::uint64_t key = open_order_.front();
    open_order_.pop_front();
    MarkRetired(key);
    auto it = open_events_.find(key);
    if (it != open_events_.end()) {
      if (it->second.has_clusters && !it->second.clusters.empty()) {
        remaining.push_back(std::move(it->second));
      }
      open_events_.erase(it);
    }
  }
  for (auto& kv : open_events_) {
    MarkRetired(kv.first);
    if (kv.second.has_clusters && !kv.second.clusters.empty()) {
      remaining.push_back(std::move(kv.second));
    }
  }
  open_events_.clear();
  open_cluster_events_ = 0U;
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
  while (!buffered_events_.empty()) {
    const std::uint32_t front_epoch = buffered_events_.front().exposure_epoch_idx;
    std::size_t same_epoch_count = 0U;
    while (same_epoch_count < buffered_events_.size() &&
           same_epoch_count < events_per_frame_ &&
           buffered_events_[same_epoch_count].exposure_epoch_idx == front_epoch) {
      ++same_epoch_count;
    }
    const bool epoch_boundary_reached =
        same_epoch_count < buffered_events_.size() &&
        buffered_events_[same_epoch_count].exposure_epoch_idx != front_epoch;
    if (!flush_partial && same_epoch_count < events_per_frame_ && !epoch_boundary_reached) {
      break;
    }
    const std::size_t take = same_epoch_count;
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
    bool any_batch_diags = saw_input_diags_;
    std::size_t total_batch_diags = 0U;
    for (std::size_t i = 0U; i < take; ++i) {
      total_batch_diags += buffered_events_[i].diags.size();
      if (!buffered_events_[i].diags.empty()) {
        any_batch_diags = true;
      }
    }
    const bool emit_diags = (ev_diags_slot_ != kInvalidSlotId) && any_batch_diags;
    FlatTable<ChipDiag>* diag_tbl =
        emit_diags ? &out_lease->MutableColumn<ChipDiag>(ev_diags_slot_) : nullptr;
    if (diag_tbl != nullptr) {
      diag_tbl->clear_keep_capacity();
      diag_tbl->reserve(total_batch_diags, take);
    }

    const std::uint64_t idx = emitted_batches_++;
    out_lease->set_batch_id(idx);
    out_lease->set_seq_no(idx);
    out_lease->set_event_key(buffered_events_.front().event_key);
    out_lease->set_exposure_epoch_idx(front_epoch);
    if (buffered_events_.front().slice_opaque) {
      out_lease->SetConditionsSliceOpaque(buffered_events_.front().slice_opaque);
    }
    const std::uint64_t ts = buffered_events_.front().batch_timestamp_ns > 0U
                                 ? buffered_events_.front().batch_timestamp_ns
                                 : (last_input_timestamp_ns_ > 0U ? last_input_timestamp_ns_
                                                                  : buffered_events_.front().t0_ns);
    out_lease->set_timestamp_ns(ts);
    out_lease->set_run_id(!last_run_id_.empty() ? last_run_id_ : ctx.run_id);

    std::size_t batch_burst_events = 0U;
    for (std::size_t i = 0; i < take; ++i) {
      const auto& oe = buffered_events_[i];
      EventHeader eh;
      eh.event_key = oe.event_key;
      eh.t0_ns = oe.t0_ns;
      eh.trigger_id = oe.trigger_id;
      eh.cluster_count = static_cast<std::uint32_t>(oe.clusters.size());

      std::uint16_t x_mask = 0U;
      std::uint16_t y_mask = 0U;
      std::uint16_t plane_clusters[16][2]{};
      std::uint16_t plane_strips[16][2]{};
      float qsum = 0.0f;
      bool has_ped_fallback = false;

      cl_tbl.begin_event();
      for (const auto& c : oe.clusters) {
        cl_tbl.push_back(c);
        qsum += c.total_charge_fc;
        if ((c.calib_flags & kCalibFlagPedFallback) != 0U) {
          has_ped_fallback = true;
        }
        if (c.layer >= 0 && c.layer < 16) {
          const auto bit = static_cast<std::uint16_t>(1U << c.layer);
          eh.fired_layer_mask |= bit;
          if (c.axis == 'X') {
            x_mask |= bit;
            ++plane_clusters[c.layer][0];
            plane_strips[c.layer][0] = static_cast<std::uint16_t>(
                std::min<std::uint32_t>(65535U,
                                        static_cast<std::uint32_t>(plane_strips[c.layer][0]) +
                                            static_cast<std::uint32_t>(c.strip_count)));
          } else if (c.axis == 'Y') {
            y_mask |= bit;
            ++plane_clusters[c.layer][1];
            plane_strips[c.layer][1] = static_cast<std::uint16_t>(
                std::min<std::uint32_t>(65535U,
                                        static_cast<std::uint32_t>(plane_strips[c.layer][1]) +
                                            static_cast<std::uint32_t>(c.strip_count)));
          }
        }
      }
      cl_tbl.end_event();

      if (diag_tbl != nullptr) {
        diag_tbl->begin_event();
        for (const auto& cd : oe.diags) {
          diag_tbl->push_back(cd);
        }
        diag_tbl->end_event();
      }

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
      std::uint8_t status = kEventStatusComplete;
      if (expected_layers_ > 0U &&
          (eh.x_plane_count < expected_layers_ || eh.y_plane_count < expected_layers_)) {
        status |= kEventStatusPartialWindow;
      }

      const auto eff_geom = detail::ResolveEffectiveGeometry(ctx.slice);
      if (!has_explicit_expected_layers_ && eff_geom) {
        const std::size_t trk =
            detail::CountTrackerChambers(eff_geom.get(), dut_chambers_, disabled_chambers_);
        if (trk > 0U) {
          expected_layers_ = trk;
        }
      }
      const std::size_t eff_cl_thr =
          has_ped_fallback ? (burst_plane_cluster_threshold_ * 2U) : burst_plane_cluster_threshold_;
      const std::size_t eff_st_thr =
          has_ped_fallback ? (burst_plane_strip_threshold_ * 2U) : burst_plane_strip_threshold_;
      std::size_t saturated_planes = 0U;
      std::size_t tracker_clusters = 0U;
      for (std::size_t l = 0U; l < 16U; ++l) {
        if (detail::IsChamberDisabledOrDut(static_cast<std::int32_t>(l), eff_geom.get(),
                                           dut_chambers_, disabled_chambers_, true)) {
          continue;
        }
        tracker_clusters += plane_clusters[l][0] + plane_clusters[l][1];
        for (std::size_t a = 0U; a < 2U; ++a) {
          const bool cl_sat = eff_cl_thr > 0U && plane_clusters[l][a] >= eff_cl_thr;
          const bool st_sat = eff_st_thr > 0U && plane_strips[l][a] >= eff_st_thr;
          if (cl_sat || st_sat) {
            ++saturated_planes;
          }
        }
      }
      const bool is_burst =
          (burst_min_saturated_planes_ > 0U && saturated_planes >= burst_min_saturated_planes_) ||
          (burst_total_cluster_threshold_ > 0U &&
           tracker_clusters >= burst_total_cluster_threshold_);
      if (is_burst) {
        status |= kEventStatusCoherentBurst;
        ++batch_burst_events;
      }
      if (has_ped_fallback) {
        status |= kEventStatusPedFallback;
      }

      eh.event_status = status;
      eh.total_charge_fc = qsum;
      ev_tbl.push_back(eh);
    }
    out_lease->MarkSlotWritten(events_slot_);
    out_lease->MarkSlotWritten(ev_clusters_slot_);
    if (diag_tbl != nullptr) {
      out_lease->MarkSlotWritten(ev_diags_slot_);
    }
    if (ctx.metrics != nullptr && batch_burst_events > 0U) {
      ctx.metrics->AddCustomGauge("event_coherent_burst_count",
                                  static_cast<double>(batch_burst_events));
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
