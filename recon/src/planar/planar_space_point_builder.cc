#include "planar/planar_space_point_builder.hh"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <tuple>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::recon {
namespace {

using namespace muon::edm;

void ApplyLayerRotationAndCov(const muon::conditions::LayerGeom* lg,
                              double lx,
                              double ly,
                              double sx,
                              double sy,
                              double sz,
                              SpacePoint& sp) noexcept {
  if (lg == nullptr) {
    sp.x_mm = lx;
    sp.y_mm = ly;
    sp.cov_xx = static_cast<float>(sx * sx);
    sp.cov_yy = static_cast<float>(sy * sy);
    sp.cov_zz = static_cast<float>(sz * sz);
    return;
  }
  const auto& r = lg->rotation_3x3;
  const double lz = lg->z_mm;
  sp.x_mm = r[0] * lx + r[1] * ly + r[2] * lz + lg->alignment_params[0];
  sp.y_mm = r[3] * lx + r[4] * ly + r[5] * lz + lg->alignment_params[1];
  sp.z_mm = r[6] * lx + r[7] * ly + r[8] * lz + lg->alignment_params[2];

  const double vx = sx * sx;
  const double vy = sy * sy;
  const double vz = sz * sz;
  // Sigma_det = R * diag(vx, vy, vz) * R^T
  sp.cov_xx = static_cast<float>(r[0] * r[0] * vx + r[1] * r[1] * vy + r[2] * r[2] * vz);
  sp.cov_xy = static_cast<float>(r[0] * r[3] * vx + r[1] * r[4] * vy + r[2] * r[5] * vz);
  sp.cov_xz = static_cast<float>(r[0] * r[6] * vx + r[1] * r[7] * vy + r[2] * r[8] * vz);
  sp.cov_yy = static_cast<float>(r[3] * r[3] * vx + r[4] * r[4] * vy + r[5] * r[5] * vz);
  sp.cov_yz = static_cast<float>(r[3] * r[6] * vx + r[4] * r[7] * vy + r[5] * r[8] * vz);
  sp.cov_zz = static_cast<float>(r[6] * r[6] * vx + r[7] * r[7] * vy + r[8] * r[8] * vz);
}

}  // namespace

using namespace muon::pipeline;

