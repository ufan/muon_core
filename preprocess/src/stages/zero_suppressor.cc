#include "stages/zero_suppressor.hh"

#include <algorithm>
#include <cstdint>
#include <unordered_set>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor ZeroSuppressor::Describe() const {
  return {
      "ZeroSuppressor",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Filters calibrated digis using seed/adjacent-neighbor S/N and minimum signal thresholds",
      {
          {"digis_in", "digis.gain", CalibDigi::kTypeName, true, false},
          {"digis_out", "digis.zs", CalibDigi::kTypeName, true, true},
      },
  };
}

bool ZeroSuppressor::Configure(const StageConfig& cfg,
                               const ConditionsBundle& conds,
                               const BatchSchema& schema,
                               std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_in", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "digis_out", schema, true, error_out);
  cmap_ = conds.channel_map;
  seed_sn_ = static_cast<float>(cfg.params.GetDouble("seed_sn", conds.seed_sn));
  neighbor_sn_ = static_cast<float>(cfg.params.GetDouble("neighbor_sn", conds.neighbor_sn));
  min_signal_adc_ = static_cast<float>(
      cfg.params.GetDouble("min_signal_adc", conds.min_signal_adc));
  neighbor_radius_ = static_cast<int>(
      std::max<std::int64_t>(1, cfg.params.GetInt("neighbor_radius", 1)));
  hot_strip_occupancy_limit_ =
      std::max(0.0, cfg.params.GetDouble("hot_strip_occupancy_limit", 0.0));
  hot_strip_window_events_ = static_cast<std::size_t>(
      std::max<std::int64_t>(100, cfg.params.GetInt("hot_strip_window_events", 1000)));
  {
    std::lock_guard<std::mutex> lk(hot_mu_);
    hot_window_events_ = 0;
    hot_seed_counts_.clear();
    quarantined_eids_.clear();
  }
  return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool ZeroSuppressor::Process(BatchFrame& frame,
                             StageExecContext& ctx,
                             std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<CalibDigi>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  // Pass 1: collect all seeds indexed both by (event_key, det_id32) when ChannelMap
  // is known and by (event_key, elec_id32) for electronics-channel adjacency fallback.
  struct SeedKey {
    std::uint64_t event_key;
    std::uint32_t id;
    bool operator==(const SeedKey& o) const noexcept {
      return event_key == o.event_key && id == o.id;
    }
  };
  struct SeedKeyHash {
    std::size_t operator()(const SeedKey& k) const noexcept {
      return std::hash<std::uint64_t>{}(k.event_key) ^
             (std::hash<std::uint32_t>{}(k.id) * 0x9E3779B97F4A7C15ULL);
    }
  };

  std::unordered_set<SeedKey, SeedKeyHash> det_seeds;
  std::unordered_set<SeedKey, SeedKeyHash> elec_seeds;
  det_seeds.reserve(in.size() / 4U + 8U);
  elec_seeds.reserve(in.size() / 4U + 8U);

  if (hot_strip_occupancy_limit_ > 0.0) {
    std::unordered_set<std::uint64_t> batch_events;
    std::vector<std::uint32_t> batch_seed_eids;
    for (const auto& d : in.rows()) {
      batch_events.insert(d.event_key);
      if ((d.flags & kCalibFlagMasked) != 0U) continue;
      if (d.signal_adc >= min_signal_adc_ && d.sn_ratio >= seed_sn_) {
        const std::uint32_t eid =
            (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
        batch_seed_eids.push_back(eid);
      }
    }
    std::size_t quarantined_n = 0U;
    {
      std::lock_guard<std::mutex> lk(hot_mu_);
      hot_window_events_ += static_cast<std::uint64_t>(std::max<std::size_t>(1U, batch_events.size()));
      for (const auto eid : batch_seed_eids) {
        ++hot_seed_counts_[eid];
      }
      if (hot_window_events_ >= 100U) {
        const double denom = static_cast<double>(hot_window_events_);
        for (const auto& kv : hot_seed_counts_) {
          if (static_cast<double>(kv.second) / denom >= hot_strip_occupancy_limit_) {
            quarantined_eids_.insert(kv.first);
          }
        }
        if (hot_window_events_ >= hot_strip_window_events_) {
          hot_window_events_ = 0;
          hot_seed_counts_.clear();
        }
      }
      quarantined_n = quarantined_eids_.size();
    }
    if (ctx.metrics != nullptr && quarantined_n > 0U) {
      ctx.metrics->SetCustomGauge("hot_strips_quarantined", static_cast<double>(quarantined_n));
    }
  }

  auto is_quarantined = [&](std::uint32_t eid) -> bool {
    if (hot_strip_occupancy_limit_ <= 0.0) return false;
    std::lock_guard<std::mutex> lk(hot_mu_);
    return quarantined_eids_.count(eid) > 0U;
  };

  for (const auto& d : in.rows()) {
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    if (d.signal_adc < min_signal_adc_ || d.sn_ratio < seed_sn_) {
      continue;
    }
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    if (is_quarantined(eid)) {
      continue;
    }
    elec_seeds.insert(SeedKey{d.event_key, eid});
    if (cmap_) {
      if (const auto* entry = cmap_->LookupByElecId(eid);
          entry != nullptr && entry->connected && entry->layer >= 0 && entry->strip >= 0) {
        const std::uint32_t did = MakeDetId32(entry->layer, entry->axis, entry->strip);
        det_seeds.insert(SeedKey{d.event_key, did});
      }
    }
  }

  // Pass 2: emit seeds (marking kCalibFlagSeed) and adjacent neighbors above neighbor_sn_.
  for (auto d : in.rows()) {
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    if (d.signal_adc < min_signal_adc_ || d.sn_ratio < neighbor_sn_) {
      continue;
    }
    const std::uint32_t row_eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    if (is_quarantined(row_eid)) {
      continue;
    }
    const bool is_seed = (d.sn_ratio >= seed_sn_);
    bool keep = is_seed;
    if (!keep) {
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      bool checked_physical = false;
      if (cmap_) {
        if (const auto* entry = cmap_->LookupByElecId(eid);
            entry != nullptr && entry->connected && entry->layer >= 0 && entry->strip >= 0) {
          checked_physical = true;
          for (int delta = -neighbor_radius_; delta <= neighbor_radius_; ++delta) {
            if (delta == 0) continue;
            const std::int32_t adj_strip = static_cast<std::int32_t>(entry->strip) + delta;
            if (adj_strip < 0) continue;
            const std::uint32_t adj_did = MakeDetId32(entry->layer, entry->axis, adj_strip);
            if (det_seeds.count(SeedKey{d.event_key, adj_did}) > 0U) {
              keep = true;
              break;
            }
          }
        }
      }
      if (!checked_physical) {
        const auto fields = UnpackElecId32(eid);
        for (int delta = -neighbor_radius_; delta <= neighbor_radius_; ++delta) {
          if (delta == 0) continue;
          const int adj_ch = static_cast<int>(fields.channel) + delta;
          if (adj_ch < 0 || adj_ch >= 1024) continue;
          const std::uint32_t adj_eid =
              MakeElecId32(fields.board, fields.group, static_cast<std::uint16_t>(adj_ch));
          if (elec_seeds.count(SeedKey{d.event_key, adj_eid}) > 0U) {
            keep = true;
            break;
          }
        }
      }
    }
    if (!keep) {
      continue;
    }
    if (is_seed) {
      d.flags |= kCalibFlagSeed;
    } else {
      d.flags &= static_cast<std::uint8_t>(~kCalibFlagSeed);
    }
    out.push_back(d);
    if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
      ctx.metrics->ObservePhysics("digis_zs_sn", static_cast<double>(d.sn_ratio), 0.0, 100.0, 50U);
    }
  }
  return true;
}

void RegisterZeroSuppressorStage() {
  StageRegistry::Instance().RegisterType<ZeroSuppressor>();
}

}  // namespace muon::preprocess
