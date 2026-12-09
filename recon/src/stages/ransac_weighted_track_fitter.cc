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
  min_layers_ = static_cast<std::size_t>(
      std::max<std::int64_t>(2, cfg.params.GetInt("min_layers", 3)));
  max_iterations_ = static_cast<std::size_t>(
      std::max<std::int64_t>(16, cfg.params.GetInt("max_iterations", 256)));
  inlier_threshold_mm_ = cfg.params.GetDouble("inlier_threshold_mm", 5.0);
  max_rmse_mm_ = cfg.params.GetDouble("max_rmse_mm", conds.max_track_rmse_mm);
  double default_fid = 215.0;
  if (conds.geometry && conds.geometry->layer_count() > 0U) {
    double max_dim = 0.0;
    for (const auto& lg : conds.geometry->layers()) {
      max_dim = std::max({max_dim, lg.size_x_mm, lg.size_y_mm});
    }
    if (max_dim > 0.0) {
      default_fid = 0.5 * max_dim + 15.0;
    }
  }
  geom_ = conds.geometry;
  fiducial_half_width_mm_ = cfg.params.GetDouble("fiducial_half_width_mm", default_fid);
  allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
  seed_ = static_cast<std::uint64_t>(cfg.params.GetInt("seed", 12345));

  std::string default_scorer = "analytic_baseline";
  if (conds.layer_tuning && !conds.layer_tuning->scorer_mode.empty()) {
    default_scorer = conds.layer_tuning->scorer_mode;
  }
  scorer_name_ = cfg.params.GetString("quality_scorer", default_scorer);
  scorer_threshold_ = std::numeric_limits<double>::quiet_NaN();
  if (cfg.params.Has("quality_scorer_threshold")) {
    scorer_threshold_ = cfg.params.GetDouble("quality_scorer_threshold", 0.0);
  } else if (conds.layer_tuning && conds.layer_tuning->has_scorer_threshold) {
    scorer_threshold_ = conds.layer_tuning->scorer_threshold;
  }
  scorer_ = TrackQualityScorerRegistry::Instance().Create(scorer_name_);
  if (!scorer_) {
    error_out = "RansacWeightedTrackFitter unknown quality_scorer '" + scorer_name_ +
                "' (load libmuon_mva_recon_plugin.so for gbdt_phys/mlp_phys/svd_qda)";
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

  TrackFitOptions fit_opts{};
  fit_opts.min_layers_x = min_layers_;
  fit_opts.min_layers_y = min_layers_;
  fit_opts.allow_single_missing_plane = allow_single_missing_plane_;
  fit_opts.max_rmse_mm = max_rmse_mm_;
  fit_opts.fiducial_half_width_mm = fiducial_half_width_mm_;
  fit_opts.frame_id = kTrackFrameDetector;
  fit_opts.geometry = geom_.get();

  std::vector<const SpacePoint*> anchors;
  std::vector<const SpacePoint*> all_pts;
  std::vector<std::pair<const SpacePoint*, const SpacePoint*>> pairs;
  std::vector<const SpacePoint*> consensus;

  struct LayerSelection {
    int key{0};
    const SpacePoint* best_2d{nullptr};
    double err_2d{1e18};
    const SpacePoint* best_1dx{nullptr};
    double err_1dx{1e18};
    const SpacePoint* best_1dy{nullptr};
    double err_1dy{1e18};
  };
  std::vector<LayerSelection> selections;

  const std::size_t n_ev = sp_tbl.EventCount();
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto slice = sp_tbl.event_slice(ev_i);
    if (slice.size < 2U) {
      continue;
    }

    anchors.clear();
    all_pts.clear();
    anchors.reserve(slice.size);
    all_pts.reserve(slice.size);
    for (const auto& sp : slice) {
      all_pts.push_back(&sp);
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY)) == 0U &&
          sp.cov_xx < 1e4f && sp.cov_yy < 1e4f) {
        anchors.push_back(&sp);
      }
    }
    if (anchors.size() < 2U) {
      anchors = all_pts;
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

    // If pairs exceed max_iterations_, shuffle deterministically before stable_sort by Z lever arm
    // so equal-lever candidate pairs are sampled unbiasedly instead of favoring index-0 order.
    if (pairs.size() > max_iterations_) {
      std::mt19937_64 rng(seed_ ^ slice[0].event_key);
      std::shuffle(pairs.begin(), pairs.end(), rng);
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) noexcept {
      const double dza = std::fabs(a.first->z_mm - a.second->z_mm);
      const double dzb = std::fabs(b.first->z_mm - b.second->z_mm);
      return dza > dzb;
    });
    if (pairs.size() > max_iterations_) {
      pairs.resize(max_iterations_);
    }

    bool found_best = false;
    Track best_track{};
    std::size_t best_planes = 0U;
    std::size_t best_inliers = 0U;
    double best_score = std::numeric_limits<double>::max();

    auto evaluate_hypothesis = [&](double x0, double kx, double y0, double ky) {
      selections.clear();
      auto find_or_make_sel = [&](int key) -> LayerSelection& {
        for (auto& s : selections) {
          if (s.key == key) return s;
        }
        selections.push_back(LayerSelection{key});
        return selections.back();
      };

      for (const SpacePoint* p : all_pts) {
        const double err = ComputeSpacePointLineResidualMm(*p, x0, kx, y0, ky);
        if (err > inlier_threshold_mm_) {
          continue;
        }
        const int z_bucket =
            (p->subdet_kind == static_cast<std::uint8_t>(SubdetKind::kTpcPad))
                ? static_cast<int>(std::llround(p->z_mm / 4.0))
                : 0;
        const int key = (static_cast<int>(p->layer) << 16) ^ (z_bucket & 0xFFFF);
        auto& sel = find_or_make_sel(key);

        const bool single_x = (p->quality_flags & kSpacePointSingleAxisX) != 0U;
        const bool single_y = (p->quality_flags & kSpacePointSingleAxisY) != 0U;
        if (!single_x && !single_y && p->cov_xx < 1e4f && p->cov_yy < 1e4f) {
          if (err < sel.err_2d) {
            sel.err_2d = err;
            sel.best_2d = p;
          }
        } else if (single_x || (p->cov_xx < 1e4f && p->cov_yy >= 1e4f)) {
          if (err < sel.err_1dx) {
            sel.err_1dx = err;
            sel.best_1dx = p;
          }
        } else if (single_y || (p->cov_yy < 1e4f && p->cov_xx >= 1e4f)) {
          if (err < sel.err_1dy) {
            sel.err_1dy = err;
            sel.best_1dy = p;
          }
        }
      }

      // Enforce 1-measurement-per-(layer, axis) uniqueness: prefer full 2D SpacePoint on a layer
      // when in-road; otherwise fall back to non-overlapping 1D X / 1D Y measurements (MED-13).
      consensus.clear();
      consensus.reserve(selections.size() + 2U);
      for (const auto& sel : selections) {
        if (sel.best_2d != nullptr) {
          consensus.push_back(sel.best_2d);
        } else {
          if (sel.best_1dx != nullptr) consensus.push_back(sel.best_1dx);
          if (sel.best_1dy != nullptr) consensus.push_back(sel.best_1dy);
        }
      }
      if (consensus.size() < 2U) {
        return;
      }

      Track refit{};
      if (!FitCoupled3dTrackFromPoints(consensus, fit_opts, refit)) {
        return;
      }
      if (scorer_) {
        const auto qfeat =
            ExtractTrackQualityFeatures(refit, consensus.data(), consensus.size(), geom_.get());
        const auto qdec = scorer_->Evaluate(qfeat, scorer_threshold_);
        if (!qdec.accepted) {
          return;
        }
      }
      const std::size_t n_planes =
          static_cast<std::size_t>(refit.n_layers_x) + static_cast<std::size_t>(refit.n_layers_y);
      const double rmse_tot = std::hypot(refit.rmse_x_mm, refit.rmse_y_mm);
      const bool better = !found_best || n_planes > best_planes ||
                          (n_planes == best_planes && selections.size() > best_inliers) ||
                          (n_planes == best_planes && selections.size() == best_inliers &&
                           rmse_tot < best_score);
      if (better) {
        found_best = true;
        best_planes = n_planes;
        best_inliers = selections.size();
        best_score = rmse_tot;
        best_track = refit;
      }
    };

    for (const auto& [pa, pb] : pairs) {
      const double dz = pb->z_mm - pa->z_mm;
      if (std::fabs(dz) <= 1e-6) continue;
      const double kx = (pb->x_mm - pa->x_mm) / dz;
      const double ky = (pb->y_mm - pa->y_mm) / dz;
      const double x0 = pa->x_mm - kx * pa->z_mm;
      const double y0 = pa->y_mm - ky * pa->z_mm;
      evaluate_hypothesis(x0, kx, y0, ky);
    }

    if (found_best) {
      if (events != nullptr && ev_i < events->size()) {
        best_track.t0_ns = (*events)[ev_i].t0_ns;
      }
      tracks_out.push_back(best_track);
      if (ctx.metrics != nullptr && ctx.metrics->mode() == MetricsMode::kPhysicsHist) {
        ctx.metrics->ObservePhysics("track_theta_deg", best_track.theta_deg, 0.0, 90.0, 45U);
      }
    }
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
