#include "muon/recon/recon_stages.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "muon/conditions/detector_geometry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;

constexpr double kPi = 3.14159265358979323846;

// 1. StripClusterFinder: groups contiguous StripHits per (event_key, layer, axis) with max_gap.
class StripClusterFinder final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "StripClusterFinder",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Clusters nearby StripHits per (event, layer, axis) with gap tolerance & links member indices",
        {
            {"hits", "hits.strip", StripHit::kTypeName, true, false},
            {"clusters", "clusters.raw", Cluster1D::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    max_gap_ = static_cast<int>(cfg.params.GetInt("max_gap", 1));
    require_seed_ = cfg.params.GetBool("require_seed", false);
    min_cluster_charge_ = static_cast<float>(cfg.params.GetDouble("min_cluster_charge_fc", 0.0));
    return hits_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
    auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
    out.clear_keep_capacity();

    if (hits.empty()) {
      return true;
    }

    struct HitIdx {
      std::uint32_t row_idx;
      std::uint64_t event_key;
      std::int8_t layer;
      char axis;
      std::int16_t strip;
    };
    std::vector<HitIdx> order;
    order.reserve(hits.size());
    for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(hits.size()); ++i) {
      const auto& h = hits[i];
      if (h.layer < 0 || h.strip < 0 || (h.axis != 'X' && h.axis != 'Y')) {
        continue;
      }
      order.push_back({i, h.event_key, h.layer, h.axis, h.strip});
    }
    std::sort(order.begin(), order.end(), [](const HitIdx& a, const HitIdx& b) {
      if (a.event_key != b.event_key) return a.event_key < b.event_key;
      if (a.layer != b.layer) return a.layer < b.layer;
      if (a.axis != b.axis) return a.axis < b.axis;
      return a.strip < b.strip;
    });

    auto& rel_pool = out.relation_pool();
    std::size_t pos = 0U;
    while (pos < order.size()) {
      std::size_t end = pos + 1U;
      int gaps = 0;
      std::int16_t prev_strip = order[pos].strip;
      while (end < order.size() &&
             order[end].event_key == order[pos].event_key &&
             order[end].layer == order[pos].layer &&
             order[end].axis == order[pos].axis) {
        const int diff = static_cast<int>(order[end].strip) - static_cast<int>(prev_strip);
        if (diff <= max_gap_ + 1) {
          if (diff > 1) {
            gaps += (diff - 1);
          }
          prev_strip = order[end].strip;
          ++end;
        } else {
          break;
        }
      }

      float sum_q = 0.0f;
      float sum_adc = 0.0f;
      float max_sn = 0.0f;
      double sum_ws = 0.0;
      std::int16_t seed_strip = order[pos].strip;
      bool has_seed = false;
      std::uint64_t ticks = hits[order[pos].row_idx].unwrapped_ticks;
      std::uint32_t trig_id = hits[order[pos].row_idx].trigger_id;

      const std::uint32_t rel_first = static_cast<std::uint32_t>(rel_pool.size());
      for (std::size_t k = pos; k < end; ++k) {
        const std::uint32_t hidx = order[k].row_idx;
        rel_pool.push_back(hidx);
        const auto& h = hits[hidx];
        sum_q += h.charge_fc;
        sum_adc += h.signal_adc;
        if (h.sn_ratio > max_sn) {
          max_sn = h.sn_ratio;
          seed_strip = h.strip;
        }
        if (h.is_seed) {
          has_seed = true;
        }
        const double w = (h.charge_fc > 0.0f) ? static_cast<double>(h.charge_fc) : 1.0;
        sum_ws += w * static_cast<double>(h.strip);
      }

      if ((!require_seed_ || has_seed) && sum_q >= min_cluster_charge_) {
        Cluster1D c;
        c.event_key = order[pos].event_key;
        c.unwrapped_ticks = ticks;
        c.trigger_id = trig_id;
        c.first_hit_idx = rel_first;
        c.hit_count = static_cast<std::uint32_t>(end - pos);
        const double denom = (sum_q > 0.0f) ? static_cast<double>(sum_q)
                                            : static_cast<double>(end - pos);
        c.centroid_strip = static_cast<float>(sum_ws / denom);
        c.pos_local_mm = 0.0f;
        c.total_charge_fc = sum_q;
        c.total_signal_adc = sum_adc;
        c.max_sn = max_sn;
        c.seed_strip = seed_strip;
        c.strip_count = static_cast<std::uint16_t>(end - pos);
        c.gap_count = static_cast<std::uint16_t>(gaps);
        c.layer = order[pos].layer;
        c.axis = order[pos].axis;
        out.push_back(c);
      }

      pos = end;
    }
    return true;
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  int max_gap_{1};
  bool require_seed_{false};
  float min_cluster_charge_{0.0f};
};

