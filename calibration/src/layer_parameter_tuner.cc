#include "muon/calibration/layer_parameter_tuner.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <vector>

#include "muon/conditions/conditions_store.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/pipeline_compiler.hh"

namespace muon::calib {

namespace {

using namespace muon::edm;
using namespace muon::pipeline;

double ComputeMedian(std::vector<double> vals) {
  if (vals.empty()) return 0.0;
  const std::size_t mid = vals.size() / 2U;
  std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
  return vals[mid];
}

double ComputeMadSigma(const std::vector<double>& vals) {
  if (vals.size() < 5U) return 1.0;
  const double med = ComputeMedian(vals);
  std::vector<double> abs_dev;
  abs_dev.reserve(vals.size());
  for (double v : vals) {
    abs_dev.push_back(std::fabs(v - med));
  }
  return 1.4826 * ComputeMedian(std::move(abs_dev));
}

double TagProbeMatchRadiusMm(const muon::conditions::DetectorGeometry* geom,
                             std::size_t layer) noexcept {
  if (geom == nullptr || layer >= geom->layer_count()) return 15.0;
  const auto& lg = geom->layers()[layer];
  const double pitch = std::max(0.05, std::max(lg.x_plane.width_mm, lg.y_plane.width_mm));
  const double min_size = std::max(20.0, std::min(lg.size_x_mm, lg.size_y_mm));
  return std::clamp(10.0 * pitch, 4.0, std::min(15.0, 0.08 * min_size));
}

const SpacePoint* SelectCleanTagPoint(const std::vector<const SpacePoint*>& cands,
                                      const muon::conditions::DetectorGeometry* geom,
                                      std::size_t layer) noexcept {
  if (cands.empty()) return nullptr;
  bool has_charge = false;
  for (const SpacePoint* sp : cands) {
    if (sp != nullptr && (sp->x_charge_fc + sp->y_charge_fc) > 0.0f) {
      has_charge = true;
      break;
    }
  }
  if (!has_charge) {
    return (cands.size() == 1U) ? cands[0] : nullptr;
  }
  double q_mpv = 45.0;
  if (geom != nullptr && layer < geom->layer_count() && geom->layers()[layer].mpv_charge_fc > 0.0) {
    q_mpv = geom->layers()[layer].mpv_charge_fc;
  }
  const SpacePoint* best = nullptr;
  double best_q = 0.0;
  double second_q = 0.0;
  std::size_t clean_count = 0U;
  for (const SpacePoint* sp : cands) {
    if (sp == nullptr) continue;
    const double qx = static_cast<double>(sp->x_charge_fc);
    const double qy = static_cast<double>(sp->y_charge_fc);
    const double qsum = qx + qy;
    if (std::min(qx, qy) < 0.30 * q_mpv || qsum < 0.90 * q_mpv) continue;
    if (qsum > 1e-6 && (std::fabs(qx - qy) / qsum) > 0.65) continue;
    ++clean_count;
    if (qsum > best_q) {
      second_q = best_q;
      best_q = qsum;
      best = sp;
    } else if (qsum > second_q) {
      second_q = qsum;
    }
  }
  if (clean_count == 1U) return best;
  if (clean_count >= 2U && clean_count <= 4U && best_q >= 2.0 * second_q) return best;
  return nullptr;
}

class TuningCollectorSink final : public IDataSink {
 public:
  explicit TuningCollectorSink(std::shared_ptr<const muon::conditions::DetectorGeometry> geom)
      : geom_(std::move(geom)) {
    const std::size_t nl = geom_ ? geom_->layer_count() : 3U;
    layer_x_min.assign(nl, 1e9);
    layer_x_max.assign(nl, -1e9);
    layer_y_min.assign(nl, 1e9);
    layer_y_max.assign(nl, -1e9);
    layer_charges_fc.resize(nl);
    layer_pulls_x.resize(nl);
    layer_pulls_y.resize(nl);
    tp_tags_2d.assign(nl, 0U);
    tp_hits_2d.assign(nl, 0U);
    tp_sb_2d.assign(nl, 0U);
  }

  std::string_view Name() const noexcept override { return "tuning_collector"; }

  bool Open(const BatchSchema& schema, std::string& error_out) override {
    sp_slot_ = schema.FindSlot("spacepoints");
    tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == kInvalidSlotId) {
      tracks_slot_ = schema.FindSlot("tracks.world");
    }
    events_slot_ = schema.FindSlot("events");
    hits_slot_ = schema.FindSlot("hits");
    clusters_slot_ = schema.FindSlot("event.clusters");
    if (clusters_slot_ == kInvalidSlotId) {
      clusters_slot_ = schema.FindSlot("clusters");
    }
    if (sp_slot_ == kInvalidSlotId || tracks_slot_ == kInvalidSlotId) {
      error_out = "TuningCollectorSink requires 'spacepoints' and 'tracks' columns";
      return false;
    }
    return true;
  }

