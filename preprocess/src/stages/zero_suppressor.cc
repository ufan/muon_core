#include "stages/zero_suppressor.hh"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::preprocess {
namespace {

std::string TrimCopy(std::string_view sv) {
  std::size_t b = 0U;
  while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  std::size_t e = sv.size();
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1U]))) --e;
  return std::string(sv.substr(b, e - b));
}

bool ParseIntStrict(std::string_view sv, int& out) noexcept {
  if (sv.empty()) return false;
  int v = 0;
  for (char c : sv) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

bool ParseHotMaskToken(std::string_view raw_token,
                       std::unordered_set<std::uint32_t>& eids,
                       std::unordered_set<std::uint32_t>& dids,
                       std::string& error_out) {
  const std::string token = TrimCopy(raw_token);
  if (token.empty()) return true;
  const std::size_t c1 = token.find(':');
  const std::size_t c2 = (c1 == std::string::npos) ? c1 : token.find(':', c1 + 1U);
  if (c1 == std::string::npos || c2 == std::string::npos ||
      token.find(':', c2 + 1U) != std::string::npos) {
    error_out = "ZeroSuppressor invalid hot_mask entry '" + token +
                "' (expected layer:X|Y:strip[-strip] or adm:chip:ch)";
    return false;
  }
  const std::string p0 = TrimCopy(token.substr(0U, c1));
  const std::string p1 = TrimCopy(token.substr(c1 + 1U, c2 - c1 - 1U));
  const std::string p2 = TrimCopy(token.substr(c2 + 1U));
  if (p1.size() == 1U && (p1[0] == 'X' || p1[0] == 'x' || p1[0] == 'Y' || p1[0] == 'y')) {
    int layer = -1;
    if (!ParseIntStrict(p0, layer) || layer < 0 || layer > 15) {
      error_out = "ZeroSuppressor out-of-range hot_mask layer in '" + token + "'";
      return false;
    }
    const char axis = (p1[0] == 'X' || p1[0] == 'x') ? 'X' : 'Y';
    const std::size_t dash = p2.find('-');
    int s0 = -1;
    int s1 = -1;
    if (dash == std::string::npos) {
      if (!ParseIntStrict(p2, s0) || s0 < 0 || s0 > 4095) {
        error_out = "ZeroSuppressor out-of-range hot_mask strip in '" + token + "'";
        return false;
      }
      s1 = s0;
    } else {
      if (!ParseIntStrict(TrimCopy(p2.substr(0U, dash)), s0) ||
          !ParseIntStrict(TrimCopy(p2.substr(dash + 1U)), s1) ||
          s0 < 0 || s1 < s0 || s1 > 4095) {
        error_out = "ZeroSuppressor invalid hot_mask strip range in '" + token + "'";
        return false;
      }
    }
    for (int s = s0; s <= s1; ++s) {
      dids.insert(muon::edm::MakeDetId32(layer, axis, s));
    }
    return true;
  }

  int adm = -1, chip = -1, ch = -1;
  if (!ParseIntStrict(p0, adm) || !ParseIntStrict(p1, chip) || !ParseIntStrict(p2, ch) ||
      adm < 0 || adm > 7 || chip < 0 || chip > 23 || ch < 0 || ch > 127) {
    error_out = "ZeroSuppressor out-of-range hot_mask adm:chip:ch in '" + token + "'";
    return false;
  }
  eids.insert(muon::edm::MakeFx3ElecId(static_cast<std::uint8_t>(adm),
                                       static_cast<std::uint8_t>(chip),
                                       static_cast<std::uint8_t>(ch)));
  return true;
}

bool LoadHotMaskSpec(const std::string& spec,
                     std::unordered_set<std::uint32_t>& eids,
                     std::unordered_set<std::uint32_t>& dids,
                     std::string& error_out) {
  const std::string trimmed = TrimCopy(spec);
  if (trimmed.empty()) return true;
  std::error_code ec;
  if (std::filesystem::is_regular_file(trimmed, ec)) {
    std::ifstream ifs(trimmed);
    if (!ifs.is_open()) {
      error_out = "ZeroSuppressor failed to open hot_mask file: " + trimmed;
      return false;
    }
    std::string line;
    bool header_checked = false;
    while (std::getline(ifs, line)) {
      const std::size_t hash = line.find('#');
      if (hash != std::string::npos) line.resize(hash);
      const std::string t = TrimCopy(line);
      if (t.empty()) continue;
      if (!header_checked) {
        header_checked = true;
        std::string lower = t;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower.find("layer") != std::string::npos || lower.find("adm") != std::string::npos) {
          continue;
        }
      }
      if (t.find(':') != std::string::npos) {
        if (!ParseHotMaskToken(t, eids, dids, error_out)) return false;
      } else {
        std::vector<std::string> cols;
        std::stringstream ss(t);
        std::string item;
        while (std::getline(ss, item, ',')) {
          cols.push_back(TrimCopy(item));
        }
        if (cols.size() < 3U) {
          error_out = "ZeroSuppressor invalid hot_mask CSV row: '" + t + "'";
          return false;
        }
        const std::string tok = cols[0] + ":" + cols[1] + ":" + cols[2];
        if (!ParseHotMaskToken(tok, eids, dids, error_out)) return false;
      }
    }
    return true;
  }

  std::size_t pos = 0U;
  while (pos < trimmed.size()) {
    const std::size_t comma = trimmed.find(',', pos);
    const std::string_view tok = (comma == std::string::npos)
                                     ? std::string_view(trimmed).substr(pos)
                                     : std::string_view(trimmed).substr(pos, comma - pos);
    if (!ParseHotMaskToken(tok, eids, dids, error_out)) return false;
    if (comma == std::string::npos) break;
    pos = comma + 1U;
  }
  return true;
}

}  // namespace

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor ZeroSuppressor::Describe() const {
  return {
      "ZeroSuppressor",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Filters calibrated digis using seed/adjacent-neighbor S/N and minimum seed signal thresholds",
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
  layer_thresholds_.clear();
  if (conds.layer_tuning && !conds.layer_tuning->layers.empty()) {
    int max_layer = -1;
    for (const auto& lt : conds.layer_tuning->layers) {
      max_layer = std::max(max_layer, lt.layer);
    }
    if (max_layer >= 0 && max_layer < 64) {
      layer_thresholds_.assign(static_cast<std::size_t>(max_layer + 1),
                               LayerThresholds{seed_sn_, neighbor_sn_, min_signal_adc_});
      for (const auto& lt : conds.layer_tuning->layers) {
        if (lt.layer < 0 || lt.layer > max_layer) continue;
        auto& dst = layer_thresholds_[static_cast<std::size_t>(lt.layer)];
        if (lt.seed_sn > 0.0) dst.seed_sn = static_cast<float>(lt.seed_sn);
        if (lt.neighbor_sn > 0.0) dst.neighbor_sn = static_cast<float>(lt.neighbor_sn);
        if (lt.min_signal_adc > 0.0) dst.min_signal_adc = static_cast<float>(lt.min_signal_adc);
      }
    }
  }
  neighbor_radius_ = static_cast<int>(
      std::max<std::int64_t>(1, cfg.params.GetInt("neighbor_radius", 1)));
  dense_chip_occupancy_ = static_cast<std::size_t>(
      std::max<std::int64_t>(16, cfg.params.GetInt("dense_chip_occupancy", 96)));
  passthrough_sparse_fallback_ = cfg.params.GetBool("passthrough_sparse_fallback", true);
  hot_strip_occupancy_limit_ = std::max(
      0.0, cfg.params.GetDouble("hot_strip_occupancy_limit", conds.hot_strip_occupancy_limit));
  hot_strip_window_events_ = static_cast<std::size_t>(
      std::max<std::int64_t>(100, cfg.params.GetInt("hot_strip_window_events", 1000)));
  hot_strip_min_events_ = static_cast<std::size_t>(
      std::max<std::int64_t>(20, cfg.params.GetInt("hot_strip_min_events", 100)));
  coherent_burst_seed_threshold_ = static_cast<std::size_t>(
      std::max<std::int64_t>(16, cfg.params.GetInt("coherent_burst_seed_threshold", 48)));
  static_masked_eids_.clear();
  static_masked_dids_.clear();
  const std::string hot_mask_spec = cfg.params.GetString("hot_mask", conds.hot_mask_spec);
  if (!hot_mask_spec.empty() &&
      !LoadHotMaskSpec(hot_mask_spec, static_masked_eids_, static_masked_dids_, error_out)) {
    return false;
  }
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
  const std::size_t n_in = in.size();
  out.reserve(n_in);
  if (n_in == 0U) {
    return true;
  }

  auto& scratch = tls_scratch_.local();
  scratch.det_seeds.clear();
  scratch.elec_seeds.clear();
  scratch.chip_keys.clear();
  scratch.dense_chips.clear();

  // Compute per-(event, chip) occupancy to distinguish dense un-zero-suppressed chips
  // (occ >= dense_chip_occupancy_, e.g., 0x0F baselines or neg10sigma DUT) from hardware-sparse
  // 0x0B chips (occ < dense_chip_occupancy_). On uncalibrated sparse 0x0B chips
  // (kCalibFlagPedFallback), hardware ZS has already been applied by the FPGA, so gating on
  // sn_ratio >= seed_sn against a synthetic default_sigma would destructively discard cosmic hits.
  if (passthrough_sparse_fallback_) {
    scratch.chip_keys.reserve(n_in);
    for (const auto& d : in.rows()) {
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      scratch.chip_keys.push_back(ChipOccKey{d.event_key, eid >> 10U});
    }
    std::sort(scratch.chip_keys.begin(), scratch.chip_keys.end());
    std::size_t p = 0U;
    while (p < scratch.chip_keys.size()) {
      std::size_t q = p + 1U;
      while (q < scratch.chip_keys.size() && scratch.chip_keys[q] == scratch.chip_keys[p]) {
        ++q;
      }
      if ((q - p) >= dense_chip_occupancy_) {
        scratch.dense_chips.push_back(scratch.chip_keys[p]);
      }
      p = q;
    }
  }

  auto is_sparse_hw_zs_fallback = [&](const CalibDigi& d, std::uint32_t eid) noexcept -> bool {
    if (!passthrough_sparse_fallback_ || (d.flags & kCalibFlagPedFallback) == 0U) {
      return false;
    }
    const ChipOccKey ck{d.event_key, eid >> 10U};
    return !std::binary_search(scratch.dense_chips.begin(), scratch.dense_chips.end(), ck);
  };

  auto thresholds_for_layer = [&](int layer) noexcept -> LayerThresholds {
    if (layer >= 0 && static_cast<std::size_t>(layer) < layer_thresholds_.size()) {
      return layer_thresholds_[static_cast<std::size_t>(layer)];
    }
    return LayerThresholds{seed_sn_, neighbor_sn_, min_signal_adc_};
  };

  auto is_static_masked = [&](std::uint32_t eid,
                              const muon::conditions::ChannelMappingEntry* entry) noexcept -> bool {
    if (!static_masked_eids_.empty() && static_masked_eids_.count(eid) > 0U) {
      return true;
    }
    if (!static_masked_dids_.empty() && entry != nullptr && entry->connected &&
        entry->layer >= 0 && entry->strip >= 0) {
      const std::uint32_t did = MakeDetId32(entry->layer, entry->axis, entry->strip);
      if (static_masked_dids_.count(did) > 0U) {
        return true;
      }
    }
    return false;
  };

  std::unordered_set<std::uint32_t> local_quarantined;
  if (hot_strip_occupancy_limit_ > 0.0) {
    scratch.event_keys.clear();
    scratch.event_seeds.clear();
    scratch.event_keys.reserve(n_in);

    for (const auto& d : in.rows()) {
      scratch.event_keys.push_back(d.event_key);
      if ((d.flags & kCalibFlagMasked) != 0U) continue;
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      LayerThresholds th{seed_sn_, neighbor_sn_, min_signal_adc_};
      const muon::conditions::ChannelMappingEntry* entry = nullptr;
      if (cmap_) {
        entry = cmap_->LookupByElecId(eid);
        if (entry == nullptr || !entry->connected) {
          continue;
        }
        th = thresholds_for_layer(entry->layer);
      }
      if (is_static_masked(eid, entry)) {
        continue;
      }
      const bool sparse_fb = is_sparse_hw_zs_fallback(d, eid);
      const float eff_seed_sn = sparse_fb ? std::min(th.seed_sn, 2.5f) : th.seed_sn;
      if (d.signal_adc >= th.min_signal_adc && d.sn_ratio >= eff_seed_sn) {
        scratch.event_seeds.emplace_back(d.event_key, eid);
      }
    }

    std::sort(scratch.event_keys.begin(), scratch.event_keys.end());
    const auto uniq_ev_end = std::unique(scratch.event_keys.begin(), scratch.event_keys.end());
    const std::size_t n_batch_events = std::max<std::size_t>(
        1U, static_cast<std::size_t>(std::distance(scratch.event_keys.begin(), uniq_ev_end)));

    std::sort(scratch.event_seeds.begin(), scratch.event_seeds.end(),
              [](const auto& a, const auto& b) noexcept { return a.first < b.first; });

    std::size_t quarantined_n = 0U;
    {
      std::lock_guard<std::mutex> lk(hot_mu_);
      hot_window_events_ += static_cast<std::uint64_t>(n_batch_events);
      // Exclude coherent EMI burst events (>= coherent_burst_seed_threshold_ seeds in one event)
      // so transient blast/EMI spikes do not falsely quarantine healthy strips (MED-05).
      std::size_t p = 0U;
      while (p < scratch.event_seeds.size()) {
        std::size_t q = p + 1U;
        while (q < scratch.event_seeds.size() &&
               scratch.event_seeds[q].first == scratch.event_seeds[p].first) {
          ++q;
        }
        if ((q - p) < coherent_burst_seed_threshold_) {
          for (std::size_t k = p; k < q; ++k) {
            ++hot_seed_counts_[scratch.event_seeds[k].second];
          }
        }
        p = q;
      }
      if (hot_window_events_ >= hot_strip_min_events_) {
        const double denom = static_cast<double>(hot_window_events_);
        for (const auto& kv : hot_seed_counts_) {
          if (static_cast<double>(kv.second) / denom >= hot_strip_occupancy_limit_) {
            quarantined_eids_.insert(kv.first);
          }
        }
        // Re-evaluate quarantine at each completed window boundary so transient bursts recover.
        if (hot_window_events_ >= hot_strip_window_events_) {
          std::unordered_set<std::uint32_t> refreshed;
          for (const auto& kv : hot_seed_counts_) {
            if (static_cast<double>(kv.second) / denom >= hot_strip_occupancy_limit_) {
              refreshed.insert(kv.first);
            }
          }
          quarantined_eids_ = std::move(refreshed);
          hot_window_events_ = 0;
          hot_seed_counts_.clear();
        }
      }
      local_quarantined = quarantined_eids_;
      quarantined_n = quarantined_eids_.size();
    }
    if (ctx.metrics != nullptr && quarantined_n > 0U) {
      ctx.metrics->SetCustomGauge("hot_strips_quarantined", static_cast<double>(quarantined_n));
    }
  }

  auto is_quarantined = [&](std::uint32_t eid) noexcept -> bool {
    return !local_quarantined.empty() && local_quarantined.count(eid) > 0U;
  };

  // Pass 1: collect all seeds (seed_sn_ AND min_signal_adc_).
  for (const auto& d : in.rows()) {
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    if (is_quarantined(eid)) {
      continue;
    }
    const bool sparse_fb = is_sparse_hw_zs_fallback(d, eid);
    if (cmap_) {
      const auto* entry = cmap_->LookupByElecId(eid);
      if (entry == nullptr || !entry->connected || entry->layer < 0 || entry->strip < 0) {
        continue;
      }
      if (is_static_masked(eid, entry)) {
        continue;
      }
      const auto th = thresholds_for_layer(entry->layer);
      const float eff_seed_sn = sparse_fb ? std::min(th.seed_sn, 2.5f) : th.seed_sn;
      if (d.signal_adc < th.min_signal_adc || d.sn_ratio < eff_seed_sn) {
        continue;
      }
      const std::uint32_t did = MakeDetId32(entry->layer, entry->axis, entry->strip);
      scratch.det_seeds.push_back(SeedKey{d.event_key, did});
    } else {
      if (is_static_masked(eid, nullptr)) {
        continue;
      }
      const float eff_seed_sn = sparse_fb ? std::min(seed_sn_, 2.5f) : seed_sn_;
      if (d.signal_adc < min_signal_adc_ || d.sn_ratio < eff_seed_sn) {
        continue;
      }
      scratch.elec_seeds.push_back(SeedKey{d.event_key, eid});
    }
  }

  if (scratch.det_seeds.empty() && scratch.elec_seeds.empty()) {
    return true;
  }

  std::sort(scratch.det_seeds.begin(), scratch.det_seeds.end());
  scratch.det_seeds.erase(std::unique(scratch.det_seeds.begin(), scratch.det_seeds.end()),
                          scratch.det_seeds.end());
  std::sort(scratch.elec_seeds.begin(), scratch.elec_seeds.end());
  scratch.elec_seeds.erase(std::unique(scratch.elec_seeds.begin(), scratch.elec_seeds.end()),
                           scratch.elec_seeds.end());

  // Pass 2: emit seeds (kCalibFlagSeed) and diffused adjacent neighbors above neighbor_sn_.
  // Note: min_signal_adc_ applies to seeds only so low-amplitude diffused neighbor tails
  // (>= neighbor_sn_ and signal_adc > 0) are preserved for accurate centroiding (MED-05).
  const bool track_hist =
      (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist);
  if (track_hist) {
    scratch.hist_vals.clear();
    scratch.hist_vals.reserve(n_in);
  }
  for (auto d : in.rows()) {
    if ((d.flags & kCalibFlagMasked) != 0U) {
      continue;
    }
    if (d.signal_adc <= 0.0f) {
      continue;
    }
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    if (is_quarantined(eid)) {
      continue;
    }

    const muon::conditions::ChannelMappingEntry* entry = nullptr;
    LayerThresholds th{seed_sn_, neighbor_sn_, min_signal_adc_};
    if (cmap_) {
      entry = cmap_->LookupByElecId(eid);
      // Never rescue unconnected electronics channels via electronics-channel fallback (MED-04).
      if (entry == nullptr || !entry->connected || entry->layer < 0 || entry->strip < 0) {
        continue;
      }
      if (is_static_masked(eid, entry)) {
        continue;
      }
      th = thresholds_for_layer(entry->layer);
    } else if (is_static_masked(eid, nullptr)) {
      continue;
    }
    const bool sparse_fb = is_sparse_hw_zs_fallback(d, eid);
    const float eff_seed_sn = sparse_fb ? std::min(th.seed_sn, 2.5f) : th.seed_sn;
    const float eff_neighbor_sn = sparse_fb ? std::min(th.neighbor_sn, 1.5f) : th.neighbor_sn;
    if (d.sn_ratio < eff_neighbor_sn) {
      continue;
    }

    const bool is_seed = (d.signal_adc >= th.min_signal_adc && d.sn_ratio >= eff_seed_sn);
    bool keep = is_seed;
    if (!keep) {
      if (cmap_ && entry != nullptr) {
        for (int delta = -neighbor_radius_; delta <= neighbor_radius_; ++delta) {
          if (delta == 0) continue;
          const std::int32_t adj_strip = static_cast<std::int32_t>(entry->strip) + delta;
          if (adj_strip < 0) continue;
          const std::uint32_t adj_did = MakeDetId32(entry->layer, entry->axis, adj_strip);
          if (std::binary_search(scratch.det_seeds.begin(), scratch.det_seeds.end(),
                                 SeedKey{d.event_key, adj_did})) {
            keep = true;
            break;
          }
        }
      } else {
        const auto fields = UnpackElecId32(eid);
        for (int delta = -neighbor_radius_; delta <= neighbor_radius_; ++delta) {
          if (delta == 0) continue;
          const int adj_ch = static_cast<int>(fields.channel) + delta;
          if (adj_ch < 0 || adj_ch >= 1024) continue;
          const std::uint32_t adj_eid =
              MakeElecId32(fields.board, fields.group, static_cast<std::uint16_t>(adj_ch));
          if (std::binary_search(scratch.elec_seeds.begin(), scratch.elec_seeds.end(),
                                 SeedKey{d.event_key, adj_eid})) {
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
    if (track_hist) {
      scratch.hist_vals.push_back(d.sn_ratio);
    }
  }
  if (track_hist && !scratch.hist_vals.empty()) {
    ctx.metrics->ObservePhysicsBatch("digis_zs_sn", scratch.hist_vals.data(),
                                     scratch.hist_vals.size(), 0.0, 100.0, 50U);
  }
  return true;
}

void RegisterZeroSuppressorStage() {
  StageRegistry::Instance().RegisterType<ZeroSuppressor>();
}

}  // namespace muon::preprocess