// 2. ClusterCentroidFitter: refines cluster centroid and converts strip coordinate -> local mm.
class ClusterCentroidFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "ClusterCentroidFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Fits charge-weighted cluster centroids & converts to detector local mm coordinates",
        {
            {"hits", "hits.strip", StripHit::kTypeName, false, false},
            {"clusters_in", "clusters.raw", Cluster1D::kTypeName, true, false},
            {"clusters", "clusters", Cluster1D::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, false, error_out);
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    geom_ = conds.geometry;
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& ctx, std::string& /*error_out*/) override {
    const auto& in = frame.ConstColumn<Cluster1D>(in_slot_);
    auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
    out.clear_keep_capacity();
    out.reserve(in.size());

    const FlatTable<StripHit>* hits =
        (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_))
            ? &frame.ConstColumn<StripHit>(hits_slot_)
            : nullptr;
    const auto& rel_pool = in.relation_pool();

    for (auto c : in.rows()) {
      if (hits != nullptr && c.hit_count > 0U &&
          static_cast<std::size_t>(c.first_hit_idx) + c.hit_count <= rel_pool.size()) {
        double wsum = 0.0;
        double ws = 0.0;
        for (std::uint32_t k = 0U; k < c.hit_count; ++k) {
          const std::uint32_t ridx = rel_pool[c.first_hit_idx + k];
          if (ridx < hits->size()) {
            const auto& h = (*hits)[ridx];
            const double w = (h.signal_adc > 0.0f) ? static_cast<double>(h.signal_adc) : 1.0;
            wsum += w;
            ws += w * static_cast<double>(h.strip);
          }
        }
        if (wsum > 0.0) {
          c.centroid_strip = static_cast<float>(ws / wsum);
        }
      }
      if (geom_) {
        c.pos_local_mm = static_cast<float>(
            geom_->StripToLocalMm(c.layer, c.axis, static_cast<double>(c.centroid_strip)));
      } else {
        c.pos_local_mm = c.centroid_strip;
      }
      out.push_back(c);

      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("cluster_strip_count", static_cast<double>(c.strip_count), 0.0,
                                    32.0, 32U);
      }
    }
    return true;
  }

 private:
  SlotId hits_slot_{kInvalidSlotId};
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
};