  bool Consume(const BatchFrame& frame, std::string& /*error_out*/) override {
    if (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_)) {
      events_seen += frame.ConstColumn<EventHeader>(events_slot_).size();
    }
    if (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
      const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
      for (const auto& h : hits.rows()) {
        if (geom_ && !geom_->IsTrackerLayer(h.layer)) continue;
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.layer)) << 24U) |
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.axis)) << 16U) |
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(std::max<int>(0, h.strip)));
        ++strip_counts[key];
      }
    } else if (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
      const auto& cls = frame.ConstColumn<Cluster1D>(clusters_slot_);
      for (const auto& c : cls.rows()) {
        if (geom_ && !geom_->IsTrackerLayer(c.layer)) continue;
        const int strip = std::max(0, static_cast<int>(std::lround(c.centroid_strip)));
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(c.layer)) << 24U) |
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(c.axis)) << 16U) |
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(strip));
        ++strip_counts[key];
      }
    }
    if (!frame.SlotWritten(sp_slot_) || !frame.SlotWritten(tracks_slot_)) {
      return true;
    }
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    const std::size_t nl = layer_charges_fc.size();
    tracks_seen += tr_tbl.size();

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> by_ev;
    by_ev.reserve(sp_tbl.size() / 3U + 16U);
    for (const auto& sp : sp_tbl.rows()) {
      if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                               kSpacePoint1DProjected)) != 0U) {
        continue;
      }
      if (sp.layer < 0 || static_cast<std::size_t>(sp.layer) >= nl) continue;
      by_ev[sp.event_key].push_back(&sp);
    }

    // Unbiased N-layer 2D Tag-and-Probe inside calib_core_box_mm:
    if (nl >= 3U) {
      for (const auto& [_, sps] : by_ev) {
        std::vector<std::vector<const SpacePoint*>> by_l(nl);
        for (const SpacePoint* p : sps) {
          by_l[static_cast<std::size_t>(p->layer)].push_back(p);
        }
        for (std::size_t probe = 0U; probe < nl; ++probe) {
          if (geom_ && geom_->IsDisabledLayer(static_cast<std::int8_t>(probe))) continue;
          std::vector<const SpacePoint*> tag_pts;
          bool clean = true;
          for (std::size_t l = 0U; l < nl; ++l) {
            if (l == probe) continue;
            // Tag strictly on active tracker layers (never require DUT or disabled layer).
            if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
            const SpacePoint* tag = SelectCleanTagPoint(by_l[l], geom_.get(), l);
            if (tag == nullptr) {
              clean = false;
              break;
            }
            tag_pts.push_back(tag);
          }
          if (!clean || tag_pts.size() < 2U) continue;
          double sz = 0.0, szz = 0.0, sx = 0.0, szx = 0.0, sy = 0.0, szy = 0.0;
          const double inv_n = 1.0 / static_cast<double>(tag_pts.size());
          for (const SpacePoint* tp : tag_pts) {
            sz += tp->z_mm;
            szz += tp->z_mm * tp->z_mm;
            sx += tp->x_mm;
            szx += tp->z_mm * tp->x_mm;
            sy += tp->y_mm;
            szy += tp->z_mm * tp->y_mm;
          }
          const double zb = sz * inv_n;
          const double den = szz - sz * zb;
          if (std::fabs(den) < 1.0) continue;
          const double kx = (szx - zb * sx) / den;
          const double ky = (szy - zb * sy) / den;
          const double zp = (geom_ && probe < geom_->layer_count()) ? geom_->layers()[probe].z_mm : 0.0;
          const double px = sx * inv_n + kx * (zp - zb);
          const double py = sy * inv_n + ky * (zp - zb);
          if (geom_ && probe < geom_->layer_count()) {
            double lx = px, ly = py;
            geom_->GlobalToLocalMm(static_cast<int>(probe), px, py, lx, ly);
            if (!geom_->WithinCalibCoreBox(static_cast<int>(probe), lx, ly)) continue;
          }
          ++tp_tags_2d[probe];
          const double match_r = TagProbeMatchRadiusMm(geom_.get(), probe);
          const double sb_in = 2.0 * match_r;
          const double sb_out = 4.0 * match_r;
          bool hit = false, sb = false;
          for (const SpacePoint* cand : by_l[probe]) {
            const double dr = std::hypot(cand->x_mm - px, cand->y_mm - py);
            if (dr <= match_r) hit = true;
            if (dr >= sb_in && dr <= sb_out) sb = true;
          }
          if (hit) ++tp_hits_2d[probe];
          if (sb) ++tp_sb_2d[probe];
        }
      }
    }

    for (const auto& tr : tr_tbl.rows()) {
      if (!IsTrackFullPlane(tr.quality_flags)) continue;
      if (tr.frame_id != kTrackFrameDetector) continue;
      const auto it = by_ev.find(tr.event_key);
      const bool has_non_tracker =
          geom_ && (geom_->HasDutLayers() || geom_->HasDisabledLayers());
      const std::size_t min_pts = has_non_tracker ? geom_->TrackerLayerCount() : nl;
      if (it == by_ev.end() || it->second.size() < min_pts) continue;

      // Strictly select the single closest 2D SpacePoint inlier per layer (matching track fitter).
      std::vector<const SpacePoint*> chosen(nl, nullptr);
      std::vector<double> best_d2(nl, 25.0);
      for (const SpacePoint* sp : it->second) {
        const auto l = static_cast<std::size_t>(sp->layer);
        if (geom_ && geom_->IsDisabledLayer(sp->layer)) continue;
        const bool is_dut = geom_ && geom_->IsDutLayer(sp->layer);
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
        const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
        const double d2 = rx * rx + ry * ry;
        const double lim_d2 = is_dut ? 225.0 : 25.0;
        if (d2 < std::min(best_d2[l], lim_d2)) {
          best_d2[l] = d2;
          chosen[l] = sp;
        }
      }
      bool complete = true;
      for (std::size_t l = 0U; l < nl; ++l) {
        if (geom_ && !geom_->IsTrackerLayer(static_cast<std::int8_t>(l))) continue;
        if (chosen[l] == nullptr) {
          complete = false;
          break;
        }
      }
      if (!complete) continue;
      ++full_tracks_seen;
      if (tr.theta_deg < 2.0) {
        ++vertical_tracks_seen;
      }

      for (std::size_t l = 0U; l < nl; ++l) {
        const SpacePoint* sp = chosen[l];
        if (sp == nullptr) continue;
        const bool is_dut = geom_ && geom_->IsDutLayer(static_cast<std::int8_t>(l));
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double px = tr.x0_mm + tr.kx * dz;
        const double py = tr.y0_mm + tr.ky * dz;
        const double rx = sp->x_mm - px;
        const double ry = sp->y_mm - py;

        double lx = sp->x_mm;
        double ly = sp->y_mm;
        if (geom_) {
          geom_->GlobalToLocalMm(sp->layer, sp->x_mm, sp->y_mm, lx, ly);
        }
        // T1: empirical live readout envelope from clean full-plane tracks
        layer_x_min[l] = std::min(layer_x_min[l], lx);
        layer_x_max[l] = std::max(layer_x_max[l], lx);
        layer_y_min[l] = std::min(layer_y_min[l], ly);
        layer_y_max[l] = std::max(layer_y_max[l], ly);

        // T2 & T3 inside calib_core_box_mm (or fiducial_box_mm for DUT shadowed by smaller tracker)
        const bool in_core = !geom_ || (is_dut ? geom_->WithinFiducialHitRange(sp->layer, lx, ly)
                                               : geom_->WithinCalibCoreBox(sp->layer, lx, ly));
        if (!in_core) continue;

        const double sec_t = std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
        if (sp->x_charge_fc > 5.0f && sp->y_charge_fc > 5.0f &&
            layer_charges_fc[l].size() < 20000U) {
          layer_charges_fc[l].push_back(
              0.5 * (static_cast<double>(sp->x_charge_fc) + static_cast<double>(sp->y_charge_fc)) /
              sec_t);
        }

        // Exact algebraic studentized residual pull:
        //   tracker layer (in fit):  r / sqrt(sigma_eff^2 - h C_tau h^T)
        //   DUT layer (out of fit):  r / sqrt(sigma_eff^2 + h C_tau h^T)
        double drift_c = 0.58;
        double s_mcs = 0.15;
        if (geom_) {
          if (const auto* lg = geom_->Layer(sp->layer)) {
            if (lg->drift_broadening_mm_per_slope > 0.0) {
              drift_c = lg->drift_broadening_mm_per_slope;
            } else {
              drift_c = 0.116 * std::max(1.0, lg->drift_gap_mm);
            }
            s_mcs = std::max(0.0, lg->mcs_sigma_mm);
          }
        }
        const double z = sp->z_mm - tr.ref_z_mm;
        const double var_fit_x =
            tr.cov_x0_x0 + 2.0 * z * tr.cov_x0_kx + z * z * tr.cov_kx_kx;
        const double var_fit_y =
            tr.cov_y0_y0 + 2.0 * z * tr.cov_y0_ky + z * z * tr.cov_ky_ky;
        const double var_mx =
            static_cast<double>(sp->cov_xx) + s_mcs * s_mcs +
            tr.kx * tr.kx * (static_cast<double>(sp->cov_zz) + drift_c * drift_c) -
            2.0 * tr.kx * static_cast<double>(sp->cov_xz);
        const double var_my =
            static_cast<double>(sp->cov_yy) + s_mcs * s_mcs +
            tr.ky * tr.ky * (static_cast<double>(sp->cov_zz) + drift_c * drift_c) -
            2.0 * tr.ky * static_cast<double>(sp->cov_yz);
        const double denom_x = is_dut ? (var_mx + var_fit_x) : (var_mx - var_fit_x);
        const double denom_y = is_dut ? (var_my + var_fit_y) : (var_my - var_fit_y);
        if (denom_x > 1e-3 && layer_pulls_x[l].size() < 20000U) {
          layer_pulls_x[l].push_back(rx / std::sqrt(denom_x));
        }
        if (denom_y > 1e-3 && layer_pulls_y[l].size() < 20000U) {
          layer_pulls_y[l].push_back(ry / std::sqrt(denom_y));
        }
      }
    }
    return true;
  }

  bool Close(std::string& /*error_out*/) override { return true; }

  std::uint64_t events_seen{0U};
  std::uint64_t tracks_seen{0U};
  std::uint64_t full_tracks_seen{0U};
  std::uint64_t vertical_tracks_seen{0U};
  std::unordered_map<std::uint64_t, std::uint64_t> strip_counts{};
  std::vector<double> layer_x_min{};
  std::vector<double> layer_x_max{};
  std::vector<double> layer_y_min{};
  std::vector<double> layer_y_max{};
  std::vector<std::vector<double>> layer_charges_fc{};
  std::vector<std::vector<double>> layer_pulls_x{};
  std::vector<std::vector<double>> layer_pulls_y{};
  std::vector<std::uint64_t> tp_tags_2d{};
  std::vector<std::uint64_t> tp_hits_2d{};
  std::vector<std::uint64_t> tp_sb_2d{};

 private:
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_;
  SlotId events_slot_{kInvalidSlotId};
  SlotId hits_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
};

}  // namespace

