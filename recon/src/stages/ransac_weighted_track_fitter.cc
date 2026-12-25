#include "stages/ransac_weighted_track_fitter.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <utility>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor RansacWeightedTrackFitter::Describe() const {
  return {
      "RansacWeightedTrackFitter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "RANSAC outlier rejection + coupled 4x4 covariance-weighted 3D WLS track fitter",
      {
          {"events", "events", EventHeader::kTypeName, false, false},
          {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, false},
          {"tracks", "tracks", Track::kTypeName, true, true},
      },
  };
}

bool RansacWeightedTrackFitter::Configure(const StageConfig& cfg,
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
  max_iterations_ = static_cast<std::size_t>(
      std::max<std::int64_t>(16, cfg.params.GetInt("max_iterations", 256)));
  inlier_threshold_mm_ = cfg.params.GetDouble("inlier_threshold_mm", 5.0);
  max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.tuning.max_track_rmse_mm);
  mcs_momentum_prior_gev_ =
      cfg.params.GetDouble("mcs_momentum_prior_gev", conds.tuning.mcs_momentum_prior_gev);
  const double default_fid = detail::MaxChamberHalfApertureMm(init_geom.get());
  fiducial_half_width_mm_ = cfg.params.GetDouble("fiducial_half_width_mm", default_fid);
  allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
  exclude_dut_layers_ = cfg.params.GetBool("exclude_dut_layers", true);
  seed_ = static_cast<std::uint64_t>(cfg.params.GetInt("seed", 12345));

  if (!wp_eval_.ConfigureFromStage(cfg, conds, error_out)) {
    error_out = "RansacWeightedTrackFitter " + error_out;
    return false;
  }
  return sp_slot_ != kInvalidSlotId && tracks_slot_ != kInvalidSlotId;
}