// 3. TriggerEventBuilder: ordered M:1 sequencer + sliding-window trigger event aggregator.
class TriggerEventBuilder final : public IStage {
 public:
  StageDescriptor Describe() const override {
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

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, true, error_out);
    ev_clusters_slot_ =
        ResolveConfiguredSlot(cfg, desc, "event_clusters", schema, true, error_out);
    window_triggers_ = static_cast<std::size_t>(
        std::max<std::int64_t>(4, cfg.params.GetInt("window_triggers", 32)));
    events_per_frame_ = static_cast<std::size_t>(
        std::max<std::int64_t>(1, cfg.params.GetInt("events_per_frame", 16)));
    expected_layers_ = conds.geometry ? conds.geometry->layer_count() : 3U;
    open_events_.clear();
    open_order_.clear();
    emitted_batches_ = 0U;
    return in_slot_ != kInvalidSlotId && events_slot_ != kInvalidSlotId &&
           ev_clusters_slot_ != kInvalidSlotId;
  }

  bool ProcessWindowed(const FrameLease& in_lease,
                       std::vector<FrameLease>& out_leases,
                       StageExecContext& ctx,
                       std::string& error_out) override {
    if (!in_lease.valid()) {
      return true;
    }
    const auto& in_clusters = in_lease->ConstColumn<Cluster1D>(in_slot_);
    for (const auto& c : in_clusters.rows()) {
      auto it = open_events_.find(c.event_key);
      if (it == open_events_.end()) {
        OpenEvent oe;
        oe.event_key = c.event_key;
        oe.trigger_id = c.trigger_id;
        oe.t0_ns = c.unwrapped_ticks * 8ULL;
        it = open_events_.emplace(c.event_key, std::move(oe)).first;
        open_order_.push_back(c.event_key);
      }
      auto& oe = it->second;
      if (c.unwrapped_ticks > 0U &&
          (oe.t0_ns == 0U || c.unwrapped_ticks * 8ULL < oe.t0_ns)) {
        oe.t0_ns = c.unwrapped_ticks * 8ULL;
      }
      oe.clusters.push_back(c);
    }

    if (open_order_.size() > window_triggers_) {
      std::vector<OpenEvent> ready;
      while (open_order_.size() > window_triggers_) {
        const std::uint64_t key = open_order_.front();
        open_order_.pop_front();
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

  bool FlushWindowed(std::vector<FrameLease>& out_leases,
                     StageExecContext& ctx,
                     std::string& error_out) override {
    std::vector<OpenEvent> remaining;
    remaining.reserve(open_order_.size());
    while (!open_order_.empty()) {
      const std::uint64_t key = open_order_.front();
      open_order_.pop_front();
      auto it = open_events_.find(key);
      if (it != open_events_.end()) {
        remaining.push_back(std::move(it->second));
        open_events_.erase(it);
      }
    }
    for (auto& kv : open_events_) {
      remaining.push_back(std::move(kv.second));
    }
    open_events_.clear();
    return EmitEventBatches(remaining, /*flush_partial=*/true, out_leases, ctx, error_out);
  }

 private:
  struct OpenEvent {
    std::uint64_t event_key{0};
    std::uint32_t trigger_id{0};
    std::uint64_t t0_ns{0};
    std::vector<Cluster1D> clusters{};
  };

  bool EmitEventBatches(std::vector<OpenEvent>& newly_ready,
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
      FrameLease out_lease = ctx.event_depot->AcquireBlocking();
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
      out_lease->set_timestamp_ns(buffered_events_.front().t0_ns);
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
      out_leases.push_back(std::move(out_lease));
    }
    return true;
  }

  SlotId in_slot_{kInvalidSlotId};
  SlotId events_slot_{kInvalidSlotId};
  SlotId ev_clusters_slot_{kInvalidSlotId};
  std::size_t window_triggers_{32U};
  std::size_t events_per_frame_{16U};
  std::size_t expected_layers_{3U};
  std::map<std::uint64_t, OpenEvent> open_events_{};
  std::deque<std::uint64_t> open_order_{};
  std::deque<OpenEvent> buffered_events_{};
  std::uint64_t emitted_batches_{0U};
};

// 4. LayerSpacePointBuilder: pairs X & Y clusters per event & layer into 3D SpacePoints.
class LayerSpacePointBuilder final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "LayerSpacePointBuilder",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Combines X & Y clusters per detector layer into 3D SpacePoints",
        {
            {"events", "events", EventHeader::kTypeName, true, false},
            {"clusters", "event.clusters", Cluster1D::kTypeName, true, false},
            {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, true, error_out);
    clusters_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
    sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
    geom_ = conds.geometry;
    max_pairs_per_layer_ = static_cast<std::size_t>(
        std::max<std::int64_t>(1, cfg.params.GetInt("max_pairs_per_layer", 4)));
    return events_slot_ != kInvalidSlotId && clusters_slot_ != kInvalidSlotId &&
           sp_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    const auto& events = frame.ConstColumn<EventHeader>(events_slot_);
    const auto& clusters = frame.ConstColumn<Cluster1D>(clusters_slot_);
    auto& sp_out = frame.MutableColumn<SpacePoint>(sp_slot_);
    sp_out.clear_keep_capacity();

    const std::size_t n_ev = events.size();
    for (std::size_t ev_i = 0; ev_i < n_ev; ++ev_i) {
      const auto& ev = events[ev_i];
      sp_out.begin_event();

      // Collect per-layer X and Y cluster global row indices inside `clusters`.
      struct ClRef {
        std::uint32_t idx;
        const Cluster1D* ptr;
      };
      std::map<std::int8_t, std::pair<std::vector<ClRef>, std::vector<ClRef>>> by_layer;

      if (ev_i < clusters.EventCount()) {
        const auto slice = clusters.event_slice(ev_i);
        const std::uint32_t base_idx =
            (slice.data != nullptr)
                ? static_cast<std::uint32_t>(slice.data - clusters.rows().data())
                : 0U;
        for (std::size_t j = 0; j < slice.size; ++j) {
          const auto& c = slice[j];
          const std::uint32_t gidx = base_idx + static_cast<std::uint32_t>(j);
          if (c.axis == 'X') {
            by_layer[c.layer].first.push_back({gidx, &c});
          } else if (c.axis == 'Y') {
            by_layer[c.layer].second.push_back({gidx, &c});
          }
        }
      } else {
        for (std::uint32_t j = 0; j < static_cast<std::uint32_t>(clusters.size()); ++j) {
          const auto& c = clusters[j];
          if (c.event_key != ev.event_key) continue;
          if (c.axis == 'X') by_layer[c.layer].first.push_back({j, &c});
          if (c.axis == 'Y') by_layer[c.layer].second.push_back({j, &c});
        }
      }

      auto sort_desc = [](std::vector<ClRef>& vec) {
        std::sort(vec.begin(), vec.end(), [](const ClRef& a, const ClRef& b) {
          if (a.ptr->strip_count != b.ptr->strip_count) {
            return a.ptr->strip_count > b.ptr->strip_count;
          }
          return a.ptr->total_charge_fc > b.ptr->total_charge_fc;
        });
      };

      for (auto& [layer, xy] : by_layer) {
        if (xy.first.empty() || xy.second.empty()) {
          continue;
        }
        sort_desc(xy.first);
        sort_desc(xy.second);

        const double z_mm = (geom_ && geom_->Layer(layer) != nullptr)
                                ? geom_->Layer(layer)->z_mm
                                : static_cast<double>(layer) * -150.0;

        std::size_t emitted = 0U;
        for (const auto& xc : xy.first) {
          for (const auto& yc : xy.second) {
            if (emitted >= max_pairs_per_layer_) {
              break;
            }
            SpacePoint sp;
            sp.event_key = ev.event_key;
            sp.trigger_id = ev.trigger_id;
            sp.x_cluster = OneToOne<Cluster1D>{xc.idx};
            sp.y_cluster = OneToOne<Cluster1D>{yc.idx};
            sp.x_mm = static_cast<double>(xc.ptr->pos_local_mm);
            sp.y_mm = static_cast<double>(yc.ptr->pos_local_mm);
            sp.z_mm = z_mm;
            sp.x_charge_fc = xc.ptr->total_charge_fc;
            sp.y_charge_fc = yc.ptr->total_charge_fc;
            sp.x_cluster_size = xc.ptr->strip_count;
            sp.y_cluster_size = yc.ptr->strip_count;
            sp.layer = layer;
            sp_out.push_back(sp);
            ++emitted;
          }
          if (emitted >= max_pairs_per_layer_) {
            break;
          }
        }
      }
      sp_out.end_event();
    }
    return true;
  }

 private:
  SlotId events_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
  std::size_t max_pairs_per_layer_{4U};
};

