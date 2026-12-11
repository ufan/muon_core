#include "muon/calibration/alignment_calibrator.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <unordered_map>

#include "muon/conditions/conditions_store.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::calib {

namespace {

using namespace muon::edm;
using namespace muon::pipeline;

class AlignSampleCollectorSink final : public IDataSink {
 public:
  explicit AlignSampleCollectorSink(std::shared_ptr<const muon::conditions::DetectorGeometry> geom)
      : geom_(std::move(geom)) {}

  std::string_view Name() const noexcept override { return "align_sample_collector"; }

  bool Open(const BatchSchema& schema, std::string& error_out) override {
    sp_slot_ = schema.FindSlot("spacepoints");
    tracks_slot_ = schema.FindSlot("tracks");
    if (tracks_slot_ == kInvalidSlotId) {
      tracks_slot_ = schema.FindSlot("tracks.world");
    }
    if (sp_slot_ == kInvalidSlotId || tracks_slot_ == kInvalidSlotId) {
      error_out = "AlignSampleCollectorSink requires 'spacepoints' and 'tracks' columns";
      return false;
    }
    return true;
  }

  bool Consume(const BatchFrame& frame, std::string& /*error_out*/) override {
    if (!frame.SlotWritten(sp_slot_) || !frame.SlotWritten(tracks_slot_)) {
      return true;
    }
    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    const std::size_t n_layers = geom_ ? geom_->layer_count() : 3U;

    std::unordered_map<std::uint64_t, std::vector<const SpacePoint*>> by_ev;
    by_ev.reserve(sp_tbl.size() / 3U + 16U);
    for (const auto& sp : sp_tbl.rows()) {
      if (sp.subdet_kind != static_cast<std::uint8_t>(SubdetKind::kPlanarStrip)) continue;
      if ((sp.quality_flags & (kSpacePointSingleAxisX | kSpacePointSingleAxisY |
                               kSpacePoint1DProjected)) != 0U) {
        continue;
      }
      if (sp.layer < 0 || static_cast<std::size_t>(sp.layer) >= n_layers) continue;
      by_ev[sp.event_key].push_back(&sp);
    }

    for (const auto& tr : tr_tbl.rows()) {
      if (tr.quality_flags != 0U) continue;  // Full-plane tracks only
      const auto it = by_ev.find(tr.event_key);
      if (it == by_ev.end() || it->second.size() < n_layers) continue;

      std::vector<const SpacePoint*> chosen(n_layers, nullptr);
      std::vector<double> best_d2(n_layers, 1e18);
      std::vector<double> best_q(n_layers, -1.0);
      for (const SpacePoint* sp : it->second) {
        const auto l = static_cast<std::size_t>(sp->layer);
        const bool is_dut = geom_ && geom_->IsDutLayer(static_cast<std::int8_t>(l));
        const double max_d2 = is_dut ? 900.0 : 100.0;
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double px = tr.x0_mm + tr.kx * dz;
        const double py = tr.y0_mm + tr.ky * dz;
        const double d2 = (sp->x_mm - px) * (sp->x_mm - px) + (sp->y_mm - py) * (sp->y_mm - py);
        if (d2 > max_d2) continue;
        const double q = static_cast<double>(sp->x_charge_fc) + static_cast<double>(sp->y_charge_fc);
        // Prefer highest-charge muon SpacePoint within road so low-charge satellite clusters near
        // zero pre-alignment residual never mask a multi-mm physical misalignment (e.g. S06_150only).
        const bool better = (chosen[l] == nullptr) ||
                            (q > best_q[l] + 1e-6) ||
                            (std::fabs(q - best_q[l]) <= 1e-6 && d2 < best_d2[l]);
        if (better) {
          best_d2[l] = d2;
          best_q[l] = q;
          chosen[l] = sp;
        }
      }
      bool complete = true;
      for (std::size_t l = 0U; l < n_layers; ++l) {
        if (chosen[l] == nullptr) {
          complete = false;
          break;
        }
      }
      if (!complete) continue;

      muon::recon::AlignmentTrackSample sample{};
      sample.layers.reserve(n_layers);
      sample.x_mm.reserve(n_layers);
      sample.y_mm.reserve(n_layers);
      sample.z_mm.reserve(n_layers);
      sample.sigma_x_mm.reserve(n_layers);
      sample.sigma_y_mm.reserve(n_layers);
      for (std::size_t l = 0U; l < n_layers; ++l) {
        const SpacePoint* sp = chosen[l];
        sample.layers.push_back(static_cast<std::int32_t>(l));
        sample.x_mm.push_back(sp->x_mm);
        sample.y_mm.push_back(sp->y_mm);
        sample.z_mm.push_back(sp->z_mm);
        sample.sigma_x_mm.push_back(std::sqrt(std::max(1e-3, static_cast<double>(sp->cov_xx))));
        sample.sigma_y_mm.push_back(std::sqrt(std::max(1e-3, static_cast<double>(sp->cov_yy))));
      }
      samples.push_back(std::move(sample));
    }
    return true;
  }