LayerTuningReport RunOfflineLayerParameterTuning(const LayerTuningOptions& opts) {
  LayerTuningReport rep{};
  if (opts.input_files.empty()) {
    rep.error = "RunOfflineLayerParameterTuning requires at least one cosmic input file";
    return rep;
  }

  PipelineConfig base_cfg;
  std::string err;
  if (!LoadPipelineConfigFromToml(opts.config_path, base_cfg, err)) {
    rep.error = "failed loading tuning pipeline config '" + opts.config_path + "': " + err;
    return rep;
  }

  // T1: Run unconstrained (enforce_hitrange=false) so empirical live edges are observable.
  for (auto& st : base_cfg.stages) {
    if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
      st.params.Set("enforce_hitrange", "false");
    }
  }

  std::shared_ptr<const muon::conditions::DetectorGeometry> geom;
  std::shared_ptr<const muon::conditions::LayerTuningProfilePayload> active_tuning;
  std::shared_ptr<TuningCollectorSink> collector;

  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = base_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const auto ext = std::filesystem::path(fpath).extension().string();
      cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    if (!opts.site_config_dir.empty()) cfg.conditions.site_config_dir = opts.site_config_dir;
    if (!opts.detector_model.empty()) {
      cfg.conditions.detector_model = opts.detector_model;
      if (opts.site_config_dir.empty()) cfg.conditions.site_config_dir.clear();
    }
    if (!opts.conditions_db_dir.empty()) cfg.conditions.conditions_db_path = opts.conditions_db_dir;
    if (!opts.dut_layers.empty()) cfg.conditions.dut_layers = opts.dut_layers;
    if (!opts.disabled_layers.empty()) cfg.conditions.disabled_layers = opts.disabled_layers;
    if (!opts.hot_mask_spec.empty()) cfg.conditions.hot_mask_spec = opts.hot_mask_spec;
    if (opts.hot_strip_occupancy_limit > 0.0) {
      cfg.conditions.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
    }
    if (!opts.clip_box.empty()) cfg.conditions.clip_box = opts.clip_box;
    if (opts.has_mount_rotation_deg) {
      cfg.conditions.has_mount_rotation_deg = true;
      cfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
    }

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, err)) {
      rep.error = "tuning pipeline compile failed on '" + fpath + "': " + err;
      return rep;
    }
    if (!geom) {
      geom = pipe->resolved_conditions().geometry;
      active_tuning = pipe->resolved_conditions().layer_tuning;
      collector = std::make_shared<TuningCollectorSink>(geom);
    }
    if (opts.source_factory && !pipe->config().sources.empty()) {
      auto src = opts.source_factory(pipe->config().sources[0], err);
      if (!src || !pipe->AttachSource(pipe->config().sources[0].id, src, err)) {
        rep.error = "failed attaching tuning source for '" + fpath + "': " + err;
        return rep;
      }
    }
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    if (!pipe->AttachSink(out_id, collector, err) || !pipe->Run(err)) {
      rep.error = "tuning pipeline run failed on '" + fpath + "': " + err;
      return rep;
    }
  }

  if (!geom || !collector) {
    rep.error = "failed to resolve geometry or collect tuning statistics";
    return rep;
  }

  rep.payload = muon::conditions::MakeDefaultLayerTuningProfile(*geom);
  rep.payload.profile_id = opts.profile_id;
  rep.payload.tuning_dataset_id = std::filesystem::path(opts.input_files.front()).filename().string();
  rep.payload.tracks_evaluated = collector->full_tracks_seen;
  rep.payload.scorer_mode = opts.scorer_mode;

  for (std::size_t l = 0U; l < rep.payload.layers.size(); ++l) {
    auto& e = rep.payload.layers[l];
    double old_scale = 1.0;
    double old_mcs = e.mcs_sigma_mm;
    double old_drift = (e.drift_broadening_mm_per_slope > 0.0)
                           ? e.drift_broadening_mm_per_slope
                           : (0.116 * std::max(1.0, e.drift_gap_mm));
    if (active_tuning) {
      if (const auto* prev = active_tuning->FindLayer(e.layer)) {
        if (prev->pos_sigma_scale > 0.0) old_scale = prev->pos_sigma_scale;
        if (prev->mcs_sigma_mm >= 0.0) old_mcs = prev->mcs_sigma_mm;
        if (prev->drift_broadening_mm_per_slope > 0.0) {
          old_drift = prev->drift_broadening_mm_per_slope;
        }
      }
    }
    // T1: empirical readout & fiducial bounds (preserving physical active readout envelope unless
    // >= 4 strips of outer edge are genuinely dead).
    // Mixed-aperture guard: NEVER trim un-illuminated outer strips on a DUT layer or on any layer
    // shadowed by a smaller-aperture reference telescope!
    bool aperture_shadowed = geom->IsDutLayer(e.layer);
    if (!aperture_shadowed && geom->layer_count() >= 2U) {
      const auto* lg = geom->Layer(e.layer);
      if (lg != nullptr) {
        double min_sx = lg->size_x_mm;
        double min_sy = lg->size_y_mm;
        for (const auto& other : geom->layers()) {
          min_sx = std::min(min_sx, other.size_x_mm);
          min_sy = std::min(min_sy, other.size_y_mm);
        }
        if (lg->size_x_mm > min_sx * 1.15 || lg->size_y_mm > min_sy * 1.15) {
          aperture_shadowed = true;
        }
      }
    }
    if (!aperture_shadowed && collector->full_tracks_seen >= 30U &&
        collector->layer_x_max[l] > collector->layer_x_min[l] &&
        collector->layer_y_max[l] > collector->layer_y_min[l]) {
      const double pad = 0.5 * e.pitch_mm;
      const double dead_margin = 4.0 * e.pitch_mm;
      const auto& def_ro = e.readout_box_mm;
      const double rx_min = (collector->layer_x_min[l] - def_ro.min_x_mm > dead_margin)
                                ? (collector->layer_x_min[l] - pad)
                                : def_ro.min_x_mm;
      const double rx_max = (def_ro.max_x_mm - collector->layer_x_max[l] > dead_margin)
                                ? (collector->layer_x_max[l] + pad)
                                : def_ro.max_x_mm;
      const double ry_min = (collector->layer_y_min[l] - def_ro.min_y_mm > dead_margin)
                                ? (collector->layer_y_min[l] - pad)
                                : def_ro.min_y_mm;
      const double ry_max = (def_ro.max_y_mm - collector->layer_y_max[l] > dead_margin)
                                ? (collector->layer_y_max[l] + pad)
                                : def_ro.max_y_mm;
      e.has_readout_box = true;
      e.readout_box_mm = {rx_min, rx_max, ry_min, ry_max};
      const double fid_inset = std::max(1.5 * e.pitch_mm, 0.5 * e.drift_gap_mm);
      e.has_fiducial_box = true;
      e.fiducial_box_mm = {rx_min + fid_inset, rx_max - fid_inset, ry_min + fid_inset,
                           ry_max - fid_inset};
      const double min_span = std::min(rx_max - rx_min, ry_max - ry_min);
      const double core_inset =
          std::min(0.15 * min_span, std::max(15.0, 3.0 * e.drift_gap_mm));
      e.has_calib_core_box = true;
      e.calib_core_box_mm = {
          std::min(0.0, e.fiducial_box_mm.min_x_mm + core_inset),
          std::max(0.0, e.fiducial_box_mm.max_x_mm - core_inset),
          std::min(0.0, e.fiducial_box_mm.min_y_mm + core_inset),
          std::max(0.0, e.fiducial_box_mm.max_y_mm - core_inset),
      };
    }
    // Unbiased sideband-subtracted 2D Tag-and-Probe efficiency:
    if (l < collector->tp_tags_2d.size() && collector->tp_tags_2d[l] > 0U) {
      constexpr double kAreaRatio2D = (15.0 * 15.0) / (60.0 * 60.0 - 30.0 * 30.0);
      const double raw = static_cast<double>(collector->tp_hits_2d[l]) /
                         static_cast<double>(collector->tp_tags_2d[l]);
      const double acc = std::clamp(kAreaRatio2D * static_cast<double>(collector->tp_sb_2d[l]) /
                                        static_cast<double>(collector->tp_tags_2d[l]),
                                    0.0, 0.99);
      const double net = std::clamp((raw - acc) / std::max(1e-6, 1.0 - acc), 0.0, 1.0);
      e.tag_probe_eff_x = net;
      e.tag_probe_eff_y = net;
    }
    // T2: Landau MPV proxy (median / 1.18 for Landau peak-to-median ratio)
    if (collector->layer_charges_fc[l].size() >= 20U) {
      const double med_q = ComputeMedian(collector->layer_charges_fc[l]);
      e.mpv_charge_fc = std::clamp(med_q / 1.18, 10.0, 300.0);
    }
    // T3: studentized pull sigma_MAD -> idempotently calibrate pos_sigma_scale
    if (collector->layer_pulls_x[l].size() >= 20U) {
      e.loo_pull_mad_x = ComputeMadSigma(collector->layer_pulls_x[l]);
    }
    if (collector->layer_pulls_y[l].size() >= 20U) {
      e.loo_pull_mad_y = ComputeMadSigma(collector->layer_pulls_y[l]);
    }
    if (collector->layer_pulls_x[l].size() >= 20U && collector->layer_pulls_y[l].size() >= 20U) {
      const double avg_mad = 0.5 * (e.loo_pull_mad_x + e.loo_pull_mad_y);
      e.pos_sigma_scale = std::clamp(old_scale * avg_mad, 0.25, 3.0);
      e.mcs_sigma_mm = std::clamp(old_mcs * avg_mad, 0.02, 0.60);
      e.drift_broadening_mm_per_slope = std::clamp(old_drift * avg_mad, 0.05, 1.80);
    }
  }

  // Self-consistent T3 second pass when initial pull MAD deviates >15% from unity (accounts for
  // nonlinear coupling between pos_sigma_scale, track covariance, and unscaled Z variance).
  double max_mad_dev = 0.0;
  for (const auto& e : rep.payload.layers) {
    if (e.loo_pull_mad_x > 0.0) max_mad_dev = std::max(max_mad_dev, std::fabs(e.loo_pull_mad_x - 1.0));
    if (e.loo_pull_mad_y > 0.0) max_mad_dev = std::max(max_mad_dev, std::fabs(e.loo_pull_mad_y - 1.0));
  }
  if (max_mad_dev > 0.15 && collector->full_tracks_seen >= 30U) {
    auto tuned_ptr =
        std::make_shared<const muon::conditions::LayerTuningProfilePayload>(rep.payload);
    auto refine_geom =
        std::make_shared<const muon::conditions::DetectorGeometry>(geom->WithLayerTuning(rep.payload));
    auto refine_collector = std::make_shared<TuningCollectorSink>(refine_geom);
    PipelineConfig ref_base = base_cfg;
    for (auto& st : ref_base.stages) {
      if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
        st.params.Set("enforce_hitrange", "true");
      }
    }
    bool ref_ok = true;
    for (const auto& fpath : opts.input_files) {
      PipelineConfig rcfg = ref_base;
      if (!rcfg.sources.empty()) {
        rcfg.sources[0].path = fpath;
        const auto ext = std::filesystem::path(fpath).extension().string();
        rcfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
      }
      if (!opts.site_config_dir.empty()) rcfg.conditions.site_config_dir = opts.site_config_dir;
      if (!opts.detector_model.empty()) {
        rcfg.conditions.detector_model = opts.detector_model;
        if (opts.site_config_dir.empty()) rcfg.conditions.site_config_dir.clear();
      }
      if (!opts.conditions_db_dir.empty()) rcfg.conditions.conditions_db_path = opts.conditions_db_dir;
      if (!opts.dut_layers.empty()) rcfg.conditions.dut_layers = opts.dut_layers;
      if (!opts.disabled_layers.empty()) rcfg.conditions.disabled_layers = opts.disabled_layers;
      if (!opts.hot_mask_spec.empty()) rcfg.conditions.hot_mask_spec = opts.hot_mask_spec;
      if (opts.hot_strip_occupancy_limit > 0.0) {
        rcfg.conditions.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
      }
      if (!opts.clip_box.empty()) rcfg.conditions.clip_box = opts.clip_box;
      if (opts.has_mount_rotation_deg) {
        rcfg.conditions.has_mount_rotation_deg = true;
        rcfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
      }
      rcfg.conditions.layer_tuning = tuned_ptr;
      CompileOptions copts{};
      copts.until_stage = "track_fitter";
      std::unique_ptr<CompiledPipeline> rpipe;
      if (!PipelineCompiler::Compile(rcfg, copts, rpipe, err)) {
        ref_ok = false;
        break;
      }
      if (opts.source_factory && !rpipe->config().sources.empty()) {
        auto src = opts.source_factory(rpipe->config().sources[0], err);
        if (!src || !rpipe->AttachSource(rpipe->config().sources[0].id, src, err)) {
          ref_ok = false;
          break;
        }
      }
      const std::string out_id =
          rpipe->config().outputs.empty() ? std::string("default") : rpipe->config().outputs[0].id;
      if (!rpipe->AttachSink(out_id, refine_collector, err) || !rpipe->Run(err)) {
        ref_ok = false;
        break;
      }
    }
    if (ref_ok && refine_collector->full_tracks_seen >= 30U) {
      for (std::size_t l = 0U; l < rep.payload.layers.size(); ++l) {
        auto& e = rep.payload.layers[l];
        if (refine_collector->layer_pulls_x[l].size() >= 20U &&
            refine_collector->layer_pulls_y[l].size() >= 20U) {
          const double mx = ComputeMadSigma(refine_collector->layer_pulls_x[l]);
          const double my = ComputeMadSigma(refine_collector->layer_pulls_y[l]);
          const double avg2 = 0.5 * (mx + my);
          e.pos_sigma_scale = std::clamp(e.pos_sigma_scale * avg2, 0.25, 3.0);
          e.mcs_sigma_mm = std::clamp(e.mcs_sigma_mm * avg2, 0.02, 0.60);
          e.drift_broadening_mm_per_slope =
              std::clamp(e.drift_broadening_mm_per_slope * avg2, 0.05, 1.80);
          e.loo_pull_mad_x = mx / std::max(0.25, avg2);
          e.loo_pull_mad_y = my / std::max(0.25, avg2);
        }
      }
    }
  }

  // T4: Optional HV-off / negative-control fake-track audit (evaluated WITH the newly tuned profile!)
  if (!opts.negative_control_files.empty()) {
    auto neg_collector = std::make_shared<TuningCollectorSink>(geom);
    auto tuned_ptr = std::make_shared<const muon::conditions::LayerTuningProfilePayload>(rep.payload);
    PipelineConfig neg_base = base_cfg;
    for (auto& st : neg_base.stages) {
      if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
        st.params.Set("enforce_hitrange", "true");
      }
    }
    for (const auto& nf : opts.negative_control_files) {
      PipelineConfig ncfg = neg_base;
      if (!ncfg.sources.empty()) {
        ncfg.sources[0].path = nf;
        const auto ext = std::filesystem::path(nf).extension().string();
        ncfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
      }
      if (!opts.site_config_dir.empty()) ncfg.conditions.site_config_dir = opts.site_config_dir;
      if (!opts.detector_model.empty()) {
        ncfg.conditions.detector_model = opts.detector_model;
        if (opts.site_config_dir.empty()) ncfg.conditions.site_config_dir.clear();
      }
      if (!opts.conditions_db_dir.empty()) ncfg.conditions.conditions_db_path = opts.conditions_db_dir;
      if (!opts.dut_layers.empty()) ncfg.conditions.dut_layers = opts.dut_layers;
      if (!opts.disabled_layers.empty()) ncfg.conditions.disabled_layers = opts.disabled_layers;
      if (!opts.hot_mask_spec.empty()) ncfg.conditions.hot_mask_spec = opts.hot_mask_spec;
      if (opts.hot_strip_occupancy_limit > 0.0) {
        ncfg.conditions.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
      }
      if (!opts.clip_box.empty()) ncfg.conditions.clip_box = opts.clip_box;
      if (opts.has_mount_rotation_deg) {
        ncfg.conditions.has_mount_rotation_deg = true;
        ncfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
      }
      ncfg.conditions.layer_tuning = tuned_ptr;
      CompileOptions copts{};
      copts.until_stage = "track_fitter";
      std::unique_ptr<CompiledPipeline> npipe;
      if (PipelineCompiler::Compile(ncfg, copts, npipe, err)) {
        bool src_ok = true;
        if (opts.source_factory && !npipe->config().sources.empty()) {
          auto src = opts.source_factory(npipe->config().sources[0], err);
          src_ok = src && npipe->AttachSource(npipe->config().sources[0].id, src, err);
        }
        const std::string out_id =
            npipe->config().outputs.empty() ? std::string("default") : npipe->config().outputs[0].id;
        if (src_ok && npipe->AttachSink(out_id, neg_collector, err)) {
          (void)npipe->Run(err);
        }
      }
    }
    rep.neg_control_events = neg_collector->events_seen;
    rep.neg_control_fake_tracks = neg_collector->tracks_seen;
  }

  // T5: Intrinsic data-health & negative-control qualification gate
  std::uint64_t max_strip_cnt = 0U;
  for (const auto& [_, cnt] : collector->strip_counts) {
    if (cnt > max_strip_cnt) max_strip_cnt = cnt;
  }
  rep.top_strip_occupancy =
      (collector->events_seen > 0U)
          ? (static_cast<double>(max_strip_cnt) / static_cast<double>(collector->events_seen))
          : 0.0;
  rep.vertical_spike_fraction =
      (collector->full_tracks_seen > 0U)
          ? (static_cast<double>(collector->vertical_tracks_seen) /
             static_cast<double>(collector->full_tracks_seen))
          : 0.0;

  double min_tracker_eff = 1.0;
  bool has_tracker_eff = false;
  for (std::size_t l = 0U; l < rep.payload.layers.size(); ++l) {
    const auto& e = rep.payload.layers[l];
    if (!geom->IsTrackerLayer(e.layer)) continue;
    if (l < collector->tp_tags_2d.size() && collector->tp_tags_2d[l] >= opts.min_tag_probe_tags) {
      has_tracker_eff = true;
      min_tracker_eff = std::min(min_tracker_eff, e.tag_probe_eff_x);
    }
  }
  rep.min_tracker_tag_probe_eff = has_tracker_eff ? min_tracker_eff : 1.0;

  const bool stats_ok = (collector->full_tracks_seen >= opts.min_tracks_for_qualification);
  const bool neg_ok = (rep.neg_control_events == 0U) ||
                      (static_cast<double>(rep.neg_control_fake_tracks) /
                           static_cast<double>(std::max<std::uint64_t>(1U, rep.neg_control_events)) <
                       0.005);
  const bool hot_strip_ok =
      (opts.max_top_strip_occupancy <= 0.0) || (collector->events_seen < 50U) ||
      (rep.top_strip_occupancy <= opts.max_top_strip_occupancy);
  const bool eff_ok =
      (opts.min_tag_probe_eff <= 0.0) || !has_tracker_eff ||
      (rep.min_tracker_tag_probe_eff >= opts.min_tag_probe_eff);
  const bool angular_ok =
      (opts.max_vertical_spike_fraction <= 0.0) || (collector->full_tracks_seen < 30U) ||
      (rep.vertical_spike_fraction <= opts.max_vertical_spike_fraction);

  rep.qualified = stats_ok && neg_ok && hot_strip_ok && eff_ok && angular_ok;
  rep.payload.qualified = rep.qualified;
  if (rep.qualified) {
    rep.payload.qualification_reason = "QUALIFIED_PASS";
  } else if (!stats_ok) {
    rep.payload.qualification_reason = "INSUFFICIENT_TUNING_TRACKS";
  } else if (!hot_strip_ok) {
    rep.payload.qualification_reason = "HOT_STRIP_CONTAMINATION";
  } else if (!eff_ok) {
    rep.payload.qualification_reason = "LOW_TRACKER_EFFICIENCY";
  } else if (!angular_ok) {
    rep.payload.qualification_reason = "VERTICAL_SPIKE_CONTAMINATION";
  } else {
    rep.payload.qualification_reason = "NEGATIVE_CONTROL_CONTAMINATION";
  }
  rep.ok = true;

  if (!muon::conditions::SerializeLayerTuningProfileJson(
          rep.payload, rep.payload_json, err, opts.contracts_dir)) {
    rep.error = "failed serializing layer_tuning_profile JSON: " + err;
    rep.ok = false;
    return rep;
  }

  if (opts.publish_conditions) {
    if (opts.conditions_db_dir.empty()) {
      rep.error = "--publish-conditions requires --conditions-db <dir>";
      rep.ok = false;
      return rep;
    }
    if (!rep.qualified && !opts.force_publish) {
      rep.error = "tuning qualification failed (" + rep.payload.qualification_reason +
                  "); refusing to publish without --force-publish";
      return rep;
    }
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(opts.conditions_db_dir, err)) {
      rep.error = "failed opening conditions store '" + opts.conditions_db_dir + "': " + err;
      rep.ok = false;
      return rep;
    }
    const std::int64_t valid_from =
        (opts.valid_from_utc_ns >= 0)
            ? opts.valid_from_utc_ns
            : static_cast<std::int64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
    auto pub_payload = rep.payload;
    pub_payload.tuning_epoch_id = 0U;
    if (!muon::conditions::PublishLayerTuningProfileIov(
            store, pub_payload, valid_from, rep.blob_sha256, rep.iov_id, rep.tuning_epoch_id, err,
            opts.iov_tag)) {
      rep.error = "failed publishing layer_tuning_profile IOV: " + err;
      rep.ok = false;
      return rep;
    }
    rep.payload.tuning_epoch_id = rep.tuning_epoch_id;
    (void)muon::conditions::SerializeLayerTuningProfileJson(
        rep.payload, rep.payload_json, err, opts.contracts_dir);
    rep.published = true;
  }

  return rep;
}

}  // namespace muon::calib