namespace {

bool FitOlsTrackFromPoints(const std::vector<const SpacePoint*>& pts,
                           double max_rmse_mm,
                           Track& out) {
  const std::size_t n = pts.size();
  if (n < 2U) {
    return false;
  }
  double sz = 0.0, sx = 0.0, sy = 0.0;
  for (const auto* p : pts) {
    sz += p->z_mm;
    sx += p->x_mm;
    sy += p->y_mm;
  }
  const double dn = static_cast<double>(n);
  const double mz = sz / dn;
  const double mx = sx / dn;
  const double my = sy / dn;

  double szz = 0.0, szx = 0.0, szy = 0.0, sxx = 0.0, syy = 0.0;
  for (const auto* p : pts) {
    const double dz = p->z_mm - mz;
    const double dx = p->x_mm - mx;
    const double dy = p->y_mm - my;
    szz += dz * dz;
    szx += dz * dx;
    szy += dz * dy;
    sxx += dx * dx;
    syy += dy * dy;
  }
  if (szz <= 1e-9) {
    return false;
  }
  const double kx = szx / szz;
  const double ky = szy / szz;
  const double x0 = mx - kx * mz;
  const double y0 = my - ky * mz;

  double rss_x = 0.0;
  double rss_y = 0.0;
  for (const auto* p : pts) {
    const double ex = p->x_mm - (x0 + kx * p->z_mm);
    const double ey = p->y_mm - (y0 + ky * p->z_mm);
    rss_x += ex * ex;
    rss_y += ey * ey;
  }

  const double rmse_x = std::sqrt(rss_x / dn);
  const double rmse_y = std::sqrt(rss_y / dn);
  const double rmse_tot = std::hypot(rmse_x, rmse_y);
  if (max_rmse_mm > 0.0 && rmse_tot > max_rmse_mm) {
    return false;
  }

  out.event_key = pts[0]->event_key;
  out.trigger_id = pts[0]->trigger_id;
  out.ref_z_mm = 0.0;
  out.x0_mm = x0;
  out.y0_mm = y0;
  out.kx = kx;
  out.ky = ky;
  out.cov_x0_kx = szz > 0.0 ? (-mz / szz) : 0.0;
  out.cov_y0_ky = out.cov_x0_kx;
  out.rmse_x_mm = rmse_x;
  out.rmse_y_mm = rmse_y;
  out.r2_x = (sxx > 1e-12) ? std::max(0.0, 1.0 - rss_x / sxx) : 1.0;
  out.r2_y = (syy > 1e-12) ? std::max(0.0, 1.0 - rss_y / syy) : 1.0;
  out.chi2 = rss_x + rss_y;
  out.ndf = static_cast<std::uint16_t>((2U * n > 4U) ? (2U * n - 4U) : 1U);
  const double slope_r = std::hypot(kx, ky);
  out.theta_deg = std::atan(slope_r) * (180.0 / kPi);
  out.phi_deg = std::atan2(ky, kx) * (180.0 / kPi);
  out.n_spacepoints = static_cast<std::uint16_t>(n);
  out.n_layers_x = static_cast<std::uint16_t>(n);
  out.n_layers_y = static_cast<std::uint16_t>(n);
  out.quality_flags = 0U;
  return true;
}

}  // namespace

