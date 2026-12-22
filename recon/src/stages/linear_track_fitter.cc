#include "stages/linear_track_fitter.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "stages/track_fit_math.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor LinearTrackFitter::Describe() const {
  return {
      "LinearTrackFitter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Covariance-weighted 3D WLS track fitter across detector layers with N-1 fallback and 5-of-6 rescue",
      {
          {"events", "events", EventHeader::kTypeName, false, false},
          {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, false},
          {"tracks", "tracks", Track::kTypeName, true, true},
      },
  };
}

bool LinearTrackFitter::Configure(const StageConfig& cfg,
                                  const ConditionsBundle& conds,
                                  const BatchSchema& schema,
                                  std::string& error_out) {
  const auto desc = Describe();
  events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, false, error_out);
  sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
  tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
  std::int64_t default_min_layers = 3;
  dut_chambers_.clear();
  for (std::int32_t c : conds.tuning.dut_chambers) dut_chambers_.insert(c);
  disabled_chambers_.clear();
  for (std::int32_t c : conds.tuning.disabled_chambers) disabled_chambers_.insert(c);
  has_explicit_min_layers_ = cfg.params.Has("min_layers");
  has_explicit_fiducial_ = cfg.params.Has("fiducial_half_width_mm");

  const auto init_geom = detail::ResolveEffectiveGeometry(conds.initial_slice.get());
  if (init_geom) {
    const std::size_t trk =
        detail::CountTrackerChambers(init_geom.get(), dut_chambers_, disabled_chambers_);
    if (trk >= 2U) {
      default_min_layers = static_cast<std::int64_t>(trk);
    }
  }
  min_layers_ = static_cast<std::size_t>(
      std::max<std::int64_t>(2, cfg.params.GetInt("min_layers", default_min_layers)));
  max_candidates_per_layer_ = static_cast<std::size_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("max_candidates_per_layer", 64)));
  max_combinations_ = static_cast<std::size_t>(
      std::max<std::int64_t>(64, cfg.params.GetInt("max_combinations", 16384)));
  allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
  exclude_dut_layers_ = cfg.params.GetBool("exclude_dut_layers", true);
  max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.tuning.max_track_rmse_mm);
  mcs_momentum_prior_gev_ =
      cfg.params.GetDouble("mcs_momentum_prior_gev", conds.tuning.mcs_momentum_prior_gev);
  const double default_fid = detail::MaxChamberHalfApertureMm(init_geom.get());
  fiducial_half_width_mm_ = cfg.params.GetDouble("fiducial_half_width_mm", default_fid);
  if (!wp_eval_.ConfigureFromStage(cfg, conds, error_out)) {
    error_out = "LinearTrackFitter " + error_out;
    return false;
  }
  return sp_slot_ != kInvalidSlotId && tracks_slot_ != kInvalidSlotId;
}

