#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <unordered_set>
#include <utility>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"
#include "muon/recon/track_quality_scorer.hh"

namespace muon::plugin::track_fit_2d {
namespace {

using namespace muon::edm;
using namespace muon::pipeline;
using namespace muon::recon;

const muon::conditions::v3::PlanarEffectiveGeometry* ResolveEffGeom(
    const BatchFrame& frame,
    const StageExecContext& ctx) noexcept {
  const muon::conditions::v3::ConditionsSlice* slice = nullptr;
  if (const auto& op = frame.conditions_slice_opaque()) {
    slice = static_cast<const muon::conditions::v3::ConditionsSlice*>(op.get());
  } else if (ctx.slice != nullptr) {
    slice = ctx.slice;
  } else if (ctx.conditions != nullptr && ctx.conditions->initial_slice) {
    slice = ctx.conditions->initial_slice.get();
  }
  return slice ? slice->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>().get() : nullptr;
}

double MaxHalfApertureMm(const muon::conditions::v3::PlanarEffectiveGeometry* geom) noexcept {
  if (geom == nullptr || geom->chambers.empty()) {
    return 215.0;
  }
  double max_dim = 0.0;
  for (const auto& ch : geom->chambers) {
    const auto& r = ch.apertures.readout;
    max_dim = std::max({max_dim, r.max_x_mm - r.min_x_mm, r.max_y_mm - r.min_y_mm});
  }
  return (max_dim > 0.0) ? (0.5 * max_dim + 15.0) : 215.0;
}

bool IsExcludedChamber(std::int32_t cid,
                       const muon::conditions::v3::PlanarEffectiveGeometry* geom,
                       const std::unordered_set<std::int32_t>& dut_chambers,
                       const std::unordered_set<std::int32_t>& disabled_chambers,
                       bool exclude_dut) noexcept {
  if (disabled_chambers.count(cid) > 0U) return true;
  if (exclude_dut && dut_chambers.count(cid) > 0U) return true;
  if (geom != nullptr) {
    if (const auto* ec = geom->FindChamber(cid); ec != nullptr && !ec->enabled) {
      return true;
    }
  }
  return false;
}

// Standalone 2D decoupled (offset-only alignment, independent XZ and YZ projections) WLS fitter.
// Selectable via `[pipeline] plugins = ["libmuon_track_fit_2d_plugin.so"]` without modifying
// the default coupled 3D pipeline.
class Decoupled2dLinearTrackFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "Decoupled2dLinearTrackFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Plugin 2D decoupled (offset-only alignment, independent XZ & YZ) WLS track fitter",
        {
            {"events", "events", EventHeader::kTypeName, false, false},
            {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, false},
            {"tracks", "tracks", Track::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, false, error_out);
    sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
    tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
    min_layers_ = static_cast<std::size_t>(
        std::max<std::int64_t>(2, cfg.params.GetInt("min_layers", 3)));
    max_candidates_per_layer_ = static_cast<std::size_t>(
        std::max<std::int64_t>(1, cfg.params.GetInt("max_candidates_per_layer", 64)));
    max_combinations_ = static_cast<std::size_t>(
        std::max<std::int64_t>(64, cfg.params.GetInt("max_combinations", 16384)));
    allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
    exclude_dut_layers_ = cfg.params.GetBool("exclude_dut_layers", true);
    max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.tuning.max_track_rmse_mm);
    mcs_momentum_prior_gev_ =
        cfg.params.GetDouble("mcs_momentum_prior_gev", conds.tuning.mcs_momentum_prior_gev);
    has_explicit_fiducial_ = cfg.params.Has("fiducial_half_width_mm");
    const auto* init_geom = conds.initial_slice
                                ? conds.initial_slice
                                      ->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>()
                                      .get()
                                : nullptr;
    fiducial_half_width_mm_ =
        cfg.params.GetDouble("fiducial_half_width_mm", MaxHalfApertureMm(init_geom));
    dut_chambers_.clear();
    for (std::int32_t c : conds.tuning.dut_chambers) dut_chambers_.insert(c);
    disabled_chambers_.clear();
    for (std::int32_t c : conds.tuning.disabled_chambers) disabled_chambers_.insert(c);
    if (!wp_eval_.ConfigureFromStage(cfg, conds, error_out)) {
      error_out = "Decoupled2dLinearTrackFitter " + error_out;
      return false;
    }
    return sp_slot_ != kInvalidSlotId && tracks_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame,
               StageExecContext& ctx,
               std::string& /*error_out*/) override {
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    auto& tracks_out = frame.MutableColumn<Track>(tracks_slot_);
    tracks_out.clear_keep_capacity();

    const FlatTable<EventHeader>* events =
        (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_))
            ? &frame.ConstColumn<EventHeader>(events_slot_)
            : nullptr;