// 5. LinearTrackFitter: fits 3D straight cosmic ray tracks X(z), Y(z) from layer SpacePoints.
class LinearTrackFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "LinearTrackFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "OLS 3D straight-line track fitter across detector layers with RMSE quality selection",
        {
            {"events", "events", EventHeader::kTypeName, false, false},
            {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, false},
            {"tracks", "tracks", Track::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, false, error_out);
    sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
    tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
    min_layers_ = static_cast<std::size_t>(
        std::max<std::int64_t>(2, cfg.params.GetInt("min_layers", 3)));
    max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.max_track_rmse_mm);
    return sp_slot_ != kInvalidSlotId && tracks_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& ctx, std::string& /*error_out*/) override {
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    auto& tracks_out = frame.MutableColumn<Track>(tracks_slot_);
    tracks_out.clear_keep_capacity();

    const FlatTable<EventHeader>* events =
        (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_))
            ? &frame.ConstColumn<EventHeader>(events_slot_)
            : nullptr;

    const std::size_t n_ev = sp_tbl.EventCount();
    for (std::size_t ev_i = 0; ev_i < n_ev; ++ev_i) {
      const auto slice = sp_tbl.event_slice(ev_i);
      if (slice.empty()) {
        continue;
      }

      std::map<std::int8_t, std::vector<const SpacePoint*>> per_layer;
      for (const auto& sp : slice) {
        per_layer[sp.layer].push_back(&sp);
      }
      if (per_layer.size() < min_layers_) {
        continue;
      }

      std::vector<std::vector<const SpacePoint*>> layer_vecs;
      layer_vecs.reserve(per_layer.size());
      for (auto& kv : per_layer) {
        if (kv.second.size() > 4U) {
          kv.second.resize(4U);
        }
        layer_vecs.push_back(std::move(kv.second));
      }

      bool found_best = false;
      Track best_track{};
      double best_rmse = std::numeric_limits<double>::max();
      std::vector<const SpacePoint*> chosen(layer_vecs.size());

      std::function<void(std::size_t)> search = [&](std::size_t d) {
        if (d == layer_vecs.size()) {
          Track candidate{};
          if (FitOlsTrackFromPoints(chosen, max_rmse_mm_, candidate)) {
            const double tot = std::hypot(candidate.rmse_x_mm, candidate.rmse_y_mm);
            if (!found_best || tot < best_rmse) {
              best_rmse = tot;
              best_track = candidate;
              found_best = true;
            }
          }
          return;
        }
        for (const SpacePoint* p : layer_vecs[d]) {
          chosen[d] = p;
          search(d + 1U);
        }
      };
      search(0U);

      if (found_best) {
        if (events != nullptr && ev_i < events->size()) {
          best_track.t0_ns = (*events)[ev_i].t0_ns;
        }
        tracks_out.push_back(best_track);
        if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
          ctx.metrics->ObservePhysics("track_theta_deg", best_track.theta_deg, 0.0, 90.0, 45U);
        }
      }
    }
    return true;
  }

 private:
  SlotId events_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
  std::size_t min_layers_{3U};
  double max_rmse_mm_{10.0};
};

