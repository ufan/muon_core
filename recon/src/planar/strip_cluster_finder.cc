#include "planar/strip_cluster_finder.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor StripClusterFinder::Describe() const {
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

bool StripClusterFinder::Configure(const StageConfig& cfg,
                                   const ConditionsBundle& /*conds*/,
                                   const BatchSchema& schema,
                                   std::string& error_out) {
  const auto desc = Describe();
  hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  max_gap_ = static_cast<int>(cfg.params.GetInt("max_gap", 1));
  require_seed_ = cfg.params.GetBool("require_seed", true);
  min_cluster_charge_ = static_cast<float>(cfg.params.GetDouble("min_cluster_charge_fc", 0.0));
  max_plane_hits_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("max_plane_hits", 64)));
  split_merged_clusters_ = cfg.params.GetBool("split_merged_clusters", true);
  valley_ratio_ = cfg.params.GetDouble("valley_ratio", 0.5);
  return hits_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
}

bool StripClusterFinder::Process(BatchFrame& frame,
                                 StageExecContext& /*ctx*/,
                                 std::string& /*error_out*/) {
  const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
  auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
  out.clear_keep_capacity();

  if (hits.empty()) {
    return true;
  }

  using PlaneKey = std::tuple<std::uint64_t, std::int8_t, char>;
  std::map<PlaneKey, std::size_t> plane_counts;
  for (const auto& h : hits.rows()) {
    if (h.layer < 0 || h.strip < 0 ||
        (h.axis != 'X' && h.axis != 'Y' && h.axis != 'U' && h.axis != 'V')) {
      continue;
    }
    ++plane_counts[{h.event_key, h.layer, h.axis}];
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
    if (h.layer < 0 || h.strip < 0 ||
        (h.axis != 'X' && h.axis != 'Y' && h.axis != 'U' && h.axis != 'V')) {
      continue;
    }
    if (max_plane_hits_ > 0U &&
        plane_counts[{h.event_key, h.layer, h.axis}] > max_plane_hits_) {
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
  auto hit_weight = [&](std::size_t ord_i) noexcept -> double {
    const auto& h = hits[order[ord_i].row_idx];
    if (h.charge_fc > 0.0f) return static_cast<double>(h.charge_fc);
    if (h.signal_adc > 0.0f) return static_cast<double>(h.signal_adc);
    return 1.0;
  };

  auto emit_subcluster = [&](std::size_t sb, std::size_t se) {
    float sum_q = 0.0f;
    float sum_adc = 0.0f;
    float max_sn = 0.0f;
    double sum_w = 0.0;
    double sum_ws = 0.0;
    std::int16_t seed_strip = order[sb].strip;
    bool has_seed = false;
    const std::uint64_t ticks = hits[order[sb].row_idx].unwrapped_ticks;
    const std::uint32_t trig_id = hits[order[sb].row_idx].trigger_id;
    int gaps = 0;

    const std::uint32_t rel_first = static_cast<std::uint32_t>(rel_pool.size());
    for (std::size_t k = sb; k < se; ++k) {
      if (k > sb) {
        const int diff = static_cast<int>(order[k].strip) - static_cast<int>(order[k - 1U].strip);
        if (diff > 1) {
          gaps += (diff - 1);
        }
      }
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
      const double w = hit_weight(k);
      sum_w += w;
      sum_ws += w * static_cast<double>(h.strip);
    }

    if ((!require_seed_ || has_seed) && sum_q >= min_cluster_charge_) {
      Cluster1D c;
      c.event_key = order[sb].event_key;
      c.unwrapped_ticks = ticks;
      c.trigger_id = trig_id;
      c.first_hit_idx = rel_first;
      c.hit_count = static_cast<std::uint32_t>(se - sb);
      c.centroid_strip = static_cast<float>(sum_w > 0.0 ? (sum_ws / sum_w)
                                                        : static_cast<double>(order[sb].strip));
      c.pos_local_mm = 0.0f;
      c.total_charge_fc = sum_q;
      c.total_signal_adc = sum_adc;
      c.max_sn = max_sn;
      c.seed_strip = seed_strip;
      c.strip_count = static_cast<std::uint16_t>(se - sb);
      c.gap_count = static_cast<std::uint16_t>(gaps);
      c.layer = order[sb].layer;
      c.axis = order[sb].axis;
      out.push_back(c);
    }
  };

  std::size_t pos = 0U;
  while (pos < order.size()) {
    std::size_t end = pos + 1U;
    std::int16_t prev_strip = order[pos].strip;
    while (end < order.size() &&
           order[end].event_key == order[pos].event_key &&
           order[end].layer == order[pos].layer &&
           order[end].axis == order[pos].axis) {
      const int diff = static_cast<int>(order[end].strip) - static_cast<int>(prev_strip);
      if (diff <= max_gap_ + 1) {
        prev_strip = order[end].strip;
        ++end;
      } else {
        break;
      }
    }

    if (!split_merged_clusters_ || end - pos < 3U) {
      emit_subcluster(pos, end);
      pos = end;
      continue;
    }

    // Optional multi-peak valley splitting inside contiguous range [pos..end).
    std::vector<std::size_t> split_bounds;
    split_bounds.push_back(pos);
    for (std::size_t k = pos + 1U; k + 1U < end; ++k) {
      const double w_k = hit_weight(k);
      const double w_prev = hit_weight(k - 1U);
      const double w_next = hit_weight(k + 1U);
      if (w_k < w_prev && w_k < w_next) {
        // Compute peak height on left since last split and peak height on right until next rise/end.
        double left_peak = 0.0;
        for (std::size_t l = split_bounds.back(); l < k; ++l) {
          left_peak = std::max(left_peak, hit_weight(l));
        }
        double right_peak = 0.0;
        for (std::size_t r = k + 1U; r < end; ++r) {
          right_peak = std::max(right_peak, hit_weight(r));
          if (r + 1U < end && hit_weight(r + 1U) < hit_weight(r) && r > k + 1U) {
            break;
          }
        }
        if (w_k <= valley_ratio_ * std::min(left_peak, right_peak)) {
          const std::size_t split_at = (w_prev >= w_next) ? (k + 1U) : k;
          if (split_at > split_bounds.back() && split_at < end) {
            split_bounds.push_back(split_at);
          }
        }
      }
    }
    split_bounds.push_back(end);

    for (std::size_t b = 0U; b + 1U < split_bounds.size(); ++b) {
      emit_subcluster(split_bounds[b], split_bounds[b + 1U]);
    }
    pos = end;
  }
  return true;
}

void RegisterStripClusterFinderStage() {
  StageRegistry::Instance().RegisterType<StripClusterFinder>();
}

}  // namespace muon::recon