    const auto* eff_geom = ResolveEffGeom(frame, ctx);
    TrackFitOptions full_opts{};
    full_opts.min_layers_x = min_layers_;
    full_opts.min_layers_y = min_layers_;
    full_opts.allow_single_missing_plane = false;
    full_opts.max_rmse_mm = max_rmse_mm_;
    full_opts.fiducial_half_width_mm =
        (!has_explicit_fiducial_ && eff_geom != nullptr) ? MaxHalfApertureMm(eff_geom)
                                                         : fiducial_half_width_mm_;
    full_opts.geometry = eff_geom;
    full_opts.mcs_momentum_prior_gev = mcs_momentum_prior_gev_;
    full_opts.frame_id = kTrackFrameDetector;

    TrackFitOptions rescue_opts = full_opts;
    rescue_opts.allow_single_missing_plane = allow_single_missing_plane_;

    struct Staged2d {
      Track tr{};
      TrackWorkingPointDecision dec{};
    };
    std::vector<Staged2d> staged_tracks;
    std::uint64_t batch_mva_full = 0U;
    std::uint64_t batch_mva_total = 0U;

    const std::size_t n_ev = sp_tbl.EventCount();
    for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
      const auto slice = sp_tbl.event_slice(ev_i);
      if (slice.empty()) continue;