namespace {

void ApplyEulerSiteDeg(const std::array<double, 3>& rot_deg,
                       const std::array<double, 3>& origin_mm,
                       double& x,
                       double& y,
                       double& z) noexcept {
  const double to_rad = kPi / 180.0;
  if (rot_deg[0] != 0.0) {
    const double a = rot_deg[0] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double ny = c * y - s * z;
    const double nz = s * y + c * z;
    y = ny;
    z = nz;
  }
  if (rot_deg[1] != 0.0) {
    const double a = rot_deg[1] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double nx = c * x + s * z;
    const double nz = -s * x + c * z;
    x = nx;
    z = nz;
  }
  if (rot_deg[2] != 0.0) {
    const double a = rot_deg[2] * to_rad;
    const double c = std::cos(a), s = std::sin(a);
    const double nx = c * x - s * y;
    const double ny = s * x + c * y;
    x = nx;
    y = ny;
  }
  x += origin_mm[0];
  y += origin_mm[1];
  z += origin_mm[2];
}

}  // namespace

// 6. SiteFrameTransformer: transforms detector-local spacepoints & tracks into world coordinates.
class SiteFrameTransformer final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "SiteFrameTransformer",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Transforms local SpacePoints & Tracks into site world coordinate frame via DetectorGeometry",
        {
            {"spacepoints", "spacepoints", SpacePoint::kTypeName, false, false},
            {"tracks", "tracks", Track::kTypeName, true, false},
            {"spacepoints_world", "spacepoints.world", SpacePoint::kTypeName, false, true},
            {"tracks_world", "tracks.world", Track::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    sp_in_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, false, error_out);
    tracks_in_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
    sp_out_slot_ =
        ResolveConfiguredSlot(cfg, desc, "spacepoints_world", schema, false, error_out);
    tracks_out_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks_world", schema, true, error_out);
    geom_ = conds.geometry;
    return tracks_in_slot_ != kInvalidSlotId && tracks_out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext& /*ctx*/, std::string& /*error_out*/) override {
    if (sp_in_slot_ != kInvalidSlotId && sp_out_slot_ != kInvalidSlotId &&
        frame.SlotWritten(sp_in_slot_)) {
      const auto& sp_in = frame.ConstColumn<SpacePoint>(sp_in_slot_);
      auto& sp_out = frame.MutableColumn<SpacePoint>(sp_out_slot_);
      sp_out.clear_keep_capacity();
      sp_out.reserve(sp_in.size());
      for (auto sp : sp_in.rows()) {
        if (geom_) {
          double wx = 0.0, wy = 0.0, wz = 0.0;
          geom_->LocalToWorld(sp.layer, sp.x_mm, sp.y_mm, wx, wy, wz);
          sp.x_mm = wx;
          sp.y_mm = wy;
          sp.z_mm = wz;
        }
        sp_out.push_back(sp);
      }
    }

    const auto& tr_in = frame.ConstColumn<Track>(tracks_in_slot_);
    auto& tr_out = frame.MutableColumn<Track>(tracks_out_slot_);
    tr_out.clear_keep_capacity();
    tr_out.reserve(tr_in.size());

    for (auto tr : tr_in.rows()) {
      if (geom_) {
        double ax = tr.x0_mm;
        double ay = tr.y0_mm;
        double az = tr.ref_z_mm;
        double bx = tr.x0_mm + tr.kx * 100.0;
        double by = tr.y0_mm + tr.ky * 100.0;
        double bz = tr.ref_z_mm + 100.0;
        ApplyEulerSiteDeg(geom_->site_rotation_deg(), geom_->site_origin_mm(), ax, ay, az);
        ApplyEulerSiteDeg(geom_->site_rotation_deg(), geom_->site_origin_mm(), bx, by, bz);
        const double dz = bz - az;
        if (std::abs(dz) > 1e-6) {
          tr.kx = (bx - ax) / dz;
          tr.ky = (by - ay) / dz;
          tr.ref_z_mm = 0.0;
          tr.x0_mm = ax - tr.kx * az;
          tr.y0_mm = ay - tr.ky * az;
        } else {
          tr.x0_mm = ax;
          tr.y0_mm = ay;
          tr.ref_z_mm = az;
        }
        tr.theta_deg = std::atan(std::hypot(tr.kx, tr.ky)) * (180.0 / kPi);
        tr.phi_deg = std::atan2(tr.ky, tr.kx) * (180.0 / kPi);
      }
      tr_out.push_back(tr);
    }
    return true;
  }

 private:
  SlotId sp_in_slot_{kInvalidSlotId};
  SlotId tracks_in_slot_{kInvalidSlotId};
  SlotId sp_out_slot_{kInvalidSlotId};
  SlotId tracks_out_slot_{kInvalidSlotId};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_{};
};

