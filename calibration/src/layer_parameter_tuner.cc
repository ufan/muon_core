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
  }

  std::string_view Name() const noexcept override { return "tuning_collector"; }

  bool Open(const BatchSchema& schema, std::string& error_out) override {
    sp_slot_ = schema.FindSlot("spacepoints");
    tracks_slot_ = schema.FindSlot("tracks.world");
    if (tracks_slot_ == kInvalidSlotId) {
      tracks_slot_ = schema.FindSlot("tracks");
    }
    events_slot_ = schema.FindSlot("events");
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

    for (const auto& tr : tr_tbl.rows()) {
      if (tr.quality_flags != 0U) continue;
      const auto it = by_ev.find(tr.event_key);
      if (it == by_ev.end() || it->second.size() < nl) continue;
      ++full_tracks_seen;

      for (const SpacePoint* sp : it->second) {
        const auto l = static_cast<std::size_t>(sp->layer);
        const double px = tr.x0_mm + tr.kx * sp->z_mm;
        const double py = tr.y0_mm + tr.ky * sp->z_mm;
        const double rx = sp->x_mm - px;
        const double ry = sp->y_mm - py;
        if (rx * rx + ry * ry > 25.0) continue;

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

        // T2 & T3 inside calib_core_box_mm
        const bool in_core = !geom_ || geom_->WithinCalibCoreBox(sp->layer, lx, ly);
        if (!in_core) continue;

        const double sec_t = std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
        if (sp->x_charge_fc > 5.0f && sp->y_charge_fc > 5.0f &&
            layer_charges_fc[l].size() < 20000U) {
          layer_charges_fc[l].push_back(
              0.5 * (static_cast<double>(sp->x_charge_fc) + static_cast<double>(sp->y_charge_fc)) /
              sec_t);
        }

        // Exact algebraic studentized residual pull: r / sqrt(sigma_eff^2 - h C_tau h^T)
        double drift_c = 0.58;
        double s_mcs = 0.15;
        if (geom_) {
          if (const auto* lg = geom_->Layer(sp->layer)) {
            drift_c = 0.116 * std::max(1.0, lg->drift_gap_mm);
            s_mcs = std::max(0.0, lg->mcs_sigma_mm);
          }
        }
        const double z = sp->z_mm;
        const double var_fit_x =
            tr.cov_x0_x0 + 2.0 * z * tr.cov_x0_kx + z * z * tr.cov_kx_kx;
        const double var_fit_y =
            tr.cov_y0_y0 + 2.0 * z * tr.cov_y0_ky + z * z * tr.cov_ky_ky;
        const double var_mx = static_cast<double>(sp->cov_xx) + s_mcs * s_mcs +
                              tr.kx * tr.kx * (static_cast<double>(sp->cov_zz) + drift_c * drift_c);
        const double var_my = static_cast<double>(sp->cov_yy) + s_mcs * s_mcs +
                              tr.ky * tr.ky * (static_cast<double>(sp->cov_zz) + drift_c * drift_c);
        const double denom_x = var_mx - var_fit_x;
        const double denom_y = var_my - var_fit_y;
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
  std::vector<double> layer_x_min{};
  std::vector<double> layer_x_max{};
  std::vector<double> layer_y_min{};
  std::vector<double> layer_y_max{};
  std::vector<std::vector<double>> layer_charges_fc{};
  std::vector<std::vector<double>> layer_pulls_x{};
  std::vector<std::vector<double>> layer_pulls_y{};

 private:
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_;
  SlotId events_slot_{kInvalidSlotId};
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
    if (st.type == "PlanarSpacePointBuilder") {
      st.params.Set("enforce_hitrange", "false");
    }
  }

  std::shared_ptr<const muon::conditions::DetectorGeometry> geom;
  std::shared_ptr<TuningCollectorSink> collector;

  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = base_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const auto ext = std::filesystem::path(fpath).extension().string();
      cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    if (!opts.site_config_dir.empty()) cfg.conditions.site_config_dir = opts.site_config_dir;
    if (!opts.detector_model.empty()) cfg.conditions.detector_model = opts.detector_model;
    if (!opts.conditions_db_dir.empty()) cfg.conditions.conditions_db_path = opts.conditions_db_dir;

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, err)) {
      rep.error = "tuning pipeline compile failed on '" + fpath + "': " + err;
      return rep;
    }
    if (!geom) {
      geom = pipe->resolved_conditions().geometry;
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
    // T1: empirical readout & fiducial bounds when enough hits observed
    if (collector->full_tracks_seen >= 30U && collector->layer_x_max[l] > collector->layer_x_min[l] &&
        collector->layer_y_max[l] > collector->layer_y_min[l]) {
      const double pad = 0.5 * e.pitch_mm;
      e.has_readout_box = true;
      e.readout_box_mm = {collector->layer_x_min[l] - pad, collector->layer_x_max[l] + pad,
                          collector->layer_y_min[l] - pad, collector->layer_y_max[l] + pad};
      e.has_fiducial_box = true;
      e.fiducial_box_mm = {collector->layer_x_min[l] + e.pitch_mm,
                           collector->layer_x_max[l] - e.pitch_mm,
                           collector->layer_y_min[l] + e.pitch_mm,
                           collector->layer_y_max[l] - e.pitch_mm};
      const double core_inset = std::max(15.0, 3.0 * e.drift_gap_mm);
      e.has_calib_core_box = true;
      e.calib_core_box_mm = {
          std::min(0.0, e.fiducial_box_mm.min_x_mm + core_inset),
          std::max(0.0, e.fiducial_box_mm.max_x_mm - core_inset),
          std::min(0.0, e.fiducial_box_mm.min_y_mm + core_inset),
          std::max(0.0, e.fiducial_box_mm.max_y_mm - core_inset),
      };
    }
    // T2: Landau MPV proxy (median / 1.18 for Landau peak-to-median ratio)
    if (collector->layer_charges_fc[l].size() >= 20U) {
      const double med_q = ComputeMedian(collector->layer_charges_fc[l]);
      e.mpv_charge_fc = std::clamp(med_q / 1.18, 10.0, 300.0);
    }
    // T3: studentized pull sigma_MAD -> calibrate pos_sigma_scale
    if (collector->layer_pulls_x[l].size() >= 20U) {
      e.loo_pull_mad_x = ComputeMadSigma(collector->layer_pulls_x[l]);
    }
    if (collector->layer_pulls_y[l].size() >= 20U) {
      e.loo_pull_mad_y = ComputeMadSigma(collector->layer_pulls_y[l]);
    }
    if (collector->layer_pulls_x[l].size() >= 20U && collector->layer_pulls_y[l].size() >= 20U) {
      const double avg_mad = 0.5 * (e.loo_pull_mad_x + e.loo_pull_mad_y);
      e.pos_sigma_scale = std::clamp(avg_mad, 0.5, 2.5);
    }
  }

  // T4: Optional HV-off / negative-control fake-track audit
  if (!opts.negative_control_files.empty()) {
    auto neg_collector = std::make_shared<TuningCollectorSink>(geom);
    for (const auto& nf : opts.negative_control_files) {
      PipelineConfig ncfg = base_cfg;
      if (!ncfg.sources.empty()) {
        ncfg.sources[0].path = nf;
        const auto ext = std::filesystem::path(nf).extension().string();
        ncfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
      }
      if (!opts.site_config_dir.empty()) ncfg.conditions.site_config_dir = opts.site_config_dir;
      if (!opts.detector_model.empty()) ncfg.conditions.detector_model = opts.detector_model;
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

  // T5: Qualification gate
  const bool stats_ok = (collector->full_tracks_seen >= opts.min_tracks_for_qualification);
  const bool neg_ok = (rep.neg_control_events == 0U) ||
                      (static_cast<double>(rep.neg_control_fake_tracks) /
                           static_cast<double>(std::max<std::uint64_t>(1U, rep.neg_control_events)) <
                       0.01);
  rep.qualified = stats_ok && neg_ok;
  rep.payload.qualified = rep.qualified;
  rep.payload.qualification_reason =
      rep.qualified ? "QUALIFIED_PASS"
                    : (!stats_ok ? "INSUFFICIENT_TUNING_TRACKS" : "NEGATIVE_CONTROL_CONTAMINATION");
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
        (opts.valid_from_utc_ns > 0)
            ? opts.valid_from_utc_ns
            : std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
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
