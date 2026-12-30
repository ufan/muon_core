#include "planar/planar_space_point_builder.hh"

#include <algorithm>
#include <array>
#include <cmath>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/node_metrics.hh"
#include "muon/pipeline/stage_registry.hh"
#include "muon/recon/track_fit_math.hh"
#include "v3_recon_helpers.hh"

namespace muon::recon {
namespace {

using namespace muon::edm;

constexpr std::size_t kMaxPlanarLayers = 16U;

void ApplyEffectiveChamberTransformAndCov(const muon::conditions::v3::PlanarEffectiveChamber* ch,
                                          bool apply_alignment,
                                          bool include_rotation,
                                          double lx,
                                          double ly,
                                          double sx,
                                          double sy,
                                          double sz,
                                          SpacePoint& sp) noexcept {
  if (ch == nullptr) {
    sp.x_mm = lx;
    sp.y_mm = ly;
    sp.cov_xx = static_cast<float>(sx * sx);
    sp.cov_yy = static_cast<float>(sy * sy);
    sp.cov_zz = static_cast<float>(sz * sz);
    return;
  }
  const double lz = ch->z_center_mm;
  if (!apply_alignment) {
    sp.x_mm = lx;
    sp.y_mm = ly;
    sp.z_mm = lz;
    sp.cov_xx = static_cast<float>(sx * sx);
    sp.cov_xy = 0.0f;
    sp.cov_xz = 0.0f;
    sp.cov_yy = static_cast<float>(sy * sy);
    sp.cov_yz = 0.0f;
    sp.cov_zz = static_cast<float>(sz * sz);
    return;
  }
  if (!include_rotation) {
    sp.x_mm = lx + ch->dx_mm;
    sp.y_mm = ly + ch->dy_mm;
    sp.z_mm = lz + ch->dz_mm;
    sp.cov_xx = static_cast<float>(sx * sx);
    sp.cov_xy = 0.0f;
    sp.cov_xz = 0.0f;
    sp.cov_yy = static_cast<float>(sy * sy);
    sp.cov_yz = 0.0f;
    sp.cov_zz = static_cast<float>(sz * sz);
    return;
  }
  std::array<double, 9> r{};
  ChamberRotation3x3(*ch, r);
  sp.x_mm = r[0] * lx + r[1] * ly + r[2] * lz + ch->dx_mm;
  sp.y_mm = r[3] * lx + r[4] * ly + r[5] * lz + ch->dy_mm;
  sp.z_mm = r[6] * lx + r[7] * ly + r[8] * lz + ch->dz_mm;

  const double vx = sx * sx;
  const double vy = sy * sy;
  const double vz = sz * sz;
  sp.cov_xx = static_cast<float>(r[0] * r[0] * vx + r[1] * r[1] * vy + r[2] * r[2] * vz);
  sp.cov_xy = static_cast<float>(r[0] * r[3] * vx + r[1] * r[4] * vy + r[2] * r[5] * vz);
  sp.cov_xz = static_cast<float>(r[0] * r[6] * vx + r[1] * r[7] * vy + r[2] * r[8] * vz);
  sp.cov_yy = static_cast<float>(r[3] * r[3] * vx + r[4] * r[4] * vy + r[5] * r[5] * vz);
  sp.cov_yz = static_cast<float>(r[3] * r[6] * vx + r[4] * r[7] * vy + r[5] * r[8] * vz);
  sp.cov_zz = static_cast<float>(r[6] * r[6] * vx + r[7] * r[7] * vy + r[8] * r[8] * vz);
}

double MaxChamberPitchMm(const muon::conditions::v3::PlanarEffectiveChamber* ch) noexcept {
  if (ch == nullptr) {
    return 0.0;
  }
  double p = 0.0;
  for (const auto& v : ch->views) {
    p = std::max(p, v.pitch_mm);
  }
  return p;
}

}  // namespace

using namespace muon::pipeline;

StageDescriptor PlanarSpacePointBuilder::Describe() const {
  return {
      "PlanarSpacePointBuilder",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Combines X & Y clusters per detector layer into detector-frame SpacePoint3Ds via v3 PlanarEffectiveGeometry",
      {
          {"events", "events", EventHeader::kTypeName, true, false},
          {"clusters", "event.clusters", Cluster1D::kTypeName, true, false},
          {"spacepoints", "spacepoints", SpacePoint::kTypeName, true, true},
      },
  };
}

bool PlanarSpacePointBuilder::Configure(const StageConfig& cfg,
                                        const ConditionsBundle& conds,
                                        const BatchSchema& schema,
                                        std::string& error_out) {
  const auto desc = Describe();
  events_slot_ = ResolveConfiguredSlot(cfg, desc, "events", schema, true, error_out);
  clusters_slot_ = ResolveConfiguredSlot(cfg, desc, "clusters", schema, true, error_out);
  sp_slot_ = ResolveConfiguredSlot(cfg, desc, "spacepoints", schema, true, error_out);
  if (events_slot_ == kInvalidSlotId || clusters_slot_ == kInvalidSlotId ||
      sp_slot_ == kInvalidSlotId) {
    return false;
  }

  disabled_chambers_.clear();
  for (std::int32_t cid : conds.tuning.disabled_chambers) {
    disabled_chambers_.insert(cid);
  }

  alignment_mode_ = cfg.params.GetString("alignment_mode", "full_3d");
  if (alignment_mode_ != "full_3d" && alignment_mode_ != "offset_only_2d" &&
      alignment_mode_ != "base_survey_only" && alignment_mode_ != "off") {
    error_out = "PlanarSpacePointBuilder invalid alignment_mode '" + alignment_mode_ +
                "' (expected full_3d|offset_only_2d|base_survey_only|off)";
    return false;
  }
  max_pairs_per_layer_ = static_cast<std::size_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("max_pairs_per_layer", 64)));
  enforce_hitrange_ = cfg.params.GetBool("enforce_hitrange", true);
  clip_box_ = cfg.params.GetString(
      "clip_box", conds.tuning.clip_box.empty() ? "readout" : conds.tuning.clip_box);
  if (clip_box_ != "readout" && clip_box_ != "fiducial" && clip_box_ != "calib_core") {
    error_out = "PlanarSpacePointBuilder invalid clip_box '" + clip_box_ +
                "' (expected readout|fiducial|calib_core)";
    return false;
  }
  emit_single_axis_points_ = cfg.params.GetBool("emit_single_axis_points", true);
  emit_single_axis_with_2d_ = cfg.params.GetBool("emit_single_axis_with_2d", true);
  veto_coherent_bursts_ = cfg.params.GetBool("veto_coherent_bursts", true);
  default_z_sigma_mm_ = cfg.params.GetDouble("z_sigma_mm", 0.5);
  return true;
}