      std::map<std::int8_t, std::vector<const SpacePoint*>> per_layer;
      std::uint32_t ev_max_plane_mult = 1U;
      std::size_t ev_n_2d_anchors = 0U;
      for (const auto& sp : slice) {
        if (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip) &&
            IsExcludedChamber(sp.layer, eff_geom, dut_chambers_, disabled_chambers_,
                              exclude_dut_layers_)) {
          continue;
        }
        ev_max_plane_mult = std::max<std::uint32_t>(
            ev_max_plane_mult, std::max<std::uint16_t>(1U, sp.plane_cluster_mult));
        if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) == 0U &&
            sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
          ++ev_n_2d_anchors;
        }
        per_layer[sp.layer].push_back(&sp);
      }
      if (per_layer.size() < min_layers_) continue;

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
      std::sort(buckets.begin(), buckets.end(),
                [](const LayerBucket& a, const LayerBucket& b) { return a.z_mm > b.z_mm; });

      EventOccupancyContext ev_occ{min_layers_, ev_max_plane_mult, ev_n_2d_anchors};
      bool ev_has_mva_any = false;
      bool ev_has_mva_full = false;

      auto fit_independent_views = [&](const TrackFitOptions& opts,
                                       Track& best_out,
                                       TrackWorkingPointDecision& best_dec_out,
                                       double& best_rmse_out) -> bool {
        struct Cand1D {
          double rmse{0.0};
          std::vector<const SpacePoint*> pts{};
        };
        auto find_1d = [&](bool is_x, std::size_t req_min, std::vector<Cand1D>& out_cands) {
          std::vector<std::vector<const SpacePoint*>> lpts;
          for (const auto& lb : buckets) {
            std::vector<const SpacePoint*> pure_1d;
            std::vector<const SpacePoint*> fb_2d;
            for (const SpacePoint* p : lb.all) {
              if (is_x) {
                if ((p->quality_flags & kSpacePointSingleAxisX) != 0U) pure_1d.push_back(p);
                else if ((p->quality_flags & kSpacePointSingleAxisY) == 0U && p->cov_xx < 1e4f)
                  fb_2d.push_back(p);
              } else {
                if ((p->quality_flags & kSpacePointSingleAxisY) != 0U) pure_1d.push_back(p);
                else if ((p->quality_flags & kSpacePointSingleAxisX) == 0U && p->cov_yy < 1e4f)
                  fb_2d.push_back(p);
              }
            }
            auto& v = (opts.allow_single_missing_plane && !pure_1d.empty()) ? pure_1d : fb_2d;
            if (!v.empty()) {
              lpts.push_back(std::move(v));
            } else if (!pure_1d.empty()) {
              lpts.push_back(std::move(pure_1d));
            }
          }
          if (lpts.size() < req_min) return;
          const double max_1d = (max_rmse_mm_ > 0.0) ? max_rmse_mm_ : 15.0;
          std::size_t probes = 0U;
          for (const SpacePoint* pa : lpts.front()) {
            for (const SpacePoint* pb : lpts.back()) {
              if (++probes > max_combinations_) break;
              const double dz = pb->z_mm - pa->z_mm;
              if (std::fabs(dz) <= 1.0) continue;
              const double va = is_x ? pa->x_mm : pa->y_mm;
              const double vb = is_x ? pb->x_mm : pb->y_mm;
              const double slope = (vb - va) / dz;
              const double c0 = va - slope * pa->z_mm;
              std::vector<const SpacePoint*> seq;
              seq.reserve(lpts.size());
              seq.push_back(pa);
              bool ok_mid = true;
              for (std::size_t li = 1U; li + 1U < lpts.size(); ++li) {
                const SpacePoint* best_m = nullptr;
                double best_e = max_1d * 2.5;
                for (const SpacePoint* pm : lpts[li]) {
                  const double vm = is_x ? pm->x_mm : pm->y_mm;
                  const double e = std::fabs(vm - (c0 + slope * pm->z_mm));
                  if (e <= best_e) {
                    best_e = e;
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
                const double vm = is_x ? pm->x_mm : pm->y_mm;
                const double e = vm - (c0 + slope * pm->z_mm);
                rss += e * e;
              }
              const double rmse = std::sqrt(rss / static_cast<double>(seq.size()));
              if (rmse <= max_1d) {
                out_cands.push_back(Cand1D{rmse, std::move(seq)});
              }
            }
            if (probes > max_combinations_) break;
          }
          std::sort(out_cands.begin(), out_cands.end(), [](const Cand1D& a, const Cand1D& b) {
            if (a.pts.size() != b.pts.size()) return a.pts.size() > b.pts.size();
            return a.rmse < b.rmse;
          });
          if (out_cands.size() > 8U) out_cands.resize(8U);
        };

        const std::size_t req_min =
            (opts.allow_single_missing_plane && min_layers_ >= 3U) ? (min_layers_ - 1U) : min_layers_;
        std::vector<Cand1D> xcands, ycands;
        find_1d(true, req_min, xcands);
        find_1d(false, req_min, ycands);

        bool found = false;
        best_rmse_out = std::numeric_limits<double>::max();
        for (const auto& xc : xcands) {
          for (const auto& yc : ycands) {
            std::vector<const SpacePoint*> combined;
            combined.reserve(buckets.size() + 2U);
            for (const auto& lb : buckets) {
              const SpacePoint* px = nullptr;
              const SpacePoint* py = nullptr;
              for (const SpacePoint* p : xc.pts) {
                if (p->layer == lb.layer) {
                  px = p;
                  break;
                }
              }
              for (const SpacePoint* p : yc.pts) {
                if (p->layer == lb.layer) {
                  py = p;
                  break;
                }
              }
              if (px != nullptr && py != nullptr) {
                if (px == py) {
                  combined.push_back(px);
                } else {
                  const SpacePoint* matched_2d = nullptr;
                  for (const SpacePoint* p2 : lb.full_2d) {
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
            if (FitDecoupled2dTrackFromPoints(combined, opts, cand)) {
              const auto wdec = wp_eval_.EvaluateCandidate(
                  cand, combined.data(), combined.size(), eff_geom, ev_occ);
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
                found = true;
                best_rmse_out = tot;
                best_out = cand;
                best_dec_out = wdec;
              }
            }
          }
        }
        return found;
      };

      Track best_tr{};
      TrackWorkingPointDecision best_dec{};
      double best_rmse = 0.0;
      bool ok = fit_independent_views(full_opts, best_tr, best_dec, best_rmse);
      if (!ok && allow_single_missing_plane_ && min_layers_ >= 3U) {
        ok = fit_independent_views(rescue_opts, best_tr, best_dec, best_rmse);
      }
      if (ev_has_mva_any) {
        ++batch_mva_total;
        if (ev_has_mva_full) ++batch_mva_full;
      }
      if (ok) {
        if (events != nullptr && ev_i < events->size()) {
          best_tr.t0_ns = (*events)[ev_i].t0_ns;
        }
        staged_tracks.push_back(Staged2d{best_tr, best_dec});
      }
    }
    const bool regime_guard_ok =
        wp_eval_.UpdateAndCheckRegimeGuard(batch_mva_full, batch_mva_total);
    for (auto& st : staged_tracks) {
      if (!wp_eval_.FinalizeTrack(st.tr, st.dec, regime_guard_ok)) continue;
      st.tr.exposure_epoch_idx = frame.exposure_epoch_idx();
      tracks_out.push_back(st.tr);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("track_theta_deg", st.tr.theta_deg, 0.0, 90.0, 45U);
      }
    }
    return true;
  }

 private:
  SlotId events_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
  std::size_t min_layers_{3U};
  std::size_t max_candidates_per_layer_{64U};
  std::size_t max_combinations_{16384U};
  bool allow_single_missing_plane_{true};
  double max_rmse_mm_{10.0};
  double fiducial_half_width_mm_{215.0};
  std::unordered_set<std::int32_t> dut_chambers_{};
  std::unordered_set<std::int32_t> disabled_chambers_{};
  bool has_explicit_fiducial_{false};
  double mcs_momentum_prior_gev_{3.0};
  TrackWorkingPointEvaluator wp_eval_{};
  bool exclude_dut_layers_{true};
};

// Standalone 2D decoupled RANSAC + WLS track fitter plugin stage.
class Decoupled2dRansacTrackFitter final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "Decoupled2dRansacTrackFitter",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Plugin 2D decoupled (offset-only alignment) RANSAC + WLS track fitter",
        {
            {"events", "events", EventHeader::kTypeName, false, false},
            {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, false},
            {"tracks", "tracks", Track::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle& conds,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, false, error_out);
    sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
    tracks_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks", schema, true, error_out);
    min_layers_ = static_cast<std::size_t>(
        std::max<std::int64_t>(2, cfg.params.GetInt("min_layers", 3)));
    max_iterations_ = static_cast<std::size_t>(
        std::max<std::int64_t>(16, cfg.params.GetInt("max_iterations", 256)));
    inlier_threshold_mm_ = cfg.params.GetDouble("inlier_threshold_mm", 5.0);
    max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.tuning.max_track_rmse_mm);
    mcs_momentum_prior_gev_ =
        cfg.params.GetDouble("mcs_momentum_prior_gev", conds.tuning.mcs_momentum_prior_gev);
    has_explicit_fiducial_ = cfg.params.Has("fiducial_half_width_mm");
    const auto* init_geom = conds.initial_slice
                                ? conds.initial_slice
                                      ->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>()
                                      .get()
                                : nullptr;
    fiducial_half_width_mm_ =
        cfg.params.GetDouble("fiducial_half_width_mm", MaxHalfApertureMm(init_geom));
    allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
    exclude_dut_layers_ = cfg.params.GetBool("exclude_dut_layers", true);
    seed_ = static_cast<std::uint64_t>(cfg.params.GetInt("seed", 12345));
    dut_chambers_.clear();
    for (std::int32_t c : conds.tuning.dut_chambers) dut_chambers_.insert(c);
    disabled_chambers_.clear();
    for (std::int32_t c : conds.tuning.disabled_chambers) disabled_chambers_.insert(c);
    if (!wp_eval_.ConfigureFromStage(cfg, conds, error_out)) {
      error_out = "Decoupled2dRansacTrackFitter " + error_out;
      return false;
    }
    return sp_slot_ != kInvalidSlotId && tracks_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame,
               StageExecContext& ctx,
               std::string& /*error_out*/) override {
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    auto& tracks_out = frame.MutableColumn<Track>(tracks_slot_);
    tracks_out.clear_keep_capacity();

    const FlatTable<EventHeader>* events =
        (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_))
            ? &frame.ConstColumn<EventHeader>(events_slot_)
            : nullptr;

    const auto* eff_geom = ResolveEffGeom(frame, ctx);
    TrackFitOptions fit_opts{};
    fit_opts.min_layers_x = min_layers_;
    fit_opts.min_layers_y = min_layers_;
    fit_opts.allow_single_missing_plane = allow_single_missing_plane_;
    fit_opts.max_rmse_mm = max_rmse_mm_;
    fit_opts.fiducial_half_width_mm =
        (!has_explicit_fiducial_ && eff_geom != nullptr) ? MaxHalfApertureMm(eff_geom)
                                                         : fiducial_half_width_mm_;
    fit_opts.geometry = eff_geom;
    fit_opts.mcs_momentum_prior_gev = mcs_momentum_prior_gev_;
    fit_opts.frame_id = kTrackFrameDetector;

    struct LayerSel {
      int layer{0};
      const SpacePoint* best_2d{nullptr};
      double err_2d{1e18};
      const SpacePoint* best_1dx{nullptr};
      double err_1dx{1e18};
      const SpacePoint* best_1dy{nullptr};
      double err_1dy{1e18};
    };

    std::vector<const SpacePoint*> anchors;
    std::vector<const SpacePoint*> all_pts;
    std::vector<std::pair<const SpacePoint*, const SpacePoint*>> pairs;
    std::vector<LayerSel> sels;
    std::vector<const SpacePoint*> consensus;
    struct Staged2dRansac {
      Track tr{};
      TrackWorkingPointDecision dec{};
    };
    std::vector<Staged2dRansac> staged_tracks;
    std::uint64_t batch_mva_full = 0U;
    std::uint64_t batch_mva_total = 0U;

    const std::size_t n_ev = sp_tbl.EventCount();
    for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
      const auto slice = sp_tbl.event_slice(ev_i);
      if (slice.size < 2U) continue;

      anchors.clear();
      all_pts.clear();
      std::uint32_t ev_max_plane_mult = 1U;
      for (const auto& sp : slice) {
        if (sp.subdet_kind == static_cast<std::uint8_t>(SubdetKind::kPlanarStrip) &&
            IsExcludedChamber(sp.layer, eff_geom, dut_chambers_, disabled_chambers_,
                              exclude_dut_layers_)) {
          continue;
        }
        ev_max_plane_mult = std::max<std::uint32_t>(
            ev_max_plane_mult, std::max<std::uint16_t>(1U, sp.plane_cluster_mult));
        all_pts.push_back(&sp);
        if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) == 0U &&
            sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
          anchors.push_back(&sp);
        }
      }
      const std::size_t ev_n_2d_anchors = anchors.size();
      if (anchors.size() < 2U) anchors = all_pts;

      pairs.clear();
      for (std::size_t i = 0U; i < anchors.size(); ++i) {
        for (std::size_t j = i + 1U; j < anchors.size(); ++j) {
          if (anchors[i]->layer != anchors[j]->layer &&
              std::fabs(anchors[i]->z_mm - anchors[j]->z_mm) > 1.0) {
            pairs.emplace_back(anchors[i], anchors[j]);
          }
        }
      }
      if (pairs.size() > max_iterations_) {
        std::mt19937_64 rng(seed_ ^ slice[0].event_key);
        std::shuffle(pairs.begin(), pairs.end(), rng);
      }
      std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) noexcept {
        return std::fabs(a.first->z_mm - a.second->z_mm) >
               std::fabs(b.first->z_mm - b.second->z_mm);
      });
      if (pairs.size() > max_iterations_) pairs.resize(max_iterations_);

      EventOccupancyContext ev_occ{min_layers_, ev_max_plane_mult, ev_n_2d_anchors};
      bool found_best = false;
      Track best_track{};
      TrackWorkingPointDecision best_dec{};
      std::size_t best_planes = 0U;
      std::size_t best_inliers = 0U;
      double best_score = std::numeric_limits<double>::max();
      bool ev_has_mva_any = false;
      bool ev_has_mva_full = false;

      for (const auto& [pa, pb] : pairs) {
        const double dz = pb->z_mm - pa->z_mm;
        if (std::fabs(dz) <= 1e-6) continue;
        const double kx = (pb->x_mm - pa->x_mm) / dz;
        const double ky = (pb->y_mm - pa->y_mm) / dz;
        const double x0 = pa->x_mm - kx * pa->z_mm;
        const double y0 = pa->y_mm - ky * pa->z_mm;

        sels.clear();
        auto get_sel = [&](int lid) -> LayerSel& {
          for (auto& s : sels) {
            if (s.layer == lid) return s;
          }
          sels.push_back(LayerSel{lid});
          return sels.back();
        };

        for (const SpacePoint* p : all_pts) {
          const bool has_x = (p->quality_flags & kSpacePointSingleAxisY) == 0U && p->cov_xx < 1e4f;
          const bool has_y = (p->quality_flags & kSpacePointSingleAxisX) == 0U && p->cov_yy < 1e4f;
          const double ex = has_x ? (p->x_mm - (x0 + kx * p->z_mm)) : 0.0;
          const double ey = has_y ? (p->y_mm - (y0 + ky * p->z_mm)) : 0.0;
          const double err = std::hypot(ex, ey);
          if (err > inlier_threshold_mm_) continue;
          auto& s = get_sel(static_cast<int>(p->layer));
          if (has_x && has_y) {
            if (err < s.err_2d) {
              s.err_2d = err;
              s.best_2d = p;
            }
          } else if (has_x) {
            if (err < s.err_1dx) {
              s.err_1dx = err;
              s.best_1dx = p;
            }
          } else if (has_y) {
            if (err < s.err_1dy) {
              s.err_1dy = err;
              s.best_1dy = p;
            }
          }
        }

        consensus.clear();
        for (const auto& s : sels) {
          if (s.best_2d != nullptr) {
            consensus.push_back(s.best_2d);
          } else {
            if (s.best_1dx != nullptr) consensus.push_back(s.best_1dx);
            if (s.best_1dy != nullptr) consensus.push_back(s.best_1dy);
          }
        }
        if (consensus.size() < 2U) continue;

        Track refit{};
        if (!FitDecoupled2dTrackFromPoints(consensus, fit_opts, refit)) continue;
        const auto wdec = wp_eval_.EvaluateCandidate(
            refit, consensus.data(), consensus.size(), eff_geom, ev_occ);
        if (wdec.passes_tier2) {
          ev_has_mva_any = true;
          if (IsTrackFullPlane(wdec.base_quality_flags)) ev_has_mva_full = true;
        }
        if (!wdec.candidate_accepted) continue;
        refit.quality_flags = wdec.base_quality_flags;
        const std::size_t n_planes =
            static_cast<std::size_t>(refit.n_layers_x) + static_cast<std::size_t>(refit.n_layers_y);
        const double rmse_tot = std::hypot(refit.rmse_x_mm, refit.rmse_y_mm);
        bool better = !found_best;
        if (!better) {
          if (n_planes != best_planes) {
            better = (n_planes > best_planes);
          } else if (wdec.passes_tier1 != best_dec.passes_tier1) {
            better = wdec.passes_tier1;
          } else if (wdec.passes_event_occupancy != best_dec.passes_event_occupancy) {
            better = wdec.passes_event_occupancy;
          } else if (sels.size() != best_inliers) {
            better = (sels.size() > best_inliers);
          } else {
            better = (rmse_tot < best_score);
          }
        }
        if (better) {
          found_best = true;
          best_planes = n_planes;
          best_inliers = sels.size();
          best_score = rmse_tot;
          best_track = refit;
          best_dec = wdec;
        }
      }

      if (ev_has_mva_any) {
        ++batch_mva_total;
        if (ev_has_mva_full) ++batch_mva_full;
      }

      if (found_best) {
        if (events != nullptr && ev_i < events->size()) {
          best_track.t0_ns = (*events)[ev_i].t0_ns;
        }
        staged_tracks.push_back(Staged2dRansac{best_track, best_dec});
      }
    }
    const bool regime_guard_ok =
        wp_eval_.UpdateAndCheckRegimeGuard(batch_mva_full, batch_mva_total);
    for (auto& st : staged_tracks) {
      if (!wp_eval_.FinalizeTrack(st.tr, st.dec, regime_guard_ok)) continue;
      st.tr.exposure_epoch_idx = frame.exposure_epoch_idx();
      tracks_out.push_back(st.tr);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("track_theta_deg", st.tr.theta_deg, 0.0, 90.0, 45U);
      }
    }
    return true;
  }

 private:
  SlotId events_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
  std::size_t min_layers_{3U};
  std::size_t max_iterations_{256U};
  double inlier_threshold_mm_{5.0};
  double max_rmse_mm_{10.0};
  double fiducial_half_width_mm_{215.0};
  bool allow_single_missing_plane_{true};
  std::uint64_t seed_{12345ULL};
  std::unordered_set<std::int32_t> dut_chambers_{};
  std::unordered_set<std::int32_t> disabled_chambers_{};
  bool has_explicit_fiducial_{false};
  double mcs_momentum_prior_gev_{3.0};
  TrackWorkingPointEvaluator wp_eval_{};
  bool exclude_dut_layers_{true};
};

void RegisterPlugin(StageRegistry& registry) {
  registry.RegisterType<Decoupled2dLinearTrackFitter>();
  registry.RegisterType<Decoupled2dRansacTrackFitter>();
}

}  // namespace
}  // namespace muon::plugin::track_fit_2d

MUON_DEFINE_PLUGIN_REGISTRAR(muon::plugin::track_fit_2d::RegisterPlugin)