// 7. MultiSourceSynchronizer: key-matching stream join merging muon tracks + auxiliary sensor stream.
class MultiSourceSynchronizer final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "MultiSourceSynchronizer",
        NodeKind::kStreamJoin,
        StageConcurrency::kParallel,
        "Key-matching multi-source fusion stage combining muon tracks & auxiliary sensor telemetry",
        {
            {"tracks", "tracks.world", Track::kTypeName, true, false},
            {"aux", "aux.samples", AuxSensorSample::kTypeName, true, false},
            {"fused", "events.fused", FusedEvent::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& /*conds*/,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
    aux_slot_ = ResolveConfiguredSlot(cfg, desc, "aux", schema, true, error_out);
    fused_slot_ = ResolveConfiguredSlot(cfg, desc, "fused", schema, true, error_out);
    join_on_ = cfg.params.GetString("join_on", "batch_id");
    return tracks_slot_ != kInvalidSlotId && aux_slot_ != kInvalidSlotId &&
           fused_slot_ != kInvalidSlotId;
  }

  std::uint64_t ExtractJoinKey(const FrameLease& lease, std::size_t /*input_idx*/) const override {
    if (!lease.valid()) {
      return 0U;
    }
    if (join_on_ == "event_key") {
      return lease.event_key();
    }
    return lease.batch_id();
  }

  bool ProcessJoin(const std::vector<FrameLease>& inputs,
                   FrameLease& out_lease,
                   StageExecContext& ctx,
                   std::string& error_out) override {
    if (inputs.size() < 2U || !inputs[0].valid() || !inputs[1].valid()) {
      error_out = "MultiSourceSynchronizer requires 2 valid input frames";
      return false;
    }
    muon::edm::FrameDepot* out_depot =
        (ctx.join_depot != nullptr) ? ctx.join_depot : ctx.event_depot;
    if (out_depot == nullptr) {
      error_out = "MultiSourceSynchronizer requires StageExecContext::event_depot or join_depot";
      return false;
    }

    const auto& tracks = inputs[0]->ConstColumn<Track>(tracks_slot_);
    const auto& aux = inputs[1]->ConstColumn<AuxSensorSample>(aux_slot_);

    out_lease = out_depot->AcquireBlocking();
    if (!out_lease.valid()) {
      error_out = "MultiSourceSynchronizer failed to acquire EventDepot FrameLease";
      return false;
    }
    out_lease->set_batch_id(inputs[0]->batch_id());
    out_lease->set_seq_no(inputs[0]->seq_no());
    out_lease->set_event_key(inputs[0]->event_key());
    out_lease->set_timestamp_ns(inputs[0]->timestamp_ns());
    out_lease->set_run_id(ctx.run_id);

    auto& fused = out_lease->MutableColumn<FusedEvent>(fused_slot_);
    fused.clear_keep_capacity();
    fused.reserve(tracks.size());

    AuxSensorSample fallback_aux{};
    const bool has_aux = !aux.empty();
    if (has_aux) {
      fallback_aux = aux[0];
    }

    for (std::size_t i = 0; i < tracks.size(); ++i) {
      const auto& tr = tracks[i];
      const AuxSensorSample& ax =
          has_aux ? aux[std::min(i, aux.size() - 1U)] : fallback_aux;

      FusedEvent fe;
      fe.event_key = tr.event_key;
      fe.trigger_id = tr.trigger_id;
      fe.t0_ns = tr.t0_ns;
      fe.world_x0_mm = tr.x0_mm + ax.pos_x_mm;
      fe.world_y0_mm = tr.y0_mm + ax.pos_y_mm;
      fe.world_z0_mm = tr.ref_z_mm + ax.pos_z_mm;
      const double norm = std::sqrt(tr.kx * tr.kx + tr.ky * tr.ky + 1.0);
      fe.dir_x = tr.kx / norm;
      fe.dir_y = tr.ky / norm;
      fe.dir_z = 1.0 / norm;
      fe.rmse_mm = std::hypot(tr.rmse_x_mm, tr.rmse_y_mm);
      fe.sensor_temp_c = ax.temp_c;
      fe.sensor_pressure_kpa = ax.pressure_kpa;
      fe.n_layers = static_cast<std::uint8_t>(tr.n_spacepoints);
      fused.push_back(fe);
    }
    return true;
  }

 private:
  SlotId tracks_slot_{kInvalidSlotId};
  SlotId aux_slot_{kInvalidSlotId};
  SlotId fused_slot_{kInvalidSlotId};
  std::string join_on_{"batch_id"};
};

struct AutoReconRegistrar {
  AutoReconRegistrar() { RegisterReconStages(); }
} g_auto_recon_registrar;

}  // namespace

void RegisterReconStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    auto& reg = StageRegistry::Instance();
    reg.RegisterType<StripClusterFinder>();
    reg.RegisterType<ClusterCentroidFitter>();
    reg.RegisterType<TriggerEventBuilder>();
    reg.RegisterType<LayerSpacePointBuilder>();
    reg.RegisterType<LinearTrackFitter>();
    reg.RegisterType<SiteFrameTransformer>();
    reg.RegisterType<MultiSourceSynchronizer>();
  });
}

}  // namespace muon::recon
