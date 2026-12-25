#include "planar/strip_cluster_finder.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>

#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {
namespace {

std::string NormalizeColName(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) {
    if (!std::isspace(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

bool IsBadPedQuality(std::string_view q_raw) {
  const std::string q = NormalizeColName(q_raw);
  // Empty, calibrated ("good", "ok"), and uncalibrated fallback statuses
  // ("nominal", "uncalibrated", "fallback", "synthetic") are active, non-masked strips.
  if (q.empty() || q == "good" || q == "ok" || q == "nominal" ||
      q == "uncalibrated" || q == "fallback" || q == "synthetic") {
    return false;
  }
  return true;
}

void BuildMaskedStripsForSlice(
    const muon::conditions::v3::PlanarChannelMap* cmap,
    const muon::conditions::v3::PlanarEffectiveGeometry* eff_geom,
    const muon::conditions::v3::PlanarPedestal* ped,
    const muon::conditions::v3::PlanarTriggerThreshold* thr,
    const std::unordered_set<std::uint32_t>& static_masked,
    std::unordered_set<std::uint32_t>& masked_out) {
  masked_out = static_masked;
  if (cmap == nullptr) {
    return;
  }

  std::map<std::pair<std::int32_t, char>, std::vector<std::int32_t>> connected_strips;
  std::unordered_map<std::uint32_t, std::pair<std::int32_t, std::pair<char, std::int32_t>>> eid_map;
  eid_map.reserve(cmap->entries.size());

  for (const auto& e : cmap->entries) {
    const std::uint32_t eid = muon::edm::MakeFx3ElecId(e.adm, e.chip, e.ch);
    const char axis = (!e.view.empty())
                          ? static_cast<char>(std::toupper(static_cast<unsigned char>(e.view[0])))
                          : 'X';
    if (e.connected && e.chamber >= 0 && e.channel_idx >= 0) {
      connected_strips[{static_cast<std::int32_t>(e.chamber), axis}].push_back(e.channel_idx);
      if (e.mux_idx == 0U || eid_map.count(eid) == 0U) {
        eid_map[eid] = {static_cast<std::int32_t>(e.chamber), {axis, e.channel_idx}};
      }
    }
  }

  for (const auto& [pa, strips] : connected_strips) {
    std::uint32_t n_strips = 256U;
    if (eff_geom != nullptr) {
      if (const auto* ch = eff_geom->FindChamber(pa.first)) {
        const char vbuf[2]{pa.second, '\0'};
        if (const auto* vw = ch->FindView(std::string_view(vbuf, 1U))) {
          if (vw->n_channels > 0U) {
            n_strips = vw->n_channels;
          }
        }
      }
    }
    std::vector<std::uint8_t> present(n_strips, 0U);
    for (const std::int32_t s : strips) {
      if (s >= 0 && static_cast<std::uint32_t>(s) < n_strips) {
        present[static_cast<std::size_t>(s)] = 1U;
      }
    }
    for (std::uint32_t s = 0U; s < n_strips; ++s) {
      if (present[s] == 0U) {
        masked_out.insert(
            muon::edm::MakeDetId32(pa.first, pa.second, static_cast<std::int32_t>(s)));
      }
    }
  }

  if (ped != nullptr) {
    for (const auto& pe : ped->entries) {
      const bool bad = IsBadPedQuality(pe.status) || pe.sigma_adc <= 0.0;
      if (!bad) continue;
      const std::uint32_t eid = muon::edm::MakeFx3ElecId(pe.adm, pe.chip, pe.ch);
      const auto it = eid_map.find(eid);
      if (it != eid_map.end()) {
        masked_out.insert(muon::edm::MakeDetId32(it->second.first, it->second.second.first,
                                                 it->second.second.second));
      }
    }
  }
  if (thr != nullptr) {
    for (const auto& te : thr->entries) {
      if (!te.masked) continue;
      const std::uint32_t eid = muon::edm::MakeFx3ElecId(te.adm, te.chip, te.ch);
      const auto it = eid_map.find(eid);
      if (it != eid_map.end()) {
        masked_out.insert(muon::edm::MakeDetId32(it->second.first, it->second.second.first,
                                                 it->second.second.second));
      }
    }
  }
}

void ParseExplicitDeadStripsSpec(std::string_view spec,
                                 std::unordered_set<std::uint32_t>& masked_out) {
  // Format: "0:X:12,1:Y:44" or "L0X:12,L1Y:44"
  std::stringstream ss{std::string(spec)};
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    std::string clean;
    for (unsigned char c : tok) {
      if (!std::isspace(c)) clean.push_back(static_cast<char>(c));
    }
    if (clean.size() < 4U) continue;
    int layer = -1;
    char axis = '-';
    int strip = -1;
    if ((clean[0] == 'L' || clean[0] == 'l') && std::isdigit(static_cast<unsigned char>(clean[1]))) {
      const auto colon = clean.find(':');
      if (colon != std::string::npos && colon >= 3U) {
        layer = std::atoi(clean.substr(1U, colon - 2U).c_str());
        axis = static_cast<char>(std::toupper(static_cast<unsigned char>(clean[colon - 1U])));
        strip = std::atoi(clean.substr(colon + 1U).c_str());
      }
    } else {
      const auto c1 = clean.find(':');
      const auto c2 = (c1 != std::string::npos) ? clean.find(':', c1 + 1U) : std::string::npos;
      if (c1 != std::string::npos && c2 != std::string::npos && c2 > c1 + 1U) {
        layer = std::atoi(clean.substr(0, c1).c_str());
        axis = static_cast<char>(std::toupper(static_cast<unsigned char>(clean[c1 + 1U])));
        strip = std::atoi(clean.substr(c2 + 1U).c_str());
      }
    }
    if (layer >= 0 && layer < 16 && (axis == 'X' || axis == 'Y' || axis == 'U' || axis == 'V') &&
        strip >= 0) {
      masked_out.insert(
          muon::edm::MakeDetId32(static_cast<std::int8_t>(layer), axis, strip));
    }
  }
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor StripClusterFinder::Describe() const {
  return {
      "StripClusterFinder",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Clusters nearby StripHits per (event, layer, axis) with dead-strip gap bridging & proportional valley splitting",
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
  if (hits_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }

  auto& reg = muon::conditions::v3::ConditionTypeRegistry::Instance();
  cmap_slot_ = reg.SlotForType(muon::conditions::v3::PlanarChannelMap::kTypeId);
  ped_slot_ = reg.SlotForType(muon::conditions::v3::PlanarPedestal::kTypeId);
  thr_slot_ = reg.SlotForType(muon::conditions::v3::PlanarTriggerThreshold::kTypeId);

  max_gap_ = static_cast<int>(std::max<std::int64_t>(0, cfg.params.GetInt("max_gap", 1)));
  gap_policy_ = cfg.params.GetString("gap_policy", "masked_only");
  if (gap_policy_ != "masked_only" && gap_policy_ != "always" && gap_policy_ != "never") {
    error_out = "StripClusterFinder invalid gap_policy '" + gap_policy_ +
                "' (expected masked_only|always|never)";
    return false;
  }
  require_seed_ = cfg.params.GetBool("require_seed", true);
  min_cluster_charge_ = static_cast<float>(cfg.params.GetDouble("min_cluster_charge_fc", 0.0));
  max_plane_hits_ = static_cast<std::size_t>(
      std::max<std::int64_t>(0, cfg.params.GetInt("max_plane_hits", 64)));
  split_merged_clusters_ = cfg.params.GetBool("split_merged_clusters", true);
  share_valley_strip_ = cfg.params.GetBool("share_valley_strip", true);
  valley_ratio_ = cfg.params.GetDouble("valley_ratio", 0.5);

  static_masked_strips_.clear();
  const std::string dead_spec = cfg.params.GetString("dead_strips");
  if (!dead_spec.empty()) {
    ParseExplicitDeadStripsSpec(dead_spec, static_masked_strips_);
  }
  {
    std::lock_guard<std::mutex> lk(cache_mu_);
    last_cmap_ = nullptr;
    last_geom_ = nullptr;
    last_ped_ = nullptr;
    last_thr_ = nullptr;
    last_cmap_owner_.reset();
    last_geom_owner_.reset();
    last_ped_owner_.reset();
    last_thr_owner_.reset();
    cached_masked_strips_ =
        std::make_shared<std::unordered_set<std::uint32_t>>(static_masked_strips_);
  }
  return true;
}

bool StripClusterFinder::CanBridgeGap(const std::unordered_set<std::uint32_t>& masked,
                                      std::int8_t layer,
                                      char axis,
                                      std::int16_t prev_strip,
                                      std::int16_t next_strip) const noexcept {
  const int diff = static_cast<int>(next_strip) - static_cast<int>(prev_strip);
  if (diff <= 1) {
    return true;
  }
  if (gap_policy_ == "never" || max_gap_ <= 0 || diff > max_gap_ + 1) {
    return false;
  }
  if (gap_policy_ == "always") {
    return true;
  }
  // gap_policy_ == "masked_only": bridge ONLY if every missing interior strip is known dead/masked.
  if (masked.empty()) {
    return false;
  }
  for (int s = static_cast<int>(prev_strip) + 1; s < static_cast<int>(next_strip); ++s) {
    if (masked.count(MakeDetId32(layer, axis, s)) == 0U) {
      return false;
    }
  }
  return true;
}

bool StripClusterFinder::Process(BatchFrame& frame,
                                 StageExecContext& ctx,
                                 std::string& /*error_out*/) {
  const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
  auto& out = frame.MutableColumn<Cluster1D>(out_slot_);
  out.clear_keep_capacity();

  if (hits.empty()) {
    return true;
  }

  std::shared_ptr<const std::unordered_set<std::uint32_t>> active_masked;
  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  if (slice != nullptr) {
    const auto cmap = slice->Get<muon::conditions::v3::PlanarChannelMap>(cmap_slot_);
    const auto geom = detail::ResolveEffectiveGeometry(slice);
    const auto ped = slice->Get<muon::conditions::v3::PlanarPedestal>(ped_slot_);
    const auto thr = slice->Get<muon::conditions::v3::PlanarTriggerThreshold>(thr_slot_);
    std::lock_guard<std::mutex> lk(cache_mu_);
    if (last_cmap_ != cmap.get() || last_geom_ != geom.get() || last_ped_ != ped.get() ||
        last_thr_ != thr.get() || last_cmap_owner_.lock() != cmap ||
        last_geom_owner_.lock() != geom || last_ped_owner_.lock() != ped ||
        last_thr_owner_.lock() != thr || !cached_masked_strips_) {
      auto built = std::make_shared<std::unordered_set<std::uint32_t>>();
      BuildMaskedStripsForSlice(cmap.get(), geom.get(), ped.get(), thr.get(),
                                static_masked_strips_, *built);
      last_cmap_ = cmap.get();
      last_geom_ = geom.get();
      last_ped_ = ped.get();
      last_thr_ = thr.get();
      last_cmap_owner_ = cmap;
      last_geom_owner_ = geom;
      last_ped_owner_ = ped;
      last_thr_owner_ = thr;
      cached_masked_strips_ = std::move(built);
    }
    active_masked = cached_masked_strips_;
  } else {
    std::lock_guard<std::mutex> lk(cache_mu_);
    active_masked = cached_masked_strips_;
  }
  const std::unordered_set<std::uint32_t>& masked_ref =
      active_masked ? *active_masked : static_masked_strips_;

  auto& scratch = tls_scratch_.local();
  auto& order = scratch.order;
  order.clear();
  order.reserve(hits.size());

  for (std::uint32_t i = 0U; i < static_cast<std::uint32_t>(hits.size()); ++i) {
    const auto& h = hits[i];
    if (h.layer < 0 || h.strip < 0 ||
        (h.axis != 'X' && h.axis != 'Y' && h.axis != 'U' && h.axis != 'V')) {
      continue;
    }
    order.push_back(HitIdx{i, h.event_key, h.layer, h.axis, h.strip});
  }
  std::sort(order.begin(), order.end(), [](const HitIdx& a, const HitIdx& b) noexcept {
    if (a.event_key != b.event_key) return a.event_key < b.event_key;
    if (a.layer != b.layer) return a.layer < b.layer;
    if (a.axis != b.axis) return a.axis < b.axis;
    return a.strip < b.strip;
  });

  // Splash-plane filter (`max_plane_hits_`) in O(N) over sorted `order` with zero std::map allocs.
  if (max_plane_hits_ > 0U && !order.empty()) {
    std::size_t write_pos = 0U;
    std::size_t seg_begin = 0U;
    while (seg_begin < order.size()) {
      std::size_t seg_end = seg_begin + 1U;
      while (seg_end < order.size() &&
             order[seg_end].event_key == order[seg_begin].event_key &&
             order[seg_end].layer == order[seg_begin].layer &&
             order[seg_end].axis == order[seg_begin].axis) {
        ++seg_end;
      }
      if ((seg_end - seg_begin) <= max_plane_hits_) {
        for (std::size_t k = seg_begin; k < seg_end; ++k) {
          order[write_pos++] = order[k];
        }
      }
      seg_begin = seg_end;
    }
    order.resize(write_pos);
  }

  auto& rel_pool = out.relation_pool();
  auto hit_weight = [&](std::size_t ord_i) noexcept -> double {
    const auto& h = hits[order[ord_i].row_idx];
    if (h.charge_fc > 0.0f) return static_cast<double>(h.charge_fc);
    if (h.signal_adc > 0.0f) return static_cast<double>(h.signal_adc);
    return 1.0;
  };

  auto emit_subcluster = [&](std::size_t sb,
                             std::size_t se,
                             double first_frac,
                             double last_frac) {
    if (sb >= se) return;
    double sum_q = 0.0;
    double sum_adc = 0.0;
    float max_sn = 0.0f;
    double sum_w = 0.0;
    double sum_ws = 0.0;
    std::int16_t seed_strip = order[sb].strip;
    bool has_seed = false;
    std::uint8_t calib_flags = kCalibFlagNone;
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
      double frac = 1.0;
      if (k == sb) frac *= first_frac;
      if (k + 1U == se) frac *= last_frac;

      const std::uint32_t hidx = order[k].row_idx;
      rel_pool.push_back(hidx);
      const auto& h = hits[hidx];
      calib_flags |= h.calib_flags;
      sum_q += frac * static_cast<double>(h.charge_fc);
      sum_adc += frac * static_cast<double>(h.signal_adc);
      if (h.sn_ratio * static_cast<float>(frac) > max_sn) {
        max_sn = h.sn_ratio * static_cast<float>(frac);
        seed_strip = h.strip;
      }
      if (h.is_seed && frac >= 0.5) {
        has_seed = true;
      }
      const double w = frac * hit_weight(k);
      sum_w += w;
      sum_ws += w * static_cast<double>(h.strip);
    }

    if ((!require_seed_ || has_seed) && static_cast<float>(sum_q) >= min_cluster_charge_) {
      Cluster1D c;
      c.event_key = order[sb].event_key;
      c.unwrapped_ticks = ticks;
      c.trigger_id = trig_id;
      c.first_hit_idx = rel_first;
      c.hit_count = static_cast<std::uint32_t>(se - sb);
      c.centroid_strip = static_cast<float>(
          sum_w > 0.0 ? (sum_ws / sum_w) : static_cast<double>(order[sb].strip));
      c.pos_local_mm = 0.0f;
      c.total_charge_fc = static_cast<float>(sum_q);
      c.total_signal_adc = static_cast<float>(sum_adc);
      c.max_sn = max_sn;
      c.seed_strip = seed_strip;
      const int phys_span =
          static_cast<int>(order[se - 1U].strip) - static_cast<int>(order[sb].strip) + 1;
      c.strip_count = static_cast<std::uint16_t>(std::max(1, phys_span));
      c.gap_count = static_cast<std::uint16_t>(gaps);
      c.layer = order[sb].layer;
      c.axis = order[sb].axis;
      c.calib_flags = calib_flags;
      out.push_back(c);
    } else {
      rel_pool.resize(rel_first);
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
      if (CanBridgeGap(masked_ref, order[pos].layer, order[pos].axis, prev_strip, order[end].strip)) {
        prev_strip = order[end].strip;
        ++end;
      } else {
        break;
      }
    }

    if (!split_merged_clusters_ || end - pos < 3U) {
      emit_subcluster(pos, end, 1.0, 1.0);
      pos = end;
      continue;
    }

    // Multi-peak local-minimum valley detection inside [pos..end).
    auto& valleys = scratch.split_valley_indices;
    valleys.clear();
    std::size_t left_bound = pos;
    for (std::size_t k = pos + 1U; k + 1U < end; ++k) {
      const double w_k = hit_weight(k);
      const double w_prev = hit_weight(k - 1U);
      const double w_next = hit_weight(k + 1U);
      if (w_k < w_prev && w_k < w_next) {
        double left_peak = 0.0;
        for (std::size_t l = left_bound; l < k; ++l) {
          left_peak = std::max(left_peak, hit_weight(l));
        }
        // Climb monotonically up to the immediate right local peak (without leaking into a 3rd peak).
        std::size_t r = k + 1U;
        double right_peak = hit_weight(r);
        while (r + 1U < end && hit_weight(r + 1U) >= hit_weight(r)) {
          ++r;
          right_peak = std::max(right_peak, hit_weight(r));
        }
        if (w_k <= valley_ratio_ * std::min(left_peak, right_peak)) {
          valleys.push_back(k);
          left_bound = k + 1U;
        }
      }
    }

    if (valleys.empty()) {
      emit_subcluster(pos, end, 1.0, 1.0);
      pos = end;
      continue;
    }

    if (share_valley_strip_) {
      // Proportional valley-strip sharing: valley strip v_i is included at the right edge of
      // subcluster i with fraction f_L = w_{v-1}/(w_{v-1}+w_{v+1}) and at the left edge of
      // subcluster i+1 with fraction f_R = 1 - f_L.
      std::size_t cur_begin = pos;
      double cur_first_frac = 1.0;
      for (const std::size_t vk : valleys) {
        const double wl = hit_weight(vk - 1U);
        const double wr = hit_weight(vk + 1U);
        const double denom = wl + wr;
        const double fl = (denom > 0.0) ? std::clamp(wl / denom, 0.05, 0.95) : 0.5;
        emit_subcluster(cur_begin, vk + 1U, cur_first_frac, fl);
        cur_begin = vk;
        cur_first_frac = 1.0 - fl;
      }
      emit_subcluster(cur_begin, end, cur_first_frac, 1.0);
    } else {
      std::size_t cur_begin = pos;
      for (const std::size_t vk : valleys) {
        const std::size_t split_at = (hit_weight(vk - 1U) >= hit_weight(vk + 1U)) ? (vk + 1U) : vk;
        if (split_at > cur_begin && split_at < end) {
          emit_subcluster(cur_begin, split_at, 1.0, 1.0);
          cur_begin = split_at;
        }
      }
      emit_subcluster(cur_begin, end, 1.0, 1.0);
    }
    pos = end;
  }
  return true;
}

void RegisterStripClusterFinderStage() {
  StageRegistry::Instance().RegisterType<StripClusterFinder>();
}

}  // namespace muon::recon
