#include "muon/conditions/v3/inspector_editor.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

namespace muon::conditions::v3 {
namespace {

struct CandidateWindow {
  EffectiveWindow win{};
  int tier{1};       // 2 = overlay_store (P2), 1 = base store (P1)
  int hop_rank{0};   // 1 = leaf timeline, 0 = parent timeline ("online")
  bool is_tombstone{false};
  std::int64_t clamped_from{0};
  std::int64_t clamped_to{0};
};

bool PrecedenceLess(const CandidateWindow& a, const CandidateWindow& b) noexcept {
  return std::tie(a.win.logical_seq, a.win.origin_db_uuid, a.win.origin_seq) <
         std::tie(b.win.logical_seq, b.win.origin_db_uuid, b.win.origin_seq);
}

std::string ClassifyOriginLabel(const CandidateWindow& cw, bool via_tombstone) {
  if (cw.win.clock_quality == "unsynced_holdover") {
    return "unsynced_holdover";
  }
  if (via_tombstone) {
    return "restored_parent";
  }
  if (cw.win.timeline == kTimelineOnline && cw.tier == 1) {
    return "online";
  }
  return "reconciled";
}

void DiffJsonRecursive(const nlohmann::json& lhs,
                       const nlohmann::json& rhs,
                       const std::string& path,
                       std::vector<DiffChangeEntry>& all_rows,
                       double eps) {
  if (lhs == rhs) {
    return;
  }
  if (lhs.is_object() && rhs.is_object()) {
    std::set<std::string> keys;
    for (auto it = lhs.begin(); it != lhs.end(); ++it) {
      keys.insert(it.key());
    }
    for (auto it = rhs.begin(); it != rhs.end(); ++it) {
      keys.insert(it.key());
    }
    for (const auto& k : keys) {
      const std::string child = path.empty() ? k : (path + "." + k);
      if (!lhs.contains(k)) {
        DiffChangeEntry e{};
        e.key = path.empty() ? "root" : path;
        e.field = k;
        e.lhs_value = "<missing>";
        e.rhs_value = rhs.at(k).dump();
        all_rows.push_back(std::move(e));
      } else if (!rhs.contains(k)) {
        DiffChangeEntry e{};
        e.key = path.empty() ? "root" : path;
        e.field = k;
        e.lhs_value = lhs.at(k).dump();
        e.rhs_value = "<missing>";
        all_rows.push_back(std::move(e));
      } else {
        DiffJsonRecursive(lhs.at(k), rhs.at(k), child, all_rows, eps);
      }
    }
    return;
  }
  if (lhs.is_number() && rhs.is_number()) {
    const double lv = lhs.get<double>();
    const double rv = rhs.get<double>();
    const double delta = rv - lv;
    if (std::fabs(delta) <= eps) {
      return;
    }
    DiffChangeEntry e{};
    e.key = path;
    e.field = path;
    e.lhs_value = lhs.dump();
    e.rhs_value = rhs.dump();
    e.delta_numeric = delta;
    e.has_delta_numeric = true;
    all_rows.push_back(std::move(e));
    return;
  }
  if (lhs.is_array() && rhs.is_array() && lhs.size() == rhs.size()) {
    for (std::size_t i = 0; i < lhs.size(); ++i) {
      DiffJsonRecursive(lhs[i], rhs[i], path + "[" + std::to_string(i) + "]", all_rows, eps);
    }
    return;
  }
  DiffChangeEntry e{};
  e.key = path;
  e.field = path;
  e.lhs_value = lhs.dump();
  e.rhs_value = rhs.dump();
  all_rows.push_back(std::move(e));
}

std::string ComputeCalibrationDiffJson(std::string_view lhs_calib_json,
                                       std::string_view rhs_calib_json) {
  try {
    const nlohmann::json lj =
        lhs_calib_json.empty() ? nlohmann::json::object() : nlohmann::json::parse(lhs_calib_json);
    const nlohmann::json rj =
        rhs_calib_json.empty() ? nlohmann::json::object() : nlohmann::json::parse(rhs_calib_json);
    if (lj == rj) {
      return "{}";
    }
    nlohmann::json out = nlohmann::json::object();
    out["changed"] = true;
    out["lhs"] = lj;
    out["rhs"] = rj;
    std::vector<DiffChangeEntry> diffs;
    DiffJsonRecursive(lj, rj, "calibration", diffs, 1e-12);
    nlohmann::json changed_arr = nlohmann::json::array();
    for (const auto& d : diffs) {
      changed_arr.push_back({
          {"field", d.field},
          {"lhs", d.lhs_value},
          {"rhs", d.rhs_value},
      });
    }
    out["changes"] = std::move(changed_arr);
    return out.dump();
  } catch (...) {
    nlohmann::json fallback = nlohmann::json::object();
    fallback["changed"] = (lhs_calib_json != rhs_calib_json);
    fallback["lhs_raw"] = std::string(lhs_calib_json);
    fallback["rhs_raw"] = std::string(rhs_calib_json);
    return fallback.dump();
  }
}

bool ResolveTargetTimelineForType(
    const IConditionsStore& store,
    const std::vector<std::shared_ptr<const IConditionsStore>>& overlay_stores,
    std::string_view condition_type,
    std::string_view condition_set,
    const ConditionSetRecord* cs_opt,
    std::string& timeline_out,
    std::optional<std::string>& parent_timeline_out) {
  if (cs_opt != nullptr) {
    const auto it = cs_opt->members.find(std::string(condition_type));
    if (it != cs_opt->members.end()) {
      timeline_out = it->second;
    } else if (condition_set == kConditionSetLiveOnline) {
      timeline_out = kTimelineOnline;
    } else {
      timeline_out = kTimelineReconciled;
    }
  } else if (condition_set == kConditionSetLiveOnline) {
    timeline_out = kTimelineOnline;
  } else if (condition_set == kConditionSetLatestReconciled) {
    timeline_out = kTimelineReconciled;
  } else {
    timeline_out = std::string(condition_set);
  }

  parent_timeline_out.reset();
  if (timeline_out == kTimelineOnline) {
    StationMetaRecord sm{};
    std::string merr;
    if (store.ReadStationMeta(sm, merr) && sm.deployment_tier == "candidate_overlay") {
      std::vector<EffectiveWindow> on_wins;
      const bool online_empty =
          !store.ListWindowsInRange(condition_type, kTimelineOnline, 0, kOpenEndedValidToNs,
                                    nullptr, on_wins, merr) ||
          on_wins.empty();
      if (online_empty) {
        std::vector<TimelineRecord> tls;
        if (store.ListTimelines(condition_type, tls, merr)) {
          for (const auto& tl : tls) {
            if (tl.timeline == kTimelineReconciled) {
              timeline_out = kTimelineReconciled;
              parent_timeline_out = tl.parent_timeline.has_value()
                                        ? tl.parent_timeline
                                        : std::optional<std::string>(kTimelineOnline);
              return true;
            }
          }
        }
      }
    }
  }

  auto check_timelines = [&](const IConditionsStore& s) -> bool {
    std::vector<TimelineRecord> tls;
    std::string err;
    if (!s.ListTimelines(condition_type, tls, err)) {
      return false;
    }
    for (const auto& tl : tls) {
      if (tl.timeline == timeline_out) {
        parent_timeline_out = tl.parent_timeline;
        return true;
      }
    }
    return false;
  };

  for (auto oit = overlay_stores.rbegin(); oit != overlay_stores.rend(); ++oit) {
    if (*oit != nullptr && check_timelines(**oit)) {
      return true;
    }
  }
  if (check_timelines(store)) {
    return true;
  }
  // If `reconciled` was requested (either via LATEST_RECONCILED or default member fallback on a
  // partial overlay ConditionSet) and does not exist in any store yet (e.g. conditions package),
  // fall back cleanly to `online`.
  if (timeline_out == kTimelineReconciled) {
    timeline_out = kTimelineOnline;
    parent_timeline_out.reset();
    return true;
  }
  if (timeline_out != kTimelineOnline) {
    parent_timeline_out = std::string(kTimelineOnline);
  }
  return true;
}

}  // namespace

ConditionsInspector::ConditionsInspector(std::shared_ptr<const IConditionsStore> store)
    : store_(std::move(store)) {}

bool ConditionsInspector::QuerySwimlanes(
    const std::vector<std::string>& condition_types,
    std::string_view condition_set,
    std::int64_t from_ns,
    std::int64_t to_ns,
    std::size_t max_buckets_per_type,
    std::vector<SwimlaneSeries>& out,
    std::string& error_out,
    const std::shared_ptr<const IConditionsStore>& overlay_store) const {
  std::vector<std::shared_ptr<const IConditionsStore>> ovls;
  if (overlay_store != nullptr) {
    ovls.push_back(overlay_store);
  }
  return QuerySwimlanes(condition_types, condition_set, from_ns, to_ns,
                        max_buckets_per_type, out, error_out, ovls);
}

bool ConditionsInspector::QuerySwimlanes(
    const std::vector<std::string>& condition_types,
    std::string_view condition_set,
    std::int64_t from_ns,
    std::int64_t to_ns,
    std::size_t max_buckets_per_type,
    std::vector<SwimlaneSeries>& out,
    std::string& error_out,
    const std::vector<std::shared_ptr<const IConditionsStore>>& overlay_stores) const {
  error_out.clear();
  out.clear();
  RegisterBuiltinConditionTypes();

  if (store_ == nullptr || !store_->IsOpen()) {
    error_out = "ConditionsInspector::QuerySwimlanes: store is not open";
    return false;
  }
  if (to_ns <= from_ns) {
    error_out = "ConditionsInspector::QuerySwimlanes: to_ns must be > from_ns";
    return false;
  }

  const std::size_t bucket_cap =
      (max_buckets_per_type == 0U)
          ? kMaxSwimlaneBuckets
          : std::min<std::size_t>(max_buckets_per_type, kMaxSwimlaneBuckets);

  std::vector<ConditionTypeTraits> registered_types;
  if (!store_->ListRegisteredTypes(registered_types, error_out)) {
    return false;
  }
  std::map<std::string, std::int64_t> max_age_s_by_type;
  std::set<std::string> seen_types;
  std::vector<std::string> union_types;
  auto absorb_registered = [&](const std::vector<ConditionTypeTraits>& rtypes) {
    for (const auto& t : rtypes) {
      if (max_age_s_by_type.find(t.condition_type) == max_age_s_by_type.end() ||
          max_age_s_by_type[t.condition_type] == 0) {
        max_age_s_by_type[t.condition_type] = t.recommended_max_age_s;
      }
      if (seen_types.insert(t.condition_type).second) {
        union_types.push_back(t.condition_type);
      }
    }
  };
  absorb_registered(registered_types);
  for (const auto& ovl : overlay_stores) {
    if (ovl == nullptr || !ovl->IsOpen()) continue;
    std::vector<ConditionTypeTraits> ovl_types;
    if (!ovl->ListRegisteredTypes(ovl_types, error_out)) {
      return false;
    }
    absorb_registered(ovl_types);
  }
  std::sort(union_types.begin(), union_types.end());
  for (const auto& t : ConditionTypeRegistry::Instance().ListTypes()) {
    if (max_age_s_by_type.find(t.condition_type) == max_age_s_by_type.end() ||
        max_age_s_by_type[t.condition_type] == 0) {
      max_age_s_by_type[t.condition_type] = t.recommended_max_age_s;
    }
  }

  std::vector<std::string> types_to_query = condition_types;
  if (types_to_query.empty()) {
    types_to_query = std::move(union_types);
  }

  ConditionSetRecord cs_rec{};
  ConditionSetRecord base_cs_rec{};
  bool base_has_cs = false;
  const ConditionSetRecord* cs_ptr = nullptr;
  const std::map<std::string, std::uint64_t>* base_vector_cut = nullptr;
  std::vector<ConditionSetRecord> ovl_cs_recs(overlay_stores.size());
  std::vector<bool> ovl_has_cs(overlay_stores.size(), false);
  {
    std::string cs_err;
    base_has_cs = store_->GetConditionSet(condition_set, base_cs_rec, cs_err);
    if (base_has_cs && base_cs_rec.locked) {
      base_vector_cut = &base_cs_rec.cuts;
    }
    bool cs_found = false;
    for (std::size_t oi = overlay_stores.size(); oi-- > 0U;) {
      const auto& ovl = overlay_stores[oi];
      if (ovl != nullptr && ovl->IsOpen() &&
          ovl->GetConditionSet(condition_set, ovl_cs_recs[oi], cs_err)) {
        ovl_has_cs[oi] = true;
        if (!cs_found) {
          cs_rec = ovl_cs_recs[oi];
          cs_ptr = &cs_rec;
          cs_found = true;
        }
      }
    }
    if (!cs_found && base_has_cs) {
      cs_rec = base_cs_rec;
      cs_ptr = &cs_rec;
    }
  }

  out.reserve(types_to_query.size());
  for (const auto& ctype : types_to_query) {
    SwimlaneSeries series{};
    series.condition_type = ctype;

    std::string base_tl;
    std::optional<std::string> base_parent_tl;
    bool query_base = true;
    if (base_has_cs) {
      const auto mit = base_cs_rec.members.find(ctype);
      if (mit == base_cs_rec.members.end()) {
        if (condition_set == kConditionSetLatestReconciled) {
          ResolveTargetTimelineForType(*store_, overlay_stores, ctype, condition_set, cs_ptr,
                                       base_tl, base_parent_tl);
        } else {
          query_base = false;
        }
      } else {
        base_tl = mit->second;
        std::vector<TimelineRecord> btls;
        std::string berr;
        if (store_->ListTimelines(ctype, btls, berr)) {
          for (const auto& t : btls) {
            if (t.timeline == base_tl) {
              base_parent_tl = t.parent_timeline;
              break;
            }
          }
        }
        if (!base_parent_tl.has_value() && base_tl != kTimelineOnline &&
            base_tl != kTimelineStaged) {
          base_parent_tl = std::string(kTimelineOnline);
        }
      }
    } else {
      ResolveTargetTimelineForType(*store_, overlay_stores, ctype, condition_set, cs_ptr,
                                   base_tl, base_parent_tl);
    }

    std::vector<CandidateWindow> candidates;
    auto collect_from = [&](const IConditionsStore& s, int tier, const std::string& tl,
                            int hop_rank, const std::map<std::string, std::uint64_t>* cut) -> bool {
      std::vector<EffectiveWindow> raw_wins;
      std::string lerr;
      if (!s.ListWindowsInRange(ctype, tl, from_ns, to_ns, cut, raw_wins, lerr)) {
        // Timeline might not exist in overlay_store or store; treat missing timeline as empty unless DB error.
        return true;
      }
      for (auto& w : raw_wins) {
        const std::int64_t w_from = std::max(from_ns, w.raw_valid_from_ns);
        const std::int64_t raw_to = w.raw_valid_to_ns.value_or(kOpenEndedValidToNs);
        const std::int64_t w_to = std::min(to_ns, raw_to);
        if (w_to <= w_from) {
          continue;
        }
        CandidateWindow cw{};
        cw.is_tombstone = w.payload_sha256.empty();
        cw.win = std::move(w);
        cw.tier = tier;
        cw.hop_rank = hop_rank;
        cw.clamped_from = w_from;
        cw.clamped_to = w_to;
        candidates.push_back(std::move(cw));
      }
      return true;
    };

    bool any_ovl_parent = false;
    for (std::size_t oi = 0U; oi < overlay_stores.size(); ++oi) {
      const auto& ovl = overlay_stores[oi];
      if (ovl != nullptr && ovl->IsOpen()) {
        if (ovl_has_cs[oi] &&
            condition_set != kConditionSetLiveOnline &&
            condition_set != kConditionSetLatestReconciled &&
            ovl_cs_recs[oi].members.find(ctype) == ovl_cs_recs[oi].members.end()) {
          // Overlay defines this ConditionSet explicitly without `ctype`: matches
          // ConditionsProvider (`missing_member -> std::nullopt`), preventing fallback to
          // `overlay/reconciled`.
          continue;
        }
        const int tier_id = 2 + static_cast<int>(oi);
        const ConditionSetRecord* ovl_cs_opt =
            ovl_has_cs[oi] ? &ovl_cs_recs[oi] : (base_has_cs ? &base_cs_rec : cs_ptr);
        std::string ovl_tl;
        std::optional<std::string> ovl_parent;
        ResolveTargetTimelineForType(*ovl, overlay_stores, ctype, condition_set, ovl_cs_opt,
                                     ovl_tl, ovl_parent);
        const std::map<std::string, std::uint64_t>* ovl_cut =
            (ovl_has_cs[oi] && ovl_cs_recs[oi].locked) ? &ovl_cs_recs[oi].cuts : nullptr;
        collect_from(*ovl, tier_id, ovl_tl, 1, ovl_cut);
        if (ovl_parent.has_value() && *ovl_parent != ovl_tl) {
          any_ovl_parent = true;
          collect_from(*ovl, tier_id, *ovl_parent, 0, ovl_cut);
        }
      }
    }
    if (query_base) {
      collect_from(*store_, 1, base_tl, 1, base_vector_cut);
      if (base_parent_tl.has_value() && *base_parent_tl != base_tl) {
        collect_from(*store_, 1, *base_parent_tl, 0, base_vector_cut);
      }
    }

    if (candidates.empty()) {
      out.push_back(std::move(series));
      continue;
    }

    // Build sorted unique critical timestamps in [from_ns, to_ns].
    std::vector<std::int64_t> pts;
    pts.reserve(candidates.size() * 2U + 2U);
    pts.push_back(from_ns);
    pts.push_back(to_ns);
    for (const auto& cw : candidates) {
      pts.push_back(cw.clamped_from);
      pts.push_back(cw.clamped_to);
    }
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

    // Index start/end events by point index for O(N log N) sweep.
    struct DeltaEvent {
      std::size_t cand_idx;
      bool add;
    };
    std::vector<std::vector<DeltaEvent>> events(pts.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      const auto it_s = std::lower_bound(pts.begin(), pts.end(), candidates[i].clamped_from);
      const auto it_e = std::lower_bound(pts.begin(), pts.end(), candidates[i].clamped_to);
      const auto s_idx = static_cast<std::size_t>(it_s - pts.begin());
      const auto e_idx = static_cast<std::size_t>(it_e - pts.begin());
      if (s_idx < e_idx) {
        events[s_idx].push_back({i, true});
        events[e_idx].push_back({i, false});
      }
    }

    // Separate active sets by (tier, hop_rank) so evaluation checks leaf -> parent cleanly.
    auto cmp_idx = [&](std::size_t lhs, std::size_t rhs) {
      if (PrecedenceLess(candidates[lhs], candidates[rhs])) {
        return true;
      }
      if (PrecedenceLess(candidates[rhs], candidates[lhs])) {
        return false;
      }
      return lhs < rhs;
    };
    std::vector<std::set<std::size_t, decltype(cmp_idx)>> ovl_leaf_sets(
        overlay_stores.size(), std::set<std::size_t, decltype(cmp_idx)>(cmp_idx));
    std::vector<std::set<std::size_t, decltype(cmp_idx)>> ovl_parent_sets(
        overlay_stores.size(), std::set<std::size_t, decltype(cmp_idx)>(cmp_idx));
    std::set<std::size_t, decltype(cmp_idx)> base_leaf(cmp_idx);
    std::set<std::size_t, decltype(cmp_idx)> base_parent(cmp_idx);

    auto pick_from = [&](const auto& active_set) -> const CandidateWindow* {
      if (active_set.empty()) {
        return nullptr;
      }
      return &candidates[*active_set.rbegin()];
    };

    const std::int64_t max_age_s = max_age_s_by_type[ctype];
    std::vector<SwimlaneSpan> raw_spans;

    for (std::size_t pi = 0; pi + 1U < pts.size(); ++pi) {
      for (const auto& ev : events[pi]) {
        const auto& cw = candidates[ev.cand_idx];
        auto& target_set =
            (cw.tier >= 2)
                ? ((cw.hop_rank == 1)
                       ? ovl_leaf_sets[static_cast<std::size_t>(cw.tier - 2)]
                       : ovl_parent_sets[static_cast<std::size_t>(cw.tier - 2)])
                : ((cw.hop_rank == 1) ? base_leaf : base_parent);
        if (ev.add) {
          target_set.insert(ev.cand_idx);
        } else {
          target_set.erase(ev.cand_idx);
        }
      }

      const std::int64_t seg_from = pts[pi];
      const std::int64_t seg_to = pts[pi + 1U];
      if (seg_to <= seg_from) {
        continue;
      }

      const CandidateWindow* winner = nullptr;
      bool via_tombstone = false;

      for (std::size_t oi = ovl_leaf_sets.size(); oi-- > 0;) {
        if (const CandidateWindow* ol = pick_from(ovl_leaf_sets[oi])) {
          if (ol->is_tombstone) {
            via_tombstone = true;
          } else {
            winner = ol;
          }
          break;
        }
      }
      if (winner == nullptr && !via_tombstone) {
        if (const CandidateWindow* bl = pick_from(base_leaf)) {
          if (bl->is_tombstone) {
            via_tombstone = true;
          } else {
            winner = bl;
          }
        }
      }
      if (winner == nullptr && (any_ovl_parent || base_parent_tl.has_value())) {
        for (std::size_t oi = ovl_parent_sets.size(); oi-- > 0;) {
          if (const CandidateWindow* op = pick_from(ovl_parent_sets[oi])) {
            if (!op->is_tombstone) {
              winner = op;
              break;
            }
          }
        }
        if (winner == nullptr) {
          if (const CandidateWindow* bp = pick_from(base_parent)) {
            if (!bp->is_tombstone) {
              winner = bp;
            }
          }
        }
      }

      if (winner == nullptr) {
        continue;
      }

      const std::string origin_label = ClassifyOriginLabel(*winner, via_tombstone);
      const bool is_open_ended = !winner->win.raw_valid_to_ns.has_value();
      const bool is_stale =
          (max_age_s > 0 && is_open_ended &&
           (to_ns - winner->win.raw_valid_from_ns) >
               max_age_s * 1'000'000'000LL);

      if (!raw_spans.empty()) {
        auto& prev = raw_spans.back();
        if (prev.valid_to_ns == seg_from &&
            prev.payload_sha256 == winner->win.payload_sha256 &&
            prev.timeline == winner->win.timeline &&
            prev.epoch_id == winner->win.epoch_id &&
            prev.origin_label == origin_label &&
            prev.stale == is_stale) {
          prev.valid_to_ns = seg_to;
          continue;
        }
      }

      SwimlaneSpan span{};
      span.condition_type = ctype;
      span.timeline = winner->win.timeline;
      span.valid_from_ns = seg_from;
      span.valid_to_ns = seg_to;
      span.payload_sha256 = winner->win.payload_sha256;
      span.epoch_id = winner->win.epoch_id;
      span.origin_label = origin_label;
      span.stale = is_stale;
      span.coalesced_count = 1U;
      raw_spans.push_back(std::move(span));
    }

    // Coalesce into <= bucket_cap summary buckets if needed.
    if (raw_spans.size() <= bucket_cap) {
      series.spans = std::move(raw_spans);
    } else {
      series.spans.reserve(bucket_cap);
      const std::size_t n = raw_spans.size();
      for (std::size_t b = 0; b < bucket_cap; ++b) {
        const std::size_t idx_begin = (b * n) / bucket_cap;
        const std::size_t idx_end = ((b + 1U) * n) / bucket_cap;
        if (idx_begin >= idx_end) {
          continue;
        }
        SwimlaneSpan bucket = raw_spans[idx_begin];
        bucket.valid_to_ns = raw_spans[idx_end - 1U].valid_to_ns;
        bucket.payload_sha256 = raw_spans[idx_end - 1U].payload_sha256;
        bucket.epoch_id = raw_spans[idx_end - 1U].epoch_id;
        bucket.timeline = raw_spans[idx_end - 1U].timeline;
        std::size_t total_coalesced = 0U;
        bool any_stale = false;
        for (std::size_t k = idx_begin; k < idx_end; ++k) {
          total_coalesced += raw_spans[k].coalesced_count;
          any_stale = any_stale || raw_spans[k].stale;
        }
        bucket.coalesced_count = total_coalesced;
        bucket.stale = any_stale;
        if (idx_end - idx_begin > 1U) {
          bucket.origin_label = "bucket_summary";
        }
        series.spans.push_back(std::move(bucket));
      }
    }

    out.push_back(std::move(series));
  }

  return true;
}

bool ConditionsInspector::QueryPromotions(std::size_t limit,
                                          std::vector<PromotionRecord>& out,
                                          std::string& error_out) const {
  error_out.clear();
  out.clear();
  if (store_ == nullptr || !store_->IsOpen()) {
    error_out = "ConditionsInspector::QueryPromotions: store is not open";
    return false;
  }
  return store_->ListPromotions(limit, out, error_out);
}

bool ConditionsInspector::DiffPayloads(std::string_view lhs_sha256,
                                       std::string_view rhs_sha256,
                                       const DiffQueryOpts& opts,
                                       ConditionDiffResult& out,
                                       std::string& error_out,
                                       std::string_view lhs_calib_json,
                                       std::string_view rhs_calib_json) const {
  error_out.clear();
  out = ConditionDiffResult{};
  RegisterBuiltinConditionTypes();

  if (store_ == nullptr || !store_->IsOpen()) {
    error_out = "ConditionsInspector::DiffPayloads: store is not open";
    return false;
  }

  DiffQueryOpts bounded_opts = opts;
  if (bounded_opts.limit == 0U || bounded_opts.limit > DiffQueryOpts::kMaxDiffRows) {
    bounded_opts.limit = DiffQueryOpts::kMaxDiffRows;
  }

  ConditionDocument lhs_doc;
  if (!store_->LoadDocument(lhs_sha256, lhs_calib_json, lhs_doc, error_out)) {
    return false;
  }
  ConditionDocument rhs_doc;
  if (!store_->LoadDocument(rhs_sha256, rhs_calib_json, rhs_doc, error_out)) {
    return false;
  }

  if (lhs_doc.condition_type() != rhs_doc.condition_type()) {
    error_out = "DiffPayloads type mismatch: '" + lhs_doc.condition_type() + "' vs '" +
                rhs_doc.condition_type() + "'";
    return false;
  }

  const auto codec = ConditionTypeRegistry::Instance().FindCodec(lhs_doc.condition_type());
  if (codec != nullptr) {
    if (!codec->DiffPayloads(lhs_doc, rhs_doc, bounded_opts, out, error_out)) {
      return false;
    }
  } else {
    // Generic JSON tree diff fallback for unregistered plugins.
    std::string ljson;
    std::string rjson;
    if (!lhs_doc.ExportParamsJsonString(ljson, error_out) ||
        !rhs_doc.ExportParamsJsonString(rjson, error_out)) {
      return false;
    }
    const nlohmann::json lj = nlohmann::json::parse(ljson);
    const nlohmann::json rj = nlohmann::json::parse(rjson);
    std::vector<DiffChangeEntry> all_rows;
    DiffJsonRecursive(lj, rj, "", all_rows, bounded_opts.numeric_epsilon);
    out.condition_type = lhs_doc.condition_type();
    out.lhs_sha256 = std::string(lhs_sha256);
    out.rhs_sha256 = std::string(rhs_sha256);
    out.total_changes = all_rows.size();
    const std::size_t start = std::min(bounded_opts.offset, all_rows.size());
    const std::size_t end = std::min(start + bounded_opts.limit, all_rows.size());
    out.truncated = (end < all_rows.size());
    for (std::size_t i = start; i < end; ++i) {
      out.rows.push_back(std::move(all_rows[i]));
    }
    out.summary_json = nlohmann::json({{"total_changes", out.total_changes}}).dump();
  }

  if (out.rows.size() > bounded_opts.limit) {
    out.rows.resize(bounded_opts.limit);
    out.truncated = true;
  }
  if (out.lhs_sha256.empty()) {
    out.lhs_sha256 = std::string(lhs_sha256);
  }
  if (out.rhs_sha256.empty()) {
    out.rhs_sha256 = std::string(rhs_sha256);
  }
  out.calibration_diff_json = ComputeCalibrationDiffJson(lhs_calib_json, rhs_calib_json);
  return true;
}

bool ConditionsInspector::DiffConditionSets(std::string_view lhs_set,
                                            std::string_view rhs_set,
                                            std::int64_t from_ns,
                                            std::int64_t to_ns,
                                            const DiffQueryOpts& opts,
                                            std::vector<SetDiffSpanEntry>& out,
                                            std::string& error_out) const {
  error_out.clear();
  out.clear();

  std::vector<SwimlaneSeries> lhs_lanes;
  std::vector<SwimlaneSeries> rhs_lanes;
  if (!QuerySwimlanes({}, lhs_set, from_ns, to_ns, kMaxSwimlaneBuckets, lhs_lanes, error_out) ||
      !QuerySwimlanes({}, rhs_set, from_ns, to_ns, kMaxSwimlaneBuckets, rhs_lanes, error_out)) {
    return false;
  }

  std::map<std::string, const std::vector<SwimlaneSpan>*> lhs_map;
  std::map<std::string, const std::vector<SwimlaneSpan>*> rhs_map;
  std::set<std::string> all_types;
  for (const auto& s : lhs_lanes) {
    lhs_map[s.condition_type] = &s.spans;
    all_types.insert(s.condition_type);
  }
  for (const auto& s : rhs_lanes) {
    rhs_map[s.condition_type] = &s.spans;
    all_types.insert(s.condition_type);
  }

  for (const auto& ctype : all_types) {
    const std::vector<SwimlaneSpan> empty_vec;
    const auto& lspans = (lhs_map.count(ctype) != 0U) ? *lhs_map[ctype] : empty_vec;
    const auto& rspans = (rhs_map.count(ctype) != 0U) ? *rhs_map[ctype] : empty_vec;

    std::vector<std::int64_t> pts;
    pts.reserve((lspans.size() + rspans.size()) * 2U + 2U);
    for (const auto& sp : lspans) {
      pts.push_back(sp.valid_from_ns);
      pts.push_back(sp.valid_to_ns);
    }
    for (const auto& sp : rspans) {
      pts.push_back(sp.valid_from_ns);
      pts.push_back(sp.valid_to_ns);
    }
    if (pts.empty()) {
      continue;
    }
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

    auto find_at = [](const std::vector<SwimlaneSpan>& spans, std::int64_t t) -> std::string {
      for (const auto& sp : spans) {
        if (t >= sp.valid_from_ns && t < sp.valid_to_ns) {
          return sp.payload_sha256;
        }
      }
      return {};
    };

    for (std::size_t i = 0; i + 1U < pts.size(); ++i) {
      const std::int64_t a = pts[i];
      const std::int64_t b = pts[i + 1U];
      if (b <= a) {
        continue;
      }
      const std::string lsha = find_at(lspans, a);
      const std::string rsha = find_at(rspans, a);
      if (lsha == rsha) {
        continue;
      }
      if (!out.empty()) {
        auto& prev = out.back();
        if (prev.condition_type == ctype && prev.valid_to_ns == a &&
            prev.lhs_sha256 == lsha && prev.rhs_sha256 == rsha) {
          prev.valid_to_ns = b;
          continue;
        }
      }

      SetDiffSpanEntry entry{};
      entry.condition_type = ctype;
      entry.valid_from_ns = a;
      entry.valid_to_ns = b;
      entry.lhs_sha256 = lsha;
      entry.rhs_sha256 = rsha;
      if (!lsha.empty() && !rsha.empty()) {
        ConditionDiffResult diff_res;
        std::string derr;
        if (DiffPayloads(lsha, rsha, opts, diff_res, derr)) {
          entry.semantic_diff = std::move(diff_res);
        }
      }
      out.push_back(std::move(entry));
    }
  }

  return true;
}

bool ConditionsInspector::ExplainAt(const ConditionsBindingConfig& config,
                                    std::int64_t utc_ns,
                                    ConditionsReceipt& receipt_out,
                                    std::string& error_out,
                                    double pre_iov_grace_s) const {
  error_out.clear();
  receipt_out = ConditionsReceipt{};
  RegisterBuiltinConditionTypes();

  const bool has_explicit_config_source =
      (config.db_path.has_value() && !config.db_path->empty()) ||
      (config.mcap_bundle_zstd_bytes.has_value() && !config.mcap_bundle_zstd_bytes->empty()) ||
      (config.package_dir.has_value() && !config.package_dir->empty()) ||
      [&]() {
        for (const auto& kv : config.spec.sources) {
          const auto& src = kv.second;
          if (!src.path.empty() || src.kind == "memory") {
            return true;
          }
        }
        return false;
      }();

  std::unique_ptr<ConditionsProvider> provider;
  if (store_ != nullptr && store_->IsOpen() && !has_explicit_config_source) {
    if (!ConditionsProvider::OpenFromStores(
            config, store_, nullptr, provider, error_out)) {
      return false;
    }
  } else {
    if (!ConditionsProvider::Open(config, provider, error_out)) {
      return false;
    }
  }
  return provider->ExplainReceipt(utc_ns, receipt_out, error_out, pre_iov_grace_s);
}

}  // namespace muon::conditions::v3