bool LinearTrackFitter::Process(BatchFrame& frame,
                                StageExecContext& ctx,
                                std::string& /*error_out*/) {
  const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
  auto& tracks_out = frame.MutableColumn<Track>(tracks_slot_);
  tracks_out.clear_keep_capacity();

  const FlatTable<EventHeader>* events =
      (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_))
          ? &frame.ConstColumn<EventHeader>(events_slot_)
          : nullptr;

  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  const auto eff_geom_shared = detail::ResolveEffectiveGeometry(slice);
  const auto* eff_geom = eff_geom_shared.get();

  std::size_t eff_min_layers = min_layers_;
  if (!has_explicit_min_layers_ && eff_geom != nullptr) {
    const std::size_t trk =
        detail::CountTrackerChambers(eff_geom, dut_chambers_, disabled_chambers_);
    if (trk >= 2U) {
      eff_min_layers = trk;
    }
  }
  const double eff_fid =
      (!has_explicit_fiducial_ && eff_geom != nullptr)
          ? detail::MaxChamberHalfApertureMm(eff_geom)
          : fiducial_half_width_mm_;

  TrackFitOptions full_opts{};
  full_opts.min_layers_x = eff_min_layers;
  full_opts.min_layers_y = eff_min_layers;
  full_opts.allow_single_missing_plane = false;
  full_opts.max_rmse_mm = max_rmse_mm_;
  full_opts.fiducial_half_width_mm = eff_fid;
  full_opts.geometry = eff_geom;
  full_opts.mcs_momentum_prior_gev = mcs_momentum_prior_gev_;
  full_opts.frame_id = kTrackFrameDetector;

  TrackFitOptions rescue_opts = full_opts;
  rescue_opts.allow_single_missing_plane = allow_single_missing_plane_;

  struct StagedLinearTrack {
    Track track{};
    TrackWorkingPointDecision dec{};
  };
  std::vector<StagedLinearTrack> staged_tracks;
  std::uint64_t batch_mva_full = 0U;
  std::uint64_t batch_mva_total = 0U;

  const std::size_t n_ev = sp_tbl.EventCount();
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto sp_slice = sp_tbl.event_slice(ev_i);
    if (sp_slice.empty()) {
      continue;
    }

    // Group SpacePoints by layer sorted by layer Z descending.
    std::map<std::int8_t, std::vector<const SpacePoint*>> per_layer;
    std::uint32_t ev_max_plane_mult = 1U;
    std::size_t ev_n_2d_anchors = 0U;
    for (const auto& sp : sp_slice) {
      if (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip) &&
          detail::IsChamberDisabledOrDut(sp.layer, eff_geom, dut_chambers_, disabled_chambers_,
                                         exclude_dut_layers_)) {
        continue;
      }
      ev_max_plane_mult =
          std::max<std::uint32_t>(ev_max_plane_mult, std::max<std::uint16_t>(1U, sp.plane_cluster_mult));
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) == 0U &&
          sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
        ++ev_n_2d_anchors;
      }
      per_layer[sp.layer].push_back(&sp);
    }
    if (per_layer.size() < eff_min_layers) {
      continue;
    }

    struct LayerBucket {
      std::int8_t layer{-1};
      double z_mm{0.0};
      std::vector<const SpacePoint*> all{};
      std::vector<const SpacePoint*> full_2d{};
    };
    std::vector<LayerBucket> buckets;
    buckets.reserve(per_layer.size());
    for (auto& kv : per_layer) {
      LayerBucket lb;
      lb.layer = kv.first;
      lb.z_mm = kv.second[0]->z_mm;
      if (kv.second.size() > max_candidates_per_layer_) {
        kv.second.resize(max_candidates_per_layer_);
      }
      lb.all = std::move(kv.second);
      for (const SpacePoint* p : lb.all) {
        if ((p->quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) == 0U &&
            p->cov_xx < 1e4f && p->cov_yy < 1e4f) {
          lb.full_2d.push_back(p);
        }
      }
      buckets.push_back(std::move(lb));
    }
    std::sort(buckets.begin(), buckets.end(), [](const LayerBucket& a, const LayerBucket& b) {
      return a.z_mm > b.z_mm;
    });

    EventOccupancyContext ev_occ{};
    ev_occ.min_layers = eff_min_layers;
    ev_occ.max_plane_mult = ev_max_plane_mult;
    ev_occ.n_2d_anchors = ev_n_2d_anchors;
    bool ev_has_mva_any = false;
    bool ev_has_mva_full = false;

    auto search_subset = [&](const std::vector<std::size_t>& sub,
                             const TrackFitOptions& opts,
                             Track& best_out,
                             TrackWorkingPointDecision& best_dec_out,
                             double& best_rmse_out) -> bool {
      if (sub.size() < 2U) {
        return false;
      }
      bool found = false;
      best_rmse_out = std::numeric_limits<double>::max();
      const std::size_t top_i = sub.front();
      const std::size_t bot_i = sub.back();
      const auto& top_pts = opts.allow_single_missing_plane ? buckets[top_i].all
                                                            : buckets[top_i].full_2d;
      const auto& bot_pts = opts.allow_single_missing_plane ? buckets[bot_i].all
                                                            : buckets[bot_i].full_2d;
      const double pred_gate =
          (max_rmse_mm_ > 0.0) ? std::max(8.0, max_rmse_mm_ * std::sqrt(static_cast<double>(sub.size())) * 2.5)
                               : 50.0;

      // Also build X-only and Y-only per-layer views if anchor layer itself lacks 2D points.
      const bool try_anchor = (!top_pts.empty() && !bot_pts.empty() && !opts.allow_single_missing_plane);
      if (try_anchor && sub.size() >= 3U) {
        std::size_t probes = 0U;
        for (const SpacePoint* pt : buckets[top_i].full_2d) {
          for (const SpacePoint* pb : buckets[bot_i].full_2d) {
            if (++probes > max_combinations_) {
              break;
            }
            const double dz = pb->z_mm - pt->z_mm;
            if (std::fabs(dz) <= 1.0) continue;
            const double kx = (pb->x_mm - pt->x_mm) / dz;
            const double ky = (pb->y_mm - pt->y_mm) / dz;
            const double x0 = pt->x_mm - kx * pt->z_mm;
            const double y0 = pt->y_mm - ky * pt->z_mm;

            std::vector<const SpacePoint*> chosen;
            chosen.reserve(sub.size());
            chosen.push_back(pt);
            bool all_mids = true;
            for (std::size_t si = 1U; si + 1U < sub.size(); ++si) {
              const auto& mid_pts = buckets[sub[si]].full_2d;
              const SpacePoint* best_mid = nullptr;
              double best_d = pred_gate;
              for (const SpacePoint* pm : mid_pts) {
                const double d = std::hypot(pm->x_mm - (x0 + kx * pm->z_mm),
                                            pm->y_mm - (y0 + ky * pm->z_mm));
                if (d <= best_d) {
                  best_d = d;
                  best_mid = pm;
                }
              }
              if (best_mid == nullptr) {
                all_mids = false;
                break;
              }
              chosen.push_back(best_mid);
            }
            if (!all_mids) continue;
            chosen.push_back(pb);

            Track cand{};
            if (FitWeightedTrackFromPoints(chosen, opts, cand)) {
              const auto wdec = wp_eval_.EvaluateCandidate(
                  cand, chosen.data(), chosen.size(), eff_geom, ev_occ);
              if (wdec.passes_tier2) {
                ev_has_mva_any = true;
                if (IsTrackFullPlane(wdec.base_quality_flags)) ev_has_mva_full = true;
              }
              if (!wdec.candidate_accepted) continue;
              cand.quality_flags = wdec.base_quality_flags;
              const double tot = std::hypot(cand.rmse_x_mm, cand.rmse_y_mm);
              if (!found || (wdec.passes_tier1 != best_dec_out.passes_tier1
                                 ? wdec.passes_tier1
                                 : (tot < best_rmse_out))) {
                best_rmse_out = tot;
                best_out = cand;
                best_dec_out = wdec;
                found = true;
              }
            }
          }
          if (probes > max_combinations_) break;
        }
        return found;
      }

      // Independent X(z) and Y(z) plane-decoupled search supporting 5-of-6 (3+2 or 2+3) rescue
      // and arbitrary missing X or Y on anchor layers.
      struct Cand1D {
        double c0{0.0};
        double slope{0.0};
        double rmse{0.0};
        std::vector<const SpacePoint*> pts{};
      };
      auto find_best_1d = [&](bool is_x, std::size_t req_min,
                              std::vector<Cand1D>& out_cands) {
        std::vector<std::vector<const SpacePoint*>> lpts;
        for (std::size_t si : sub) {
          std::vector<const SpacePoint*> pure_1d;
          std::vector<const SpacePoint*> fallback_2d;
          for (const SpacePoint* p : buckets[si].all) {
            if (is_x) {
              if ((p->quality_flags & kSpacePointSingleAxisX) != 0U) {
                pure_1d.push_back(p);
              } else if ((p->quality_flags & kSpacePointSingleAxisY) == 0U && p->cov_xx < 1e4f) {
                fallback_2d.push_back(p);
              }
            } else {
              if ((p->quality_flags & kSpacePointSingleAxisY) != 0U) {
                pure_1d.push_back(p);
              } else if ((p->quality_flags & kSpacePointSingleAxisX) == 0U && p->cov_yy < 1e4f) {
                fallback_2d.push_back(p);
              }
            }
          }
          auto& chosen_vec = !pure_1d.empty() ? pure_1d : fallback_2d;
          if (!chosen_vec.empty()) {
            lpts.push_back(std::move(chosen_vec));
          }
        }
        if (lpts.size() < req_min) {
          return;
        }
        auto coord_1d = [is_x](const SpacePoint* p) noexcept -> double {
          if ((p->quality_flags & kSpacePoint1DProjected) != 0U) {
            const double a = static_cast<double>(p->meas_angle_rad);
            return std::cos(a) * p->x_mm + std::sin(a) * p->y_mm;
          }
          return is_x ? p->x_mm : p->y_mm;
        };
        const auto& a_pts = lpts.front();
        const auto& b_pts = lpts.back();
        const double max_1d = (max_rmse_mm_ > 0.0) ? max_rmse_mm_ : 15.0;
        for (const SpacePoint* pa : a_pts) {
          for (const SpacePoint* pb : b_pts) {
            const double dz = pb->z_mm - pa->z_mm;
            if (std::fabs(dz) <= 1.0) continue;
            const double va = coord_1d(pa);
            const double vb = coord_1d(pb);
            const double slope = (vb - va) / dz;
            const double c0 = va - slope * pa->z_mm;

            std::vector<const SpacePoint*> seq;
            seq.reserve(lpts.size());
            seq.push_back(pa);
            bool ok_mid = true;
            for (std::size_t li = 1U; li + 1U < lpts.size(); ++li) {
              const SpacePoint* best_m = nullptr;
              double best_err = max_1d * 2.5;
              for (const SpacePoint* pm : lpts[li]) {
                const double vm = coord_1d(pm);
                const double err = std::fabs(vm - (c0 + slope * pm->z_mm));
                if (err <= best_err) {
                  best_err = err;
                  best_m = pm;
                }
              }
              if (best_m == nullptr) {
                ok_mid = false;
                break;
              }
              seq.push_back(best_m);
            }
            if (!ok_mid) continue;
            seq.push_back(pb);

            double rss = 0.0;
            for (const SpacePoint* pm : seq) {
              const double vm = coord_1d(pm);
              const double e = vm - (c0 + slope * pm->z_mm);
              rss += e * e;
            }
            const double rmse = std::sqrt(rss / static_cast<double>(seq.size()));
            if (rmse <= max_1d) {
              out_cands.push_back(Cand1D{c0, slope, rmse, std::move(seq)});
            }
          }
        }
        std::sort(out_cands.begin(), out_cands.end(), [](const Cand1D& a, const Cand1D& b) {
          if (a.pts.size() != b.pts.size()) return a.pts.size() > b.pts.size();
          return a.rmse < b.rmse;
        });
        if (out_cands.size() > 8U) {
          out_cands.resize(8U);
        }
      };

      const std::size_t min_x = opts.allow_single_missing_plane && eff_min_layers >= 3U
                                    ? (eff_min_layers - 1U)
                                    : eff_min_layers;
      std::vector<Cand1D> xcands, ycands;
      find_best_1d(true, min_x, xcands);
      find_best_1d(false, min_x, ycands);

      for (const auto& xc : xcands) {
        for (const auto& yc : ycands) {
          std::vector<const SpacePoint*> combined;
          combined.reserve(buckets.size() + 2U);
          for (std::size_t si : sub) {
            const std::int8_t lid = buckets[si].layer;
            const SpacePoint* px = nullptr;
            const SpacePoint* py = nullptr;
            for (const SpacePoint* p : xc.pts) {
              if (p->layer == lid) {
                px = p;
                break;
              }
            }
            for (const SpacePoint* p : yc.pts) {
              if (p->layer == lid) {
                py = p;
                break;
              }
            }
            if (px != nullptr && py != nullptr) {
              if (px == py) {
                combined.push_back(px);
              } else {
                const SpacePoint* matched_2d = nullptr;
                for (const SpacePoint* p2 : buckets[si].full_2d) {
                  if (p2->x_cluster.valid() && p2->y_cluster.valid() &&
                      px->x_cluster.valid() && py->y_cluster.valid() &&
                      p2->x_cluster.index == px->x_cluster.index &&
                      p2->y_cluster.index == py->y_cluster.index) {
                    matched_2d = p2;
                    break;
                  }
                }
                if (matched_2d != nullptr) {
                  combined.push_back(matched_2d);
                } else {
                  combined.push_back(px);
                  combined.push_back(py);
                }
              }
            } else if (px != nullptr) {
              combined.push_back(px);
            } else if (py != nullptr) {
              combined.push_back(py);
            }
          }
          Track cand{};
          if (FitWeightedTrackFromPoints(combined, opts, cand)) {
            const auto wdec = wp_eval_.EvaluateCandidate(
                cand, combined.data(), combined.size(), eff_geom, ev_occ);
            if (wdec.passes_tier2) {
              ev_has_mva_any = true;
              if (IsTrackFullPlane(wdec.base_quality_flags)) ev_has_mva_full = true;
            }
            if (!wdec.candidate_accepted) {
              continue;
            }
            cand.quality_flags = wdec.base_quality_flags;
            const double tot = std::hypot(cand.rmse_x_mm, cand.rmse_y_mm);
            if (!found || (wdec.passes_tier1 != best_dec_out.passes_tier1
                               ? wdec.passes_tier1
                               : (tot < best_rmse_out))) {
              best_rmse_out = tot;
              best_out = cand;
              best_dec_out = wdec;
              found = true;
            }
          }
        }
      }
      return found;
    };

    bool found_best = false;
    Track best_track{};
    TrackWorkingPointDecision best_dec{};
    double best_rmse = std::numeric_limits<double>::max();

    std::vector<std::size_t> all_idx(buckets.size());
    for (std::size_t i = 0U; i < buckets.size(); ++i) {
      all_idx[i] = i;
    }
    found_best = search_subset(all_idx, full_opts, best_track, best_dec, best_rmse);

    // Fallback 1: (N-1)-layer full-2D subset when N > eff_min_layers.
    if (!found_best && buckets.size() > eff_min_layers) {
      for (std::size_t drop = 0U; drop < buckets.size(); ++drop) {
        std::vector<std::size_t> sub_idx;
        sub_idx.reserve(buckets.size() - 1U);
        for (std::size_t i = 0U; i < buckets.size(); ++i) {
          if (i != drop) sub_idx.push_back(i);
        }
        Track sub_tr{};
        TrackWorkingPointDecision sub_dec{};
        double sub_rmse = 0.0;
        if (search_subset(sub_idx, full_opts, sub_tr, sub_dec, sub_rmse)) {
          if (!found_best || sub_rmse < best_rmse) {
            found_best = true;
            best_rmse = sub_rmse;
            best_track = sub_tr;
            best_dec = sub_dec;
          }
        }
      }
    }

    // Fallback 2: 5-of-6 single-missing-plane rescue across all layers.
    if (!found_best && allow_single_missing_plane_ && eff_min_layers >= 3U) {
      found_best = search_subset(all_idx, rescue_opts, best_track, best_dec, best_rmse);
    }

    if (ev_has_mva_any) {
      ++batch_mva_total;
      if (ev_has_mva_full) ++batch_mva_full;
    }

    if (found_best) {
      if (events != nullptr && ev_i < events->size()) {
        best_track.t0_ns = (*events)[ev_i].t0_ns;
      }
      staged_tracks.push_back(StagedLinearTrack{best_track, best_dec});
    }
  }

  const bool regime_guard_ok =
      wp_eval_.UpdateAndCheckRegimeGuard(batch_mva_full, batch_mva_total);
  for (auto& st : staged_tracks) {
    if (!wp_eval_.FinalizeTrack(st.track, st.dec, regime_guard_ok)) continue;
    st.track.exposure_epoch_idx = frame.exposure_epoch_idx();
    tracks_out.push_back(st.track);
    if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
      ctx.metrics->ObservePhysics("track_theta_deg", st.track.theta_deg, 0.0, 90.0, 45U);
    }
  }
  return true;
}

void RegisterLinearTrackFitterStage() {
  StageRegistry::Instance().RegisterType<LinearTrackFitter>();
  StageRegistry::Instance().Register("Coupled3dLinearTrackFitter",
                                     []() { return std::make_unique<LinearTrackFitter>(); });
}

}  // namespace muon::recon
