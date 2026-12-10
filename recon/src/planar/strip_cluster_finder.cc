#include "planar/strip_cluster_finder.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_map>

#include "muon/conditions/cached_iov_resolver.hh"
#include "muon/conditions/tabular_csv.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"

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
  return !q.empty() && q != "good" && q != "ok";
}

void CollectMaskedStripsFromPedDoc(const muon::conditions::TabularCsvDocument& doc,
                                   const muon::conditions::ChannelMap& cmap,
                                   std::unordered_set<std::uint32_t>& masked_out) {
  if (doc.headers.empty()) return;
  std::unordered_map<std::string, std::size_t> cols;
  for (std::size_t i = 0U; i < doc.headers.size(); ++i) {
    cols[NormalizeColName(doc.headers[i])] = i;
  }
  constexpr std::size_t kNpos = std::numeric_limits<std::size_t>::max();
  auto find_c = [&](std::initializer_list<const char*> names) -> std::size_t {
    for (const char* n : names) {
      const auto it = cols.find(n);
      if (it != cols.end()) return it->second;
    }
    return kNpos;
  };
  const std::size_t idx_eid = find_c({"elec_id", "elec_id32"});
  const std::size_t idx_adm = find_c({"adm", "board"});
  const std::size_t idx_chip = find_c({"chip", "group"});
  const std::size_t idx_ch = find_c({"ch", "channel"});
  const std::size_t idx_sigma = find_c({"fit_sigma", "sigma", "pedestal_sigma"});
  const std::size_t idx_quality = find_c({"quality", "quality_flag"});
  const std::size_t idx_masked = find_c({"masked", "mask"});

  for (const auto& row : doc.rows) {
    std::uint32_t eid = 0U;
    if (idx_eid != kNpos && idx_eid < row.size()) {
      std::int64_t v = -1;
      if (!muon::conditions::ParseInt64Classic(row[idx_eid], v) || v < 0) continue;
      eid = static_cast<std::uint32_t>(v);
    } else if (idx_adm != kNpos && idx_chip != kNpos && idx_ch != kNpos &&
               idx_adm < row.size() && idx_chip < row.size() && idx_ch < row.size()) {
      std::int64_t adm = 0, chip = 0, ch = 0;
      if (!muon::conditions::ParseInt64Classic(row[idx_adm], adm) ||
          !muon::conditions::ParseInt64Classic(row[idx_chip], chip) ||
          !muon::conditions::ParseInt64Classic(row[idx_ch], ch) ||
          adm < 0 || adm > 255 || chip < 0 || chip > 255 || ch < 0 || ch > 1023) {
        continue;
      }
      eid = muon::edm::MakeElecId32(static_cast<std::uint8_t>(adm),
                                    static_cast<std::uint8_t>(chip),
                                    static_cast<std::uint16_t>(ch));
    } else {
      continue;
    }

    bool bad = false;
    if (idx_sigma != kNpos && idx_sigma < row.size()) {
      double sig = 1.0;
      if (muon::conditions::ParseDoubleClassic(row[idx_sigma], sig) && sig <= 0.0) {
        bad = true;
      }
    }
    if (idx_quality != kNpos && idx_quality < row.size() && IsBadPedQuality(row[idx_quality])) {
      bad = true;
    }
    if (idx_masked != kNpos && idx_masked < row.size()) {
      const std::string m = NormalizeColName(row[idx_masked]);
      if (m == "1" || m == "true" || m == "yes") {
        bad = true;
      }
    }
    if (bad) {
      if (const auto* entry = cmap.LookupByElecId(eid);
          entry != nullptr && entry->connected && entry->layer >= 0 && entry->strip >= 0) {
        masked_out.insert(muon::edm::MakeDetId32(entry->layer, entry->axis, entry->strip));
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
                                   const ConditionsBundle& conds,
                                   const BatchSchema& schema,
                                   std::string& error_out) {
  const auto desc = Describe();
  hits_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  if (hits_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }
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

  masked_strips_.clear();
  if (conds.channel_map) {
    // Any unmapped strip index inside [0, n_strips) on a configured plane is physically dead.
    const auto planes = conds.channel_map->Planes();
    for (const auto& [layer, axis] : planes) {
      std::uint32_t n_strips = 256U;
      if (conds.geometry) {
        if (const auto* pg = conds.geometry->Plane(layer, axis)) {
          n_strips = pg->n_strips;
        }
      }
      std::vector<std::uint8_t> present(n_strips, 0U);
      for (const auto& m : conds.channel_map->PlaneChannels(layer, axis)) {
        if (m.connected && m.strip >= 0 && static_cast<std::uint32_t>(m.strip) < n_strips) {
          present[static_cast<std::size_t>(m.strip)] = 1U;
        }
      }
      for (std::uint32_t s = 0U; s < n_strips; ++s) {
        if (present[s] == 0U) {
          masked_strips_.insert(MakeDetId32(layer, axis, static_cast<std::int32_t>(s)));
        }
      }
    }

    const std::string ped_csv = cfg.params.GetString("pedestal_csv", conds.pedestal_csv_path);
    if (!ped_csv.empty()) {
      std::ifstream ifs(ped_csv);
      if (ifs.is_open()) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        muon::conditions::TabularCsvDocument doc;
        std::string perr;
        if (muon::conditions::ParseTabularCsv(oss.str(), {}, doc, perr, true)) {
          CollectMaskedStripsFromPedDoc(doc, *conds.channel_map, masked_strips_);
        }
      }
    } else if (conds.conditions_store && conds.conditions_store->IsOpen()) {
      std::optional<muon::conditions::IovRecord> iov;
      std::string iov_err;
      if (conds.conditions_store->ResolveIovAt(
              "pedestal", "default", muon::conditions::kLatestCausalQueryNs, iov, iov_err) &&
          iov.has_value()) {
        muon::conditions::BlobRecord blob;
        muon::conditions::TabularCsvDocument doc;
        if (conds.conditions_store->GetBlob(iov->blob_sha256, blob, iov_err) &&
            muon::conditions::DecodeCanonicalCsvPayload(blob.bytes, blob.payload_format, {}, doc,
                                                        iov_err)) {
          CollectMaskedStripsFromPedDoc(doc, *conds.channel_map, masked_strips_);
        }
      }
    }
  }
  const std::string dead_spec = cfg.params.GetString("dead_strips");
  if (!dead_spec.empty()) {
    ParseExplicitDeadStripsSpec(dead_spec, masked_strips_);
  }
  return true;
}

bool StripClusterFinder::CanBridgeGap(std::int8_t layer,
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
  if (masked_strips_.empty()) {
    return false;
  }
  for (int s = static_cast<int>(prev_strip) + 1; s < static_cast<int>(next_strip); ++s) {
    if (masked_strips_.count(MakeDetId32(layer, axis, s)) == 0U) {
      return false;
    }
  }
  return true;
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
      if (CanBridgeGap(order[pos].layer, order[pos].axis, prev_strip, order[end].strip)) {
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