bool PlanarSpacePointBuilder::Process(BatchFrame& frame,
                                      StageExecContext& ctx,
                                      std::string& /*error_out*/) {
  const auto& events = frame.ConstColumn<EventHeader>(events_slot_);
  const auto& clusters = frame.ConstColumn<Cluster1D>(clusters_slot_);
  auto& sp_out = frame.MutableColumn<SpacePoint>(sp_slot_);
  sp_out.clear_keep_capacity();

  const auto* slice = detail::ResolveSlicePtr(frame, ctx);
  const auto eff_geom_shared = detail::ResolveEffectiveGeometry(slice);
  const auto* active_geom = eff_geom_shared.get();

  const bool apply_align =
      (alignment_mode_ != "off" && alignment_mode_ != "base_survey_only");
  const bool include_rot = (alignment_mode_ == "full_3d");
  constexpr double kHalfPi = 1.57079632679489661923;

  struct ClRef {
    std::uint32_t idx{0};
    const Cluster1D* ptr{nullptr};
  };
  struct LayerBucket {
    std::vector<ClRef> x{};
    std::vector<ClRef> y{};
  };
  std::array<LayerBucket, kMaxPlanarLayers> by_layer{};

  auto sort_desc = [](std::vector<ClRef>& vec) {
    std::sort(vec.begin(), vec.end(), [](const ClRef& a, const ClRef& b) noexcept {
      if (a.ptr->total_charge_fc != b.ptr->total_charge_fc) {
        return a.ptr->total_charge_fc > b.ptr->total_charge_fc;
      }
      if (a.ptr->max_sn != b.ptr->max_sn) {
        return a.ptr->max_sn > b.ptr->max_sn;
      }
      return a.ptr->strip_count > b.ptr->strip_count;
    });
  };

  struct ScoredPair {
    std::size_t ix{0};
    std::size_t iy{0};
    double score{0.0};
  };
  std::vector<ScoredPair> candidate_pairs;

  const std::size_t n_ev = events.size();
  std::size_t vetoed_burst_events = 0U;
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto& ev = events[ev_i];
    sp_out.begin_event();
    if (veto_coherent_bursts_ && (ev.event_status & kEventStatusCoherentBurst) != 0U) {
      ++vetoed_burst_events;
      sp_out.end_event();
      continue;
    }

    std::uint16_t active_layer_mask = 0U;
    for (auto& b : by_layer) {
      b.x.clear();
      b.y.clear();
    }

    if (ev_i < clusters.EventCount()) {
      const auto cl_slice = clusters.event_slice(ev_i);
      const std::uint32_t base_idx =
          (cl_slice.data != nullptr)
              ? static_cast<std::uint32_t>(cl_slice.data - clusters.rows().data())
              : 0U;
      for (std::size_t j = 0U; j < cl_slice.size; ++j) {
        const auto& c = cl_slice[j];
        if (c.layer < 0 || static_cast<std::size_t>(c.layer) >= kMaxPlanarLayers) continue;
        const std::uint32_t gidx = base_idx + static_cast<std::uint32_t>(j);
        auto& lb = by_layer[static_cast<std::size_t>(c.layer)];
        if (c.axis == 'X') {
          lb.x.push_back(ClRef{gidx, &c});
          active_layer_mask |= static_cast<std::uint16_t>(1U << c.layer);
        } else if (c.axis == 'Y') {
          lb.y.push_back(ClRef{gidx, &c});
          active_layer_mask |= static_cast<std::uint16_t>(1U << c.layer);
        }
      }
    } else {
      for (std::uint32_t j = 0U; j < static_cast<std::uint32_t>(clusters.size()); ++j) {
        const auto& c = clusters[j];
        if (c.event_key != ev.event_key || c.layer < 0 ||
            static_cast<std::size_t>(c.layer) >= kMaxPlanarLayers) {
          continue;
        }
        auto& lb = by_layer[static_cast<std::size_t>(c.layer)];
        if (c.axis == 'X') {
          lb.x.push_back(ClRef{j, &c});
          active_layer_mask |= static_cast<std::uint16_t>(1U << c.layer);
        } else if (c.axis == 'Y') {
          lb.y.push_back(ClRef{j, &c});
          active_layer_mask |= static_cast<std::uint16_t>(1U << c.layer);
        }
      }
    }

    auto emit_1d_cluster = [&](std::int8_t layer,
                               const muon::conditions::v3::PlanarEffectiveChamber* ch,
                               double fallback_z,
                               const ClRef& c,
                               bool is_x,
                               std::uint16_t plane_mult) {
      const double lx = is_x ? static_cast<double>(c.ptr->pos_local_mm) : 0.0;
      const double ly = is_x ? 0.0 : static_cast<double>(c.ptr->pos_local_mm);
      if (enforce_hitrange_ && ch != nullptr) {
        const auto& box = (clip_box_ == "calib_core")
                              ? ch->apertures.calib_core
                              : ((clip_box_ == "fiducial") ? ch->apertures.fiducial
                                                           : ch->apertures.readout);
        if (is_x && (lx < box.min_x_mm || lx > box.max_x_mm)) return;
        if (!is_x && (ly < box.min_y_mm || ly > box.max_y_mm)) return;
      }
      const double sigma_c =
          (c.ptr->pos_sigma_mm > 0.0f) ? static_cast<double>(c.ptr->pos_sigma_mm) : 0.46;
      SpacePoint sp;
      sp.event_key = ev.event_key;
      sp.trigger_id = ev.trigger_id;
      sp.time_ns = ev.t0_ns;
      sp.sigma_t_ns = 8.0f;
      sp.charge_fc = c.ptr->total_charge_fc;
      sp.plane_cluster_mult = plane_mult;
      sp.layer = layer;
      sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
      sp.z_mm = ch ? ch->z_center_mm : fallback_z;
      sp.meas_sigma_mm = static_cast<float>(sigma_c);
      const double max_p = MaxChamberPitchMm(ch);
      const double z_sig =
          (max_p > 0.0 && max_p <= 0.9) ? std::min(default_z_sigma_mm_, 0.15) : default_z_sigma_mm_;
      if (is_x) {
        sp.x_cluster = OneToOne<Cluster1D>{c.idx};
        sp.x_charge_fc = c.ptr->total_charge_fc;
        sp.x_max_sn = c.ptr->max_sn;
        sp.x_cluster_size = c.ptr->strip_count;
        sp.quality_flags = static_cast<std::uint16_t>(kSpacePointSingleAxisX | kSpacePoint1DProjected);
        sp.meas_angle_rad = static_cast<float>(
            (include_rot && ch != nullptr) ? ChamberPlaneMeasurementAngleRad(*ch, 'X') : 0.0);
        ApplyEffectiveChamberTransformAndCov(ch, apply_align, include_rot, lx, 0.0, sigma_c, 1000.0,
                                             z_sig, sp);
      } else {
        sp.y_cluster = OneToOne<Cluster1D>{c.idx};
        sp.y_charge_fc = c.ptr->total_charge_fc;
        sp.y_max_sn = c.ptr->max_sn;
        sp.y_cluster_size = c.ptr->strip_count;
        sp.quality_flags = static_cast<std::uint16_t>(kSpacePointSingleAxisY | kSpacePoint1DProjected);
        sp.meas_angle_rad = static_cast<float>(
            (include_rot && ch != nullptr) ? ChamberPlaneMeasurementAngleRad(*ch, 'Y') : kHalfPi);
        ApplyEffectiveChamberTransformAndCov(ch, apply_align, include_rot, 0.0, ly, 1000.0, sigma_c,
                                             z_sig, sp);
      }
      sp_out.push_back(sp);
    };

    for (std::size_t l_idx = 0U; l_idx < kMaxPlanarLayers; ++l_idx) {
      if ((active_layer_mask & static_cast<std::uint16_t>(1U << l_idx)) == 0U) {
        continue;
      }
      const auto layer = static_cast<std::int8_t>(l_idx);
      const auto* ch = (active_geom != nullptr) ? active_geom->FindChamber(layer) : nullptr;
      if (disabled_chambers_.count(layer) > 0U || (ch != nullptr && !ch->enabled)) {
        continue;
      }
      auto& lb = by_layer[l_idx];
      sort_desc(lb.x);
      sort_desc(lb.y);

      const double fallback_z = static_cast<double>(layer) * -150.0;

      if (lb.x.empty() || lb.y.empty()) {
        if (!emit_single_axis_points_) {
          continue;
        }
        const bool only_x = !lb.x.empty();
        const auto& single_vec = only_x ? lb.x : lb.y;
        const std::size_t limit = std::min(single_vec.size(), max_pairs_per_layer_);
        const auto pmult =
            static_cast<std::uint16_t>(std::min<std::size_t>(single_vec.size(), 65535U));
        for (std::size_t i = 0U; i < limit; ++i) {
          emit_1d_cluster(layer, ch, fallback_z, single_vec[i], only_x, pmult);
        }
        continue;
      }

      const std::size_t nx = std::min<std::size_t>(lb.x.size(), 16U);
      const std::size_t ny = std::min<std::size_t>(lb.y.size(), 16U);
      candidate_pairs.clear();
      candidate_pairs.reserve(nx * ny);
      for (std::size_t ix = 0U; ix < nx; ++ix) {
        for (std::size_t iy = 0U; iy < ny; ++iy) {
          const double qx = std::max(0.0, static_cast<double>(lb.x[ix].ptr->total_charge_fc));
          const double qy = std::max(0.0, static_cast<double>(lb.y[iy].ptr->total_charge_fc));
          const double asym = (qx + qy > 1e-6) ? (std::fabs(qx - qy) / (qx + qy)) : 0.0;
          const double rank_cost =
              static_cast<double>(ix + iy) + 1.5 * asym +
              0.25 * static_cast<double>((ix > iy) ? (ix - iy) : (iy - ix));
          candidate_pairs.push_back(ScoredPair{ix, iy, rank_cost});
        }
      }
      std::sort(candidate_pairs.begin(), candidate_pairs.end(),
                [](const ScoredPair& a, const ScoredPair& b) noexcept {
                  if (std::fabs(a.score - b.score) > 1e-9) return a.score < b.score;
                  if (a.ix != b.ix) return a.ix < b.ix;
                  return a.iy < b.iy;
                });

      std::size_t emitted = 0U;
      for (const auto& cp : candidate_pairs) {
        if (emitted >= max_pairs_per_layer_) {
          break;
        }
        const auto& xc = lb.x[cp.ix];
        const auto& yc = lb.y[cp.iy];
        const double lx = static_cast<double>(xc.ptr->pos_local_mm);
        const double ly = static_cast<double>(yc.ptr->pos_local_mm);
        if (enforce_hitrange_ && ch != nullptr) {
          const auto& box = (clip_box_ == "calib_core")
                                ? ch->apertures.calib_core
                                : ((clip_box_ == "fiducial") ? ch->apertures.fiducial
                                                             : ch->apertures.readout);
          if (!box.Contains(lx, ly)) {
            continue;
          }
        }
        const double sx =
            (xc.ptr->pos_sigma_mm > 0.0f) ? static_cast<double>(xc.ptr->pos_sigma_mm) : 0.46;
        const double sy =
            (yc.ptr->pos_sigma_mm > 0.0f) ? static_cast<double>(yc.ptr->pos_sigma_mm) : 0.46;

        SpacePoint sp;
        sp.event_key = ev.event_key;
        sp.trigger_id = ev.trigger_id;
        sp.x_cluster = OneToOne<Cluster1D>{xc.idx};
        sp.y_cluster = OneToOne<Cluster1D>{yc.idx};
        sp.z_mm = ch ? ch->z_center_mm : fallback_z;
        sp.x_charge_fc = xc.ptr->total_charge_fc;
        sp.y_charge_fc = yc.ptr->total_charge_fc;
        sp.x_max_sn = xc.ptr->max_sn;
        sp.y_max_sn = yc.ptr->max_sn;
        sp.charge_fc = sp.x_charge_fc + sp.y_charge_fc;
        sp.x_cluster_size = xc.ptr->strip_count;
        sp.y_cluster_size = yc.ptr->strip_count;
        sp.plane_cluster_mult = static_cast<std::uint16_t>(
            std::min<std::size_t>(std::max(lb.x.size(), lb.y.size()), 65535U));
        sp.layer = layer;
        sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
        sp.time_ns = ev.t0_ns;
        sp.sigma_t_ns = 8.0f;
        const double max_p = MaxChamberPitchMm(ch);
        const double z_sig = (max_p > 0.0 && max_p <= 0.9)
                                 ? std::min(default_z_sigma_mm_, 0.15)
                                 : default_z_sigma_mm_;
        ApplyEffectiveChamberTransformAndCov(ch, apply_align, include_rot, lx, ly, sx, sy,
                                             z_sig, sp);
        sp_out.push_back(sp);
        ++emitted;
      }

      if (emit_single_axis_points_ && emit_single_axis_with_2d_) {
        const std::size_t n1x = std::min<std::size_t>(lb.x.size(), 2U);
        const std::size_t n1y = std::min<std::size_t>(lb.y.size(), 2U);
        const auto mx = static_cast<std::uint16_t>(std::min<std::size_t>(lb.x.size(), 65535U));
        const auto my = static_cast<std::uint16_t>(std::min<std::size_t>(lb.y.size(), 65535U));
        for (std::size_t i = 0U; i < n1x; ++i) {
          emit_1d_cluster(layer, ch, fallback_z, lb.x[i], true, mx);
        }
        for (std::size_t i = 0U; i < n1y; ++i) {
          emit_1d_cluster(layer, ch, fallback_z, lb.y[i], false, my);
        }
      }
    }

    sp_out.end_event();
  }
  if (ctx.metrics != nullptr && vetoed_burst_events > 0U) {
    ctx.metrics->AddCustomGauge("burst_vetoed_events",
                                static_cast<double>(vetoed_burst_events));
  }
  return true;
}

void RegisterPlanarSpacePointBuilderStage() {
  StageRegistry::Instance().RegisterType<PlanarSpacePointBuilder>();
  StageRegistry::Instance().Register("LayerSpacePointBuilder",
                                     []() { return std::make_unique<PlanarSpacePointBuilder>(); });
}

}  // namespace muon::recon
