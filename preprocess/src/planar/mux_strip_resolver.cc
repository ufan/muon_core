#include "planar/mux_strip_resolver.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "planar/direct_channel_mapper.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor MuxStripResolver::Describe() const {
  return {
      "MuxStripResolver",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Resolves multiplexed strip candidates via neighbor continuity and cross-plane support",
      {
          {"digis", "digis.zs", CalibDigi::kTypeName, true, false},
          {"hits", "hits.mux", StripHit::kTypeName, true, true},
      },
  };
}

bool MuxStripResolver::Configure(const StageConfig& cfg,
                                 const ConditionsBundle& conds,
                                 const BatchSchema& schema,
                                 std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }
  cmap_ = conds.channel_map;
  if (!cmap_) {
    error_out = "MuxStripResolver requires ConditionsBundle::channel_map";
    return false;
  }
  geom_ = conds.geometry;
  chip_filter_ = ParseChipFilterCsv(cfg.params.GetString("adm_chips"));
  max_neighbor_dist_ =
      static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("max_neighbor_dist", 3)));
  mux_factor_ = static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("mux_factor", 1)));
  mux_stride_ = static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("mux_stride", 64)));
  emit_ambiguous_ = cfg.params.GetBool("emit_ambiguous", false);
  return true;
}

bool MuxStripResolver::Process(BatchFrame& frame,
                               StageExecContext& /*ctx*/,
                               std::string& /*error_out*/) {
  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<StripHit>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  // Fast path: if neither ChannelMap carries explicit mux candidates nor mux_factor > 1,
  // act as a deterministic branch mapper (preserves T3 == T1 direct/mux branch split parity).
  if (!cmap_->HasMuxMappings() && mux_factor_ <= 1) {
    for (const auto& d : in.rows()) {
      if (!chip_filter_.empty() && chip_filter_.count(static_cast<int>(d.chip)) == 0U) {
        continue;
      }
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      const auto* entry = cmap_->LookupByElecId(eid);
      if (entry == nullptr || !entry->connected || entry->layer < 0 || entry->strip < 0) {
        continue;
      }
      out.push_back(MakeMappedStripHit(d, *entry, geom_.get(), true));
    }
    return true;
  }

  // Gather candidate sets per filtered digi AND collect unambiguous strip occupancy
  // (from direct channels + unique entries across the whole batch) per event for scoring.
  struct CandidateList {
    std::size_t digi_idx{0};
    std::vector<muon::conditions::ChannelMappingEntry> cands{};
  };

  using PlaneKey = std::tuple<std::uint64_t, std::int8_t, char>;
  std::map<PlaneKey, std::vector<std::pair<std::int16_t, float>>> plane_evidence;
  std::map<std::pair<std::uint64_t, std::int8_t>, std::set<char>> active_axes;

  std::vector<CandidateList> work;
  work.reserve(in.size());

  for (std::size_t i = 0U; i < in.size(); ++i) {
    const auto& d = in[i];
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const auto& explicit_mux = cmap_->MuxCandidates(d.adm, d.chip, d.ch);
    const auto* base_entry = cmap_->LookupByElecId(eid);

    std::vector<muon::conditions::ChannelMappingEntry> cands;
    if (!explicit_mux.empty()) {
      cands = explicit_mux;
    } else if (base_entry != nullptr && base_entry->connected) {
      if (mux_factor_ > 1) {
        const auto* pg = geom_ ? geom_->Plane(base_entry->layer, base_entry->axis) : nullptr;
        const int n_strips = pg ? static_cast<int>(pg->n_strips) : 1024;
        for (int k = 0; k < mux_factor_; ++k) {
          const int cand_strip = static_cast<int>(base_entry->strip) + k * mux_stride_;
          if (cand_strip < 0 || cand_strip >= n_strips) {
            continue;
          }
          muon::conditions::ChannelMappingEntry ce = *base_entry;
          ce.strip = static_cast<std::int16_t>(cand_strip);
          cands.push_back(ce);
        }
      } else {
        cands.push_back(*base_entry);
      }
    }

    // Populate plane evidence from unambiguous hits (1 candidate across entire frame).
    if (cands.size() == 1U && cands[0].connected && cands[0].layer >= 0 && cands[0].strip >= 0) {
      plane_evidence[{d.event_key, cands[0].layer, cands[0].axis}].emplace_back(
          cands[0].strip, std::max(1.0f, d.sn_ratio));
      active_axes[{d.event_key, cands[0].layer}].insert(cands[0].axis);
    } else {
      // Weakly register candidate positions so dense clusters support adjacent candidates.
      for (const auto& ce : cands) {
        if (ce.connected && ce.layer >= 0 && ce.strip >= 0) {
          plane_evidence[{d.event_key, ce.layer, ce.axis}].emplace_back(
              ce.strip, 0.25f * std::max(1.0f, d.sn_ratio));
        }
      }
    }

    if (!chip_filter_.empty() && chip_filter_.count(static_cast<int>(d.chip)) == 0U) {
      continue;
    }
    if (!cands.empty()) {
      work.push_back(CandidateList{i, std::move(cands)});
    }
  }

  for (const auto& item : work) {
    const auto& d = in[item.digi_idx];
    if (item.cands.size() == 1U) {
      const auto& ce = item.cands[0];
      if (ce.connected && ce.layer >= 0 && ce.strip >= 0) {
        out.push_back(MakeMappedStripHit(d, ce, geom_.get(), true));
      }
      continue;
    }

    std::size_t best_idx = 0U;
    double best_score = -1.0;
    std::size_t ties = 0U;
    for (std::size_t c = 0U; c < item.cands.size(); ++c) {
      const auto& ce = item.cands[c];
      if (!ce.connected || ce.layer < 0 || ce.strip < 0) {
        continue;
      }
      double score = 0.0;
      const auto ev_it = plane_evidence.find({d.event_key, ce.layer, ce.axis});
      if (ev_it != plane_evidence.end()) {
        for (const auto& [other_strip, w] : ev_it->second) {
          const int dist = std::abs(static_cast<int>(other_strip) - static_cast<int>(ce.strip));
          if (dist > 0 && dist <= max_neighbor_dist_) {
            score += static_cast<double>(w) / static_cast<double>(dist);
          }
        }
      }
      const auto ax_it = active_axes.find({d.event_key, ce.layer});
      if (ax_it != active_axes.end() && ax_it->second.size() >= 2U) {
        score += 1.0;
      }
      if (score > best_score + 1e-6) {
        best_score = score;
        best_idx = c;
        ties = 1U;
      } else if (std::fabs(score - best_score) <= 1e-6) {
        ++ties;
      }
    }

    if (best_score <= 0.0 && !emit_ambiguous_) {
      // Unambiguous tie with zero context support: emit first nominal candidate cleanly.
      out.push_back(MakeMappedStripHit(d, item.cands[0], geom_.get(), true));
    } else if (emit_ambiguous_ && ties > 1U) {
      for (const auto& ce : item.cands) {
        if (ce.connected && ce.layer >= 0 && ce.strip >= 0) {
          out.push_back(MakeMappedStripHit(d, ce, geom_.get(), true));
        }
      }
    } else {
      out.push_back(MakeMappedStripHit(d, item.cands[best_idx], geom_.get(), true));
    }
  }
  return true;
}

void RegisterMuxStripResolverStage() {
  StageRegistry::Instance().RegisterType<MuxStripResolver>();
}

}  // namespace muon::preprocess