  bool Close(std::string& /*error_out*/) override { return true; }

  std::vector<muon::recon::AlignmentTrackSample> samples{};

 private:
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_;
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
};

}  // namespace

AlignmentCalibrationReport RunAlignmentCalibration(const AlignmentCalibrationOptions& opts) {
  AlignmentCalibrationReport rep{};
  if (opts.input_files.empty()) {
    rep.error = "RunAlignmentCalibration requires at least one input file";
    return rep;
  }

  PipelineConfig base_cfg;
  std::string err;
  if (!LoadPipelineConfigFromToml(opts.config_path, base_cfg, err)) {
    rep.error = "failed loading alignment pipeline config '" + opts.config_path + "': " + err;
    return rep;
  }

  // Keep base survey transforms active while bypassing any previously overlaid dynamic
  // detector_alignment IOV so GlobalToLocalMm and WithInternalAlignment stay consistent.
  // Also disable tight post-alignment chi2 cuts (quality_scorer="off") and widen the
  // pre-alignment road (>= 6.0 mm) so unaligned fine-pitch chambers still supply tracks.
  base_cfg.conditions.max_track_rmse_mm =
      std::max(base_cfg.conditions.max_track_rmse_mm, 6.0);
  for (auto& st : base_cfg.stages) {
    if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
      st.params.Set("alignment_mode", "base_survey_only");
    } else if (st.type == "RansacWeightedTrackFitter" ||
               st.type == "Coupled3dRansacTrackFitter" ||
               st.type == "LinearTrackFitter" ||
               st.type == "Decoupled2dLinearTrackFitter" ||
               st.type == "Decoupled2dRansacTrackFitter") {
      st.params.Set("quality_scorer", "off");
      if (st.params.GetDouble("inlier_threshold_mm", 5.0) < 6.0) {
        st.params.Set("inlier_threshold_mm", "6.0");
      }
      if (st.params.GetDouble("max_rmse_mm", 3.0) < 6.0) {
        st.params.Set("max_rmse_mm", "6.0");
      }
    }
  }

  std::shared_ptr<const muon::conditions::DetectorGeometry> geom;
  std::vector<muon::recon::AlignmentTrackSample> all_samples;

  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = base_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const auto ext = std::filesystem::path(fpath).extension().string();
      if (ext == ".mcap") {
        cfg.sources[0].kind = "mcap";
      } else if (ext == ".edm") {
        cfg.sources[0].kind = "edm";
      } else {
        cfg.sources[0].kind = "raw_dat";
      }
    }
    if (!opts.site_config_dir.empty()) {
      cfg.conditions.site_config_dir = opts.site_config_dir;
    }
    if (!opts.detector_model.empty()) {
      cfg.conditions.detector_model = opts.detector_model;
      if (opts.site_config_dir.empty()) {
        cfg.conditions.site_config_dir.clear();
      }
    }
    if (!opts.conditions_db_dir.empty()) {
      cfg.conditions.conditions_db_path = opts.conditions_db_dir;
    }
    if (!opts.dut_layers.empty()) {
      cfg.conditions.dut_layers = opts.dut_layers;
    }
    if (opts.has_mount_rotation_deg) {
      cfg.conditions.has_mount_rotation_deg = true;
      cfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
    }

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, err)) {
      rep.error = "pipeline compile failed on '" + fpath + "': " + err;
      return rep;
    }
    if (!geom) {
      geom = pipe->resolved_conditions().geometry;
    }
    if (opts.source_factory && !pipe->config().sources.empty()) {
      auto src = opts.source_factory(pipe->config().sources[0], err);
      if (!src || !pipe->AttachSource(pipe->config().sources[0].id, src, err)) {
        rep.error = "failed attaching source for '" + fpath + "': " + err;
        return rep;
      }
    }
    auto collector = std::make_shared<AlignSampleCollectorSink>(geom);
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    if (!pipe->AttachSink(out_id, collector, err)) {
      rep.error = "failed attaching alignment collector sink: " + err;
      return rep;
    }
    if (!pipe->Run(err)) {
      rep.error = "pipeline execution failed on '" + fpath + "': " + err;
      return rep;
    }
    all_samples.insert(all_samples.end(),
                       std::make_move_iterator(collector->samples.begin()),
                       std::make_move_iterator(collector->samples.end()));
  }

  muon::recon::CosmicAlignmentOptions aopts{};
  aopts.layer_count = geom ? geom->layer_count() : 3U;
  aopts.max_iterations = opts.max_iterations;
  aopts.detector_model = geom ? geom->detector_model() : opts.detector_model;
  aopts.trigger_reason = opts.trigger_reason;
  aopts.geometry_epoch_id = 0U;  // auto-increment on publish
  aopts.geometry = geom.get();
  aopts.restrict_to_calib_core = opts.restrict_to_calib_core;

  rep.solution = muon::recon::SolveCosmicLayerAlignment(all_samples, aopts);
  rep.ok = rep.solution.ok;
  rep.shadow_canary_passed = rep.solution.payload.shadow_canary_passed;
  rep.geometry_epoch_id = rep.solution.payload.geometry_epoch_id;

  if (!muon::conditions::SerializeDetectorAlignmentJson(
          rep.solution.payload, rep.payload_json, err, opts.contracts_dir)) {
    rep.error = "failed serializing detector_alignment JSON: " + err;
    rep.ok = false;
    return rep;
  }

  if (opts.publish_conditions) {
    if (opts.conditions_db_dir.empty()) {
      rep.error = "--publish-conditions requires --conditions-db <dir>";
      rep.ok = false;
      return rep;
    }
    if (!rep.shadow_canary_passed && !opts.force_publish) {
      rep.error = "shadow canary failed (" + rep.solution.payload.shadow_canary_reason +
                  "); refusing to publish without --force-publish";
      return rep;
    }
    muon::conditions::SqliteConditionsStore store;
    if (!store.Open(opts.conditions_db_dir, err)) {
      rep.error = "failed opening conditions store '" + opts.conditions_db_dir + "': " + err;
      rep.ok = false;
      return rep;
    }
    const std::int64_t valid_from = (opts.valid_from_utc_ns >= 0) ? opts.valid_from_utc_ns : 0;
    auto pub_payload = rep.solution.payload;
    pub_payload.geometry_epoch_id = 0U;  // let PublishDetectorAlignmentIov increment cleanly
    if (!muon::conditions::PublishDetectorAlignmentIov(
            store, pub_payload, valid_from, rep.blob_sha256, rep.iov_id, rep.geometry_epoch_id,
            err, opts.iov_tag)) {
      rep.error = "failed publishing detector_alignment IOV: " + err;
      rep.ok = false;
      return rep;
    }
    rep.solution.payload.geometry_epoch_id = rep.geometry_epoch_id;
    (void)muon::conditions::SerializeDetectorAlignmentJson(
        rep.solution.payload, rep.payload_json, err, opts.contracts_dir);
    rep.published = true;
  }

  return rep;
}

}  // namespace muon::calib
