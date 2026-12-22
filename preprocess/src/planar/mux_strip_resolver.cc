#include "planar/mux_strip_resolver.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <string_view>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"
#include "planar/direct_channel_mapper.hh"

namespace muon::preprocess {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::conditions::v3;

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
                                 const ConditionsBundle& /*conds*/,
                                 const BatchSchema& schema,
                                 std::string& error_out) {
  const auto desc = Describe();
  in_slot_ = ResolveConfiguredSlot(cfg, desc, "digis", schema, true, error_out);
  out_slot_ = ResolveConfiguredSlot(cfg, desc, "hits", schema, true, error_out);
  if (in_slot_ == kInvalidSlotId || out_slot_ == kInvalidSlotId) {
    return false;
  }
  cmap_slot_ = ConditionTypeRegistry::Instance().SlotForType(PlanarChannelMap::kTypeId);
  chip_filter_ = ParseChipFilterCsv(cfg.params.GetString("adm_chips"));
  max_neighbor_dist_ =
      static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("max_neighbor_dist", 3)));
  mux_factor_ = static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("mux_factor", 1)));
  mux_stride_ = static_cast<int>(std::max<std::int64_t>(1, cfg.params.GetInt("mux_stride", 64)));
  emit_ambiguous_ = cfg.params.GetBool("emit_ambiguous", false);
  return true;
}

bool MuxStripResolver::Process(BatchFrame& frame,
                               StageExecContext& ctx,
                               std::string& error_out) {
  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  if (slice == nullptr) {
    error_out = "MuxStripResolver missing ConditionsSlice (kFailFastProduction)";
    return false;
  }
  const auto cmap = cmap_cache_.Get(slice->Get<PlanarChannelMap>(cmap_slot_));
  if (!cmap) {
    error_out = "MuxStripResolver missing PlanarChannelMap in ConditionsSlice";
    return false;
  }
  const auto eff_geom = slice->GetDerived<PlanarEffectiveGeometry>();

  const auto& in = frame.ConstColumn<CalibDigi>(in_slot_);
  auto& out = frame.MutableColumn<StripHit>(out_slot_);
  out.clear_keep_capacity();
  out.reserve(in.size());

  if (!cmap->has_mux_mappings() && mux_factor_ <= 1) {
    for (const auto& d : in.rows()) {
      if (!chip_filter_.empty() && chip_filter_.count(static_cast<int>(d.chip)) == 0U) {
        continue;
      }
      const std::uint32_t eid =
          (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
      const auto* entry = cmap->LookupByElecId(eid);
      if (entry == nullptr || !entry->connected || entry->chamber_id < 0 || entry->strip < 0) {
        continue;
      }
      out.push_back(MakeMappedStripHit(d, *entry, eff_geom.get(), true));
    }
    return true;
  }

  struct CandidateList {
    std::size_t digi_idx{0};
    std::vector<detail::MappedChannelEntry> cands{};
  };

  using PlaneKey = std::tuple<std::uint64_t, std::int32_t, char>;
  std::map<PlaneKey, std::vector<std::pair<std::int32_t, float>>> plane_evidence;
  std::map<std::pair<std::uint64_t, std::int32_t>, std::set<char>> active_axes;

  std::vector<CandidateList> work;
  work.reserve(in.size());

  for (std::size_t i = 0U; i < in.size(); ++i) {
    const auto& d = in[i];
    const std::uint32_t eid =
        (d.elec_id32 != 0U) ? d.elec_id32 : MakeFx3ElecId(d.adm, d.chip, d.ch);
    const auto* explicit_mux = cmap->MuxCandidates(eid);
    const auto* base_entry = cmap->LookupByElecId(eid);

    std::vector<detail::MappedChannelEntry> cands;
    if (explicit_mux != nullptr && explicit_mux->size() > 1U) {
      cands = *explicit_mux;
    } else if (base_entry != nullptr && base_entry->connected) {
      if (mux_factor_ > 1) {
        int n_strips = 1024;
        if (eff_geom) {
          if (const auto* ch = eff_geom->FindChamber(base_entry->chamber_id)) {
            const char vbuf[2]{base_entry->axis, '\0'};
            if (const auto* vw = ch->FindView(std::string_view(vbuf, 1U))) {
              n_strips = static_cast<int>(vw->n_channels);
            }
          }
        }
        for (int k = 0; k < mux_factor_; ++k) {
          const int cand_strip = base_entry->strip + k * mux_stride_;
          if (cand_strip < 0 || cand_strip >= n_strips) {
            continue;
          }
          detail::MappedChannelEntry ce = *base_entry;
          ce.strip = cand_strip;
          cands.push_back(ce);
        }
      } else {
        cands.push_back(*base_entry);
      }
    }

    if (cands.size() == 1U && cands[0].connected && cands[0].chamber_id >= 0 &&
        cands[0].strip >= 0) {
      plane_evidence[{d.event_key, cands[0].chamber_id, cands[0].axis}].emplace_back(
          cands[0].strip, std::max(1.0f, d.sn_ratio));
      active_axes[{d.event_key, cands[0].chamber_id}].insert(cands[0].axis);
    } else {
      for (const auto& ce : cands) {
        if (ce.connected && ce.chamber_id >= 0 && ce.strip >= 0) {
          plane_evidence[{d.event_key, ce.chamber_id, ce.axis}].emplace_back(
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
      if (ce.connected && ce.chamber_id >= 0 && ce.strip >= 0) {
        out.push_back(MakeMappedStripHit(d, ce, eff_geom.get(), true));
      }
      continue;
    }

    std::size_t best_idx = 0U;
    double best_score = -1.0;
    std::size_t ties = 0U;
    for (std::size_t c = 0U; c < item.cands.size(); ++c) {
      const auto& ce = item.cands[c];
      if (!ce.connected || ce.chamber_id < 0 || ce.strip < 0) {
        continue;
      }
      double score = 0.0;
      const auto ev_it = plane_evidence.find({d.event_key, ce.chamber_id, ce.axis});
      if (ev_it != plane_evidence.end()) {
        for (const auto& [other_strip, w] : ev_it->second) {
          const int dist = std::abs(other_strip - ce.strip);
          if (dist > 0 && dist <= max_neighbor_dist_) {
            score += static_cast<double>(w) / static_cast<double>(dist);
          }
        }
      }
      const auto ax_it = active_axes.find({d.event_key, ce.chamber_id});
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
      out.push_back(MakeMappedStripHit(d, item.cands[0], eff_geom.get(), true));
    } else if (emit_ambiguous_ && ties > 1U) {
      for (const auto& ce : item.cands) {
        if (ce.connected && ce.chamber_id >= 0 && ce.strip >= 0) {
          out.push_back(MakeMappedStripHit(d, ce, eff_geom.get(), true));
        }
      }
    } else {
      out.push_back(MakeMappedStripHit(d, item.cands[best_idx], eff_geom.get(), true));
    }
  }
  return true;
}

void RegisterMuxStripResolverStage() {
  StageRegistry::Instance().RegisterType<MuxStripResolver>();
}

}  // namespace muon::preprocess