bool RansacWeightedTrackFitter::Process(BatchFrame& frame,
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

  TrackFitOptions fit_opts{};
  fit_opts.min_layers_x = eff_min_layers;
  fit_opts.min_layers_y = eff_min_layers;
  fit_opts.allow_single_missing_plane = allow_single_missing_plane_;
  fit_opts.max_rmse_mm = max_rmse_mm_;
  fit_opts.fiducial_half_width_mm = eff_fid;
  fit_opts.frame_id = kTrackFrameDetector;
  fit_opts.geometry = eff_geom;
  fit_opts.mcs_momentum_prior_gev = mcs_momentum_prior_gev_;

  auto& sc = tls_scratch_.local();
  auto& pre_pts = sc.pre_pts;
  auto& anchors = sc.anchors;
  auto& pairs = sc.pairs;
  auto& consensus = sc.consensus;
  auto& fallback_selections = sc.fallback_selections;
  auto& seen_consensus = sc.seen_consensus;
  auto& seen_pool = sc.seen_pool;
  auto& staged_tracks = sc.staged_tracks;
  staged_tracks.clear();
  std::uint64_t batch_mva_full = 0U;
  std::uint64_t batch_mva_total = 0U;

  auto popcnt64 = [](std::uint64_t mask) noexcept -> std::size_t {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<std::size_t>(__builtin_popcountll(mask));
#else
    std::size_t c = 0U;
    while (mask != 0ULL) {
      c += static_cast<std::size_t>(mask & 1ULL);
      mask >>= 1U;
    }
    return c;
#endif
  };

  constexpr double kHalfPi = 0.5 * kPi;
  const double thresh = inlier_threshold_mm_;
  const double thresh_sq = thresh * thresh;
  std::array<LayerSelection, 16> planar_sels{};
  std::array<std::uint8_t, 16> planar_order{};

  const std::size_t n_ev = sp_tbl.EventCount();
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto sp_slice = sp_tbl.event_slice(ev_i);
    if (sp_slice.size < 2U) {
      continue;
    }

    pre_pts.clear();
    anchors.clear();
    pre_pts.reserve(sp_slice.size);
    anchors.reserve(sp_slice.size);
    bool all_fast_planar = true;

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
      const bool single_x = (sp.quality_flags & kSpacePointSingleAxisX) != 0U;
      const bool single_y = (sp.quality_flags & kSpacePointSingleAxisY) != 0U;
      const bool proj_1d = (sp.quality_flags & kSpacePoint1DProjected) != 0U;
      const bool is_tpc = (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kTpcPad));

      PrecomputedPt pt{};
      pt.ptr = &sp;
      pt.x = sp.x_mm;
      pt.y = sp.y_mm;
      pt.z = sp.z_mm;

      if (is_tpc) {
        const std::int64_t raw = static_cast<std::int64_t>(std::llround(sp.z_mm / 4.0));
        const int z_bucket = static_cast<int>(raw);
        pt.sel_key = (static_cast<int>(sp.layer) << 16) ^ (z_bucket & 0xFFFF);
        const std::uint64_t bucket = static_cast<std::uint64_t>((raw % 48LL + 48LL) % 48LL);
        pt.layer_bit = 1ULL << (16U + static_cast<unsigned>(bucket));
        pt.planar_layer = -1;
        all_fast_planar = false;
      } else {
        pt.sel_key = static_cast<int>(sp.layer) << 16;
        if (sp.layer >= 0 && sp.layer < 16) {
          pt.layer_bit = 1ULL << static_cast<unsigned>(sp.layer);
          pt.planar_layer = sp.layer;
        } else {
          pt.layer_bit = 1ULL << 63U;
          pt.planar_layer = -1;
          all_fast_planar = false;
        }
      }

      if (!proj_1d && !single_x && !single_y && sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
        pt.is_1d = false;
        pt.has_x = true;
        pt.has_y = true;
      } else if (proj_1d) {
        pt.is_1d = true;
        const double alpha = static_cast<double>(sp.meas_angle_rad);
        pt.ca = std::cos(alpha);
        pt.sa = std::sin(alpha);
        pt.has_x = (std::fabs(pt.ca) >= 0.5);
        pt.has_y = (std::fabs(pt.sa) >= 0.5);
      } else if (single_x || (sp.cov_xx < 1e4f && sp.cov_yy >= 1e4f)) {
        pt.is_1d = true;
        pt.ca = 1.0;
        pt.sa = 0.0;
        pt.has_x = true;
        pt.has_y = false;
      } else if (single_y || (sp.cov_yy < 1e4f && sp.cov_xx >= 1e4f)) {
        pt.is_1d = true;
        pt.ca = 0.0;
        pt.sa = 1.0;
        pt.has_x = false;
        pt.has_y = true;
      } else {
        pt.is_1d = false;
        pt.has_x = (sp.cov_xx < 1e4f);
        pt.has_y = (sp.cov_yy < 1e4f);
      }

      if (!single_x && !single_y && sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
        pt.kind = 0U;
        anchors.push_back(&sp);
        ++ev_n_2d_anchors;
      } else if (single_x || (sp.cov_xx < 1e4f && sp.cov_yy >= 1e4f)) {
        pt.kind = 1U;
      } else if (single_y || (sp.cov_yy < 1e4f && sp.cov_xx >= 1e4f)) {
        pt.kind = 2U;
      } else {
        pt.kind = 3U;
      }
      pre_pts.push_back(pt);
    }
    if (anchors.size() < 2U) {
      anchors.clear();
      for (const auto& pt : pre_pts) {
        anchors.push_back(pt.ptr);
      }
    }

    pairs.clear();
    for (std::size_t i = 0U; i < anchors.size(); ++i) {
      for (std::size_t j = i + 1U; j < anchors.size(); ++j) {
        if (anchors[i]->layer != anchors[j]->layer &&
            std::fabs(anchors[i]->z_mm - anchors[j]->z_mm) > 1.0) {
          pairs.emplace_back(anchors[i], anchors[j]);
        }
      }
    }

    // Prioritize longest Z lever arm, then highest combined anchor charge, so high-multiplicity
    // events never drop genuine cosmic muon pairs when truncated to max_iterations_.
    if (pairs.size() > max_iterations_) {
      std::mt19937_64 rng(seed_ ^ sp_slice[0].event_key);
      std::shuffle(pairs.begin(), pairs.end(), rng);
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) noexcept {
      const double dza = std::fabs(a.first->z_mm - a.second->z_mm);
      const double dzb = std::fabs(b.first->z_mm - b.second->z_mm);
      if (std::fabs(dza - dzb) > 1.0) {
        return dza > dzb;
      }
      const float qa = a.first->charge_fc + a.second->charge_fc;
      const float qb = b.first->charge_fc + b.second->charge_fc;
      return qa > qb;
    });
    if (pairs.size() > max_iterations_) {
      pairs.resize(max_iterations_);
    }

    EventOccupancyContext ev_occ{};
    ev_occ.min_layers = eff_min_layers;
    ev_occ.max_plane_mult = ev_max_plane_mult;
    ev_occ.n_2d_anchors = ev_n_2d_anchors;

    bool found_best = false;
    Track best_track{};
    TrackWorkingPointDecision best_dec{};
    std::size_t best_planes = 0U;
    std::size_t best_inliers = 0U;
    double best_score = std::numeric_limits<double>::max();
    bool ev_has_mva_any = false;
    bool ev_has_mva_full = false;
    seen_consensus.clear();
    seen_pool.clear();

    auto evaluate_hypothesis = [&](double x0, double kx, double y0, double ky) {
      std::uint16_t active_mask = 0U;
      std::size_t n_sels = 0U;
      if (!all_fast_planar) {
        fallback_selections.clear();
      }

      auto get_sel = [&](const PrecomputedPt& pt) noexcept -> LayerSelection& {
        if (all_fast_planar) {
          const auto l = static_cast<std::uint8_t>(pt.planar_layer);
          const auto bit = static_cast<std::uint16_t>(1U << l);
          if ((active_mask & bit) == 0U) {
            active_mask |= bit;
            planar_order[n_sels++] = l;
            planar_sels[l] = LayerSelection{pt.sel_key};
          }
          return planar_sels[l];
        }
        for (auto& s : fallback_selections) {
          if (s.key == pt.sel_key) return s;
        }
        fallback_selections.push_back(LayerSelection{pt.sel_key});
        return fallback_selections.back();
      };

      for (const auto& pt : pre_pts) {
        if (pt.kind == 3U) {
          continue;
        }
        const double dx = pt.x - (x0 + kx * pt.z);
        const double dy = pt.y - (y0 + ky * pt.z);
        if (!pt.is_1d) {
          if (std::fabs(dx) > thresh || std::fabs(dy) > thresh) {
            continue;
          }
          const double err_sq = dx * dx + dy * dy;
          if (err_sq > thresh_sq) {
            continue;
          }
          auto& sel = get_sel(pt);
          if (pt.kind == 0U) {
            if (err_sq < sel.err_2d_sq) {
              sel.err_2d_sq = err_sq;
              sel.best_2d = &pt;
            }
          } else {
            const double err = std::sqrt(err_sq);
            if (pt.kind == 1U) {
              if (err < sel.err_1dx) {
                sel.err_1dx = err;
                sel.best_1dx = &pt;
              }
            } else {
              if (err < sel.err_1dy) {
                sel.err_1dy = err;
                sel.best_1dy = &pt;
              }
            }
          }
        } else {
          const double err = std::fabs(pt.ca * dx + pt.sa * dy);
          if (err > thresh) {
            continue;
          }
          auto& sel = get_sel(pt);
          if (pt.kind == 0U) {
            const double err_sq = err * err;
            if (err_sq < sel.err_2d_sq) {
              sel.err_2d_sq = err_sq;
              sel.best_2d = &pt;
            }
          } else if (pt.kind == 1U) {
            if (err < sel.err_1dx) {
              sel.err_1dx = err;
              sel.best_1dx = &pt;
            }
          } else {
            if (err < sel.err_1dy) {
              sel.err_1dy = err;
              sel.best_1dy = &pt;
            }
          }
        }
      }

      if (!all_fast_planar) {
        n_sels = fallback_selections.size();
      }
      if (n_sels == 0U) {
        return;
      }

      // Enforce 1-measurement-per-(layer, axis) uniqueness: prefer full 2D SpacePoint on a layer
      // when in-road; otherwise fall back to non-overlapping 1D X / 1D Y measurements (MED-13).
      consensus.clear();
      std::uint64_t cand_x_mask = 0ULL;
      std::uint64_t cand_y_mask = 0ULL;
      auto emit_sel = [&](const LayerSelection& sel) noexcept {
        if (sel.best_2d != nullptr) {
          consensus.push_back(sel.best_2d->ptr);
          if (sel.best_2d->has_x) cand_x_mask |= sel.best_2d->layer_bit;
          if (sel.best_2d->has_y) cand_y_mask |= sel.best_2d->layer_bit;
        } else {
          if (sel.best_1dx != nullptr) {
            consensus.push_back(sel.best_1dx->ptr);
            if (sel.best_1dx->has_x) cand_x_mask |= sel.best_1dx->layer_bit;
            if (sel.best_1dx->has_y) cand_y_mask |= sel.best_1dx->layer_bit;
          }
          if (sel.best_1dy != nullptr) {
            consensus.push_back(sel.best_1dy->ptr);
            if (sel.best_1dy->has_x) cand_x_mask |= sel.best_1dy->layer_bit;
            if (sel.best_1dy->has_y) cand_y_mask |= sel.best_1dy->layer_bit;
          }
        }
      };
      if (all_fast_planar) {
        for (std::size_t si = 0U; si < n_sels; ++si) {
          emit_sel(planar_sels[planar_order[si]]);
        }
      } else {
        for (const auto& sel : fallback_selections) {
          emit_sel(sel);
        }
      }
      if (consensus.size() < 2U) {
        return;
      }

      // Gate 1: exact layer requirement & dominance pruning before 2-pass 4x4 WLS.
      const std::size_t cand_nx = popcnt64(cand_x_mask);
      const std::size_t cand_ny = popcnt64(cand_y_mask);
      const bool full_ok = (cand_nx >= eff_min_layers && cand_ny >= eff_min_layers);
      const bool miss_ok =
          allow_single_missing_plane_ && eff_min_layers >= 3U &&
          ((cand_nx >= eff_min_layers && cand_ny + 1U >= eff_min_layers) ||
           (cand_ny >= eff_min_layers && cand_nx + 1U >= eff_min_layers));
      if (!full_ok && !miss_ok) {
        return;
      }
      const std::size_t cand_planes = cand_nx + cand_ny;
      if (found_best) {
        if (cand_planes < best_planes ||
            (cand_planes == best_planes && best_dec.passes_tier1 && n_sels < best_inliers)) {
          return;
        }
      }

      // Gate 2: exact consensus pointer-tuple deduplication across anchor pairs.
      std::uint64_t h = 14695981039346656037ULL;
      for (const SpacePoint* cp : consensus) {
        h ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(cp));
        h *= 1099511628211ULL;
      }
      for (const auto& entry : seen_consensus) {
        if (entry.hash == h && entry.len == consensus.size()) {
          bool same = true;
          for (std::size_t k = 0U; k < entry.len; ++k) {
            if (seen_pool[entry.offset + k] != consensus[k]) {
              same = false;
              break;
            }
          }
          if (same) {
            return;
          }
        }
      }
      const std::size_t pool_off = seen_pool.size();
      seen_pool.insert(seen_pool.end(), consensus.begin(), consensus.end());
      seen_consensus.push_back(SeenConsensus{h, pool_off, consensus.size()});

      Track refit{};
      if (!FitCoupled3dTrackFromPoints(consensus, fit_opts, refit)) {
        return;
      }
      const auto wdec = wp_eval_.EvaluateCandidate(
          refit, consensus.data(), consensus.size(), eff_geom, ev_occ);
      if (wdec.passes_tier2) {
        ev_has_mva_any = true;
        if (IsTrackFullPlane(wdec.base_quality_flags)) {
          ev_has_mva_full = true;
        }
      }
      if (!wdec.candidate_accepted) {
        return;
      }
      refit.quality_flags = wdec.base_quality_flags;
      const std::size_t n_planes =
          static_cast<std::size_t>(refit.n_layers_x) + static_cast<std::size_t>(refit.n_layers_y);
      const double rmse_tot = std::hypot(refit.rmse_x_mm, refit.rmse_y_mm);
      // Prefer more planes (6-of-6 > 5-of-6), then Tier-1 tight acceptance (preserves exact
      // analytic_baseline parity inside dual/guarded working points), then clean event occupancy,
      // then more layer selections, then smaller RMSE.
      bool better = !found_best;
      if (!better) {
        if (n_planes != best_planes) {
          better = (n_planes > best_planes);
        } else if (wdec.passes_tier1 != best_dec.passes_tier1) {
          better = wdec.passes_tier1;
        } else if (wdec.passes_event_occupancy != best_dec.passes_event_occupancy) {
          better = wdec.passes_event_occupancy;
        } else if (n_sels != best_inliers) {
          better = (n_sels > best_inliers);
        } else {
          better = (rmse_tot < best_score);
        }
      }
      if (better) {
        found_best = true;
        best_planes = n_planes;
        best_inliers = n_sels;
        best_score = rmse_tot;
        best_track = refit;
        best_dec = wdec;
      }
    };
    (void)kHalfPi;

    for (const auto& [pa, pb] : pairs) {
      const double dz = pb->z_mm - pa->z_mm;
      if (std::fabs(dz) <= 1e-6) continue;
      const double kx = (pb->x_mm - pa->x_mm) / dz;
      const double ky = (pb->y_mm - pa->y_mm) / dz;
      const double x0 = pa->x_mm - kx * pa->z_mm;
      const double y0 = pa->y_mm - ky * pa->z_mm;
      evaluate_hypothesis(x0, kx, y0, ky);
    }

    if (ev_has_mva_any) {
      ++batch_mva_total;
      if (ev_has_mva_full) {
        ++batch_mva_full;
      }
    }

    if (found_best) {
      if (events != nullptr && ev_i < events->size()) {
        best_track.t0_ns = (*events)[ev_i].t0_ns;
      }
      staged_tracks.push_back(StagedTrack{best_track, best_dec});
    }
  }

  const bool regime_guard_ok =
      wp_eval_.UpdateAndCheckRegimeGuard(batch_mva_full, batch_mva_total);
  for (auto& st : staged_tracks) {
    if (!wp_eval_.FinalizeTrack(st.track, st.dec, regime_guard_ok)) {
      continue;
    }
    st.track.exposure_epoch_idx = frame.exposure_epoch_idx();
    tracks_out.push_back(st.track);
    if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
      ctx.metrics->ObservePhysics("track_theta_deg", st.track.theta_deg, 0.0, 90.0, 45U);
    }
  }
  if (ctx.metrics != nullptr && ctx.metrics->mode() != MetricsMode::kOff &&
      wp_eval_.evaluates_mva()) {
    ctx.metrics->SetCustomGauge("mva_open_loop_six_plane_fraction",
                                wp_eval_.LastOpenLoopSixPlaneFraction());
    ctx.metrics->SetCustomGauge("mva_stability_guard_tripped",
                                wp_eval_.IsGuardTripped() ? 1.0 : 0.0);
  }
  return true;
}

void RegisterRansacWeightedTrackFitterStage() {
  StageRegistry::Instance().RegisterType<RansacWeightedTrackFitter>();
  StageRegistry::Instance().Register(
      "Coupled3dRansacTrackFitter",
      []() { return std::make_unique<RansacWeightedTrackFitter>(); });
}

}  // namespace muon::recon
