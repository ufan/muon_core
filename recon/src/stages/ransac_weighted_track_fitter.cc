#include "stages/ransac_weighted_track_fitter.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <random>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "stages/track_fit_math.hh"

namespace muon::recon {

using namespace muon::edm;
using namespace muon::pipeline;

StageDescriptor RansacWeightedTrackFitter::Describe() const {
  return {
      "RansacWeightedTrackFitter",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "RANSAC outlier rejection + covariance-weighted 3D WLS track fitter",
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
  allow_single_missing_plane_ = cfg.params.GetBool("allow_single_missing_plane", true);
  seed_ = static_cast<std::uint64_t>(cfg.params.GetInt("seed", 12345));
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

  const TrackFitOptions fit_opts{min_layers_, min_layers_, allow_single_missing_plane_,
                                 max_rmse_mm_, kTrackFrameDetector};

  const std::size_t n_ev = sp_tbl.EventCount();
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto slice = sp_tbl.event_slice(ev_i);
    if (slice.size < 2U) {
      continue;
    }

    // Collect full 2D/3D anchor points for line hypothesis seeding, plus all points per layer.
    std::vector<const SpacePoint*> anchors;
    std::vector<const SpacePoint*> all_pts;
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

    // Generate hypothesis pairs (exhaustive when small, seeded deterministic sample when large).
    std::vector<std::pair<const SpacePoint*, const SpacePoint*>> pairs;
    if (anchors.size() <= 24U) {
      for (std::size_t i = 0U; i < anchors.size(); ++i) {
        for (std::size_t j = i + 1U; j < anchors.size(); ++j) {
          if (anchors[i]->layer != anchors[j]->layer &&
              std::fabs(anchors[i]->z_mm - anchors[j]->z_mm) > 1.0) {
            pairs.emplace_back(anchors[i], anchors[j]);
          }
        }
      }
      if (pairs.size() > max_iterations_) {
        pairs.resize(max_iterations_);
      }
    } else {
      std::mt19937_64 rng(seed_ ^ all_pts[0]->event_key);
      std::uniform_int_distribution<std::size_t> dist(0U, anchors.size() - 1U);
      pairs.reserve(max_iterations_);
      for (std::size_t it = 0U; it < max_iterations_; ++it) {
        const auto* a = anchors[dist(rng)];
        const auto* b = anchors[dist(rng)];
        if (a->layer != b->layer && std::fabs(a->z_mm - b->z_mm) > 1.0) {
          pairs.emplace_back(a, b);
        }
      }
    }

    bool found_best = false;
    Track best_track{};
    std::size_t best_inliers = 0U;
    double best_score = std::numeric_limits<double>::max();

    auto evaluate_hypothesis = [&](double x0, double kx, double y0, double ky) {
      // Pick closest inlier per layer (for planar strip/pad layers) or multiple z-separated TPC hits.
      std::map<std::pair<std::int8_t, int>, std::pair<double, const SpacePoint*>> closest_by_bucket;
      for (const SpacePoint* p : all_pts) {
        const bool has_x = (p->quality_flags & kSpacePointSingleAxisY) == 0U && p->cov_xx < 1e4f;
        const bool has_y = (p->quality_flags & kSpacePointSingleAxisX) == 0U && p->cov_yy < 1e4f;
        const double ex = has_x ? (p->x_mm - (x0 + kx * p->z_mm)) : 0.0;
        const double ey = has_y ? (p->y_mm - (y0 + ky * p->z_mm)) : 0.0;
        const double err = std::hypot(ex, ey);
        if (err > inlier_threshold_mm_) {
          continue;
        }
        const int z_bucket =
            (p->subdet_kind == static_cast<std::uint8_t>(SubdetKind::kTpcPad))
                ? static_cast<int>(std::llround(p->z_mm / 4.0))
                : 0;
        const std::pair<std::int8_t, int> bk{p->layer, z_bucket};
        auto it = closest_by_bucket.find(bk);
        if (it == closest_by_bucket.end() || err < it->second.first) {
          closest_by_bucket[bk] = {err, p};
        }
      }

      if (closest_by_bucket.size() < 2U) {
        return;
      }
      std::vector<const SpacePoint*> consensus;
      consensus.reserve(closest_by_bucket.size());
      for (const auto& kv : closest_by_bucket) {
        consensus.push_back(kv.second.second);
      }

      Track refit{};
      if (!FitWeightedTrackFromPoints(consensus, fit_opts, refit)) {
        return;
      }
      const double rmse_tot = std::hypot(refit.rmse_x_mm, refit.rmse_y_mm);
      if (!found_best || consensus.size() > best_inliers ||
          (consensus.size() == best_inliers && rmse_tot < best_score)) {
        found_best = true;
        best_inliers = consensus.size();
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
}

}  // namespace muon::recon