StageDescriptor PlanarSpacePointBuilder::Describe() const {
  return {
      "PlanarSpacePointBuilder",
      NodeKind::kParallelTransform,
      StageConcurrency::kParallel,
      "Combines X & Y clusters per detector layer into detector-frame SpacePoint3Ds with covariance",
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
  geom_ = conds.geometry;
  max_pairs_per_layer_ = static_cast<std::size_t>(
      std::max<std::int64_t>(1, cfg.params.GetInt("max_pairs_per_layer", 64)));
  enforce_hitrange_ = cfg.params.GetBool("enforce_hitrange", true);
  emit_single_axis_points_ = cfg.params.GetBool("emit_single_axis_points", true);
  default_z_sigma_mm_ = cfg.params.GetDouble("z_sigma_mm", 0.5);
  return events_slot_ != kInvalidSlotId && clusters_slot_ != kInvalidSlotId &&
         sp_slot_ != kInvalidSlotId;
}

bool PlanarSpacePointBuilder::Process(BatchFrame& frame,
                                      StageExecContext& /*ctx*/,
                                      std::string& /*error_out*/) {
  const auto& events = frame.ConstColumn<EventHeader>(events_slot_);
  const auto& clusters = frame.ConstColumn<Cluster1D>(clusters_slot_);
  auto& sp_out = frame.MutableColumn<SpacePoint>(sp_slot_);
  sp_out.clear_keep_capacity();

  const std::size_t n_ev = events.size();
  for (std::size_t ev_i = 0U; ev_i < n_ev; ++ev_i) {
    const auto& ev = events[ev_i];
    sp_out.begin_event();

    struct ClRef {
      std::uint32_t idx;
      const Cluster1D* ptr;
    };
    std::map<std::int8_t, std::pair<std::vector<ClRef>, std::vector<ClRef>>> by_layer;

    if (ev_i < clusters.EventCount()) {
      const auto slice = clusters.event_slice(ev_i);
      const std::uint32_t base_idx =
          (slice.data != nullptr)
              ? static_cast<std::uint32_t>(slice.data - clusters.rows().data())
              : 0U;
      for (std::size_t j = 0U; j < slice.size; ++j) {
        const auto& c = slice[j];
        const std::uint32_t gidx = base_idx + static_cast<std::uint32_t>(j);
        if (c.axis == 'X') {
          by_layer[c.layer].first.push_back({gidx, &c});
        } else if (c.axis == 'Y') {
          by_layer[c.layer].second.push_back({gidx, &c});
        }
      }
    } else {
      for (std::uint32_t j = 0U; j < static_cast<std::uint32_t>(clusters.size()); ++j) {
        const auto& c = clusters[j];
        if (c.event_key != ev.event_key) continue;
        if (c.axis == 'X') by_layer[c.layer].first.push_back({j, &c});
        if (c.axis == 'Y') by_layer[c.layer].second.push_back({j, &c});
      }
    }

    auto sort_desc = [](std::vector<ClRef>& vec) {
      std::sort(vec.begin(), vec.end(), [](const ClRef& a, const ClRef& b) {
        if (a.ptr->total_charge_fc != b.ptr->total_charge_fc) {
          return a.ptr->total_charge_fc > b.ptr->total_charge_fc;
        }
        if (a.ptr->max_sn != b.ptr->max_sn) {
          return a.ptr->max_sn > b.ptr->max_sn;
        }
        return a.ptr->strip_count > b.ptr->strip_count;
      });
    };

    for (auto& [layer, xy] : by_layer) {
      sort_desc(xy.first);
      sort_desc(xy.second);

      const auto* lg = geom_ ? geom_->Layer(layer) : nullptr;
      const double fallback_z = static_cast<double>(layer) * -150.0;

      if (xy.first.empty() || xy.second.empty()) {
        if (!emit_single_axis_points_) {
          continue;
        }
        const bool only_x = !xy.first.empty();
        const auto& single_vec = only_x ? xy.first : xy.second;
        const std::size_t limit = std::min(single_vec.size(), max_pairs_per_layer_);
        for (std::size_t i = 0U; i < limit; ++i) {
          const auto& c = single_vec[i];
          const double lx = only_x ? static_cast<double>(c.ptr->pos_local_mm) : 0.0;
          const double ly = only_x ? 0.0 : static_cast<double>(c.ptr->pos_local_mm);
          if (enforce_hitrange_ && geom_ && lg != nullptr && lg->has_hitrange) {
            if (only_x && (lx < lg->hit_min_x_mm || lx > lg->hit_max_x_mm)) continue;
            if (!only_x && (ly < lg->hit_min_y_mm || ly > lg->hit_max_y_mm)) continue;
          }
          const double sigma_c =
              (c.ptr->pos_sigma_mm > 0.0f) ? static_cast<double>(c.ptr->pos_sigma_mm) : 0.46;
          SpacePoint sp;
          sp.event_key = ev.event_key;
          sp.trigger_id = ev.trigger_id;
          sp.time_ns = ev.t0_ns;
          sp.sigma_t_ns = 8.0f;
          sp.charge_fc = c.ptr->total_charge_fc;
          sp.layer = layer;
          sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
          sp.z_mm = lg ? lg->z_mm : fallback_z;
          if (only_x) {
            sp.x_cluster = OneToOne<Cluster1D>{c.idx};
            sp.x_charge_fc = c.ptr->total_charge_fc;
            sp.x_cluster_size = c.ptr->strip_count;
            sp.quality_flags = kSpacePointSingleAxisX;
            ApplyLayerRotationAndCov(lg, lx, 0.0, sigma_c, 1000.0, default_z_sigma_mm_, sp);
          } else {
            sp.y_cluster = OneToOne<Cluster1D>{c.idx};
            sp.y_charge_fc = c.ptr->total_charge_fc;
            sp.y_cluster_size = c.ptr->strip_count;
            sp.quality_flags = kSpacePointSingleAxisY;
            ApplyLayerRotationAndCov(lg, 0.0, ly, 1000.0, sigma_c, default_z_sigma_mm_, sp);
          }
          sp_out.push_back(sp);
        }
        continue;
      }

      // Balanced diagonal traversal over (ix, iy) sorted by (ix + iy, |ix - iy|).
      const std::size_t nx = xy.first.size();
      const std::size_t ny = xy.second.size();
      std::size_t emitted = 0U;
      for (std::size_t diag = 0U; diag <= nx + ny - 2U && emitted < max_pairs_per_layer_; ++diag) {
        std::vector<std::pair<std::size_t, std::size_t>> pairs;
        const std::size_t ix_lo = (diag >= ny) ? (diag - ny + 1U) : 0U;
        const std::size_t ix_hi = std::min(diag, nx - 1U);
        for (std::size_t ix = ix_lo; ix <= ix_hi; ++ix) {
          pairs.emplace_back(ix, diag - ix);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
          const std::size_t da = (a.first > a.second) ? (a.first - a.second) : (a.second - a.first);
          const std::size_t db = (b.first > b.second) ? (b.first - b.second) : (b.second - b.first);
          if (da != db) return da < db;
          return a.first < b.first;
        });

        for (const auto& [ix, iy] : pairs) {
          if (emitted >= max_pairs_per_layer_) {
            break;
          }
          const auto& xc = xy.first[ix];
          const auto& yc = xy.second[iy];
          const double lx = static_cast<double>(xc.ptr->pos_local_mm);
          const double ly = static_cast<double>(yc.ptr->pos_local_mm);
          if (enforce_hitrange_ && geom_ && !geom_->WithinFiducialHitRange(layer, lx, ly)) {
            continue;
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
          sp.z_mm = lg ? lg->z_mm : fallback_z;
          sp.x_charge_fc = xc.ptr->total_charge_fc;
          sp.y_charge_fc = yc.ptr->total_charge_fc;
          sp.charge_fc = sp.x_charge_fc + sp.y_charge_fc;
          sp.x_cluster_size = xc.ptr->strip_count;
          sp.y_cluster_size = yc.ptr->strip_count;
          sp.layer = layer;
          sp.subdet_kind = static_cast<std::uint8_t>(SubdetKind::kPlanarStrip);
          sp.time_ns = ev.t0_ns;
          sp.sigma_t_ns = 8.0f;
          ApplyLayerRotationAndCov(lg, lx, ly, sx, sy, default_z_sigma_mm_, sp);
          sp_out.push_back(sp);
          ++emitted;
        }
      }
    }
    sp_out.end_event();
  }
  return true;
}

void RegisterPlanarSpacePointBuilderStage() {
  auto& reg = StageRegistry::Instance();
  reg.RegisterType<PlanarSpacePointBuilder>();
  reg.Register("LayerSpacePointBuilder",
               []() -> std::unique_ptr<IStage> {
                 return std::make_unique<PlanarSpacePointBuilder>();
               });
}

}  // namespace muon::recon
