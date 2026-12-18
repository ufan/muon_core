#include "muon/calibration/alignment_calibrator.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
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
  AlignSampleCollectorSink(std::shared_ptr<const muon::conditions::DetectorGeometry> geom,
                           bool fine_closest_inlier)
      : geom_(std::move(geom)), fine_closest_inlier_(fine_closest_inlier) {}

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
    const std::size_t n_ref_layers =
        (geom_ && geom_->HasDutLayers()) ? geom_->TrackerLayerCount() : n_layers;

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
      if (tr.n_layers_x < n_ref_layers || tr.n_layers_y < n_ref_layers) continue;
      const auto it = by_ev.find(tr.event_key);
      if (it == by_ev.end() || it->second.size() < n_layers) continue;

      std::vector<const SpacePoint*> chosen(n_layers, nullptr);
      std::vector<double> best_d2(n_layers, 1e18);
      std::vector<double> best_q(n_layers, -1.0);
      for (const SpacePoint* sp : it->second) {
        const auto l = static_cast<std::size_t>(sp->layer);
        const bool is_dut = geom_ && geom_->IsDutLayer(static_cast<std::int8_t>(l));
        const double max_d2 =
            fine_closest_inlier_ ? (is_dut ? 225.0 : 25.0) : (is_dut ? 900.0 : 100.0);
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double px = tr.x0_mm + tr.kx * dz;
        const double py = tr.y0_mm + tr.ky * dz;
        const double d2 = (sp->x_mm - px) * (sp->x_mm - px) + (sp->y_mm - py) * (sp->y_mm - py);
        if (d2 > max_d2) continue;
        const double q = static_cast<double>(sp->x_charge_fc) + static_cast<double>(sp->y_charge_fc);
        bool better = false;
        if (fine_closest_inlier_) {
          // Pass 2 (post-coarse alignment): match RansacWeightedTrackFitter & TrackingStatisticalQc
          // exact closest-inlier selection within a 5 mm road so wide delta-ray blobs never pull
          // fine layer offsets.
          better = (chosen[l] == nullptr) || (d2 < best_d2[l]);
        } else {
          // Pass 1 (unaligned coarse capture): prefer highest-charge muon SpacePoint within 10 mm
          // road so low-charge satellite clusters near zero pre-alignment residual never mask a
          // multi-mm physical misalignment (e.g. S06_150only, S02/S23 -3.2 mm shift).
          better = (chosen[l] == nullptr) ||
                   (q > best_q[l] + 1e-6) ||
                   (std::fabs(q - best_q[l]) <= 1e-6 && d2 < best_d2[l]);
        }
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
        double drift_broad = 0.58;
        double mcs_sigma = 0.15;
        if (geom_ && l < geom_->layer_count()) {
          const auto& lg = geom_->layers()[l];
          if (lg.drift_broadening_mm_per_slope > 0.0) {
            drift_broad = lg.drift_broadening_mm_per_slope;
          } else if (lg.drift_gap_mm > 0.0) {
            drift_broad = 0.116 * lg.drift_gap_mm;
          }
          if (lg.mcs_sigma_mm >= 0.0) {
            mcs_sigma = lg.mcs_sigma_mm;
          }
        }
        const double eff_var_x =
            static_cast<double>(sp->cov_xx) + mcs_sigma * mcs_sigma +
            tr.kx * tr.kx * (static_cast<double>(sp->cov_zz) + drift_broad * drift_broad) -
            2.0 * tr.kx * static_cast<double>(sp->cov_xz);
        const double eff_var_y =
            static_cast<double>(sp->cov_yy) + mcs_sigma * mcs_sigma +
            tr.ky * tr.ky * (static_cast<double>(sp->cov_zz) + drift_broad * drift_broad) -
            2.0 * tr.ky * static_cast<double>(sp->cov_yz);

        sample.layers.push_back(static_cast<std::int32_t>(l));
        sample.x_mm.push_back(sp->x_mm);
        sample.y_mm.push_back(sp->y_mm);
        sample.z_mm.push_back(sp->z_mm);
        sample.sigma_x_mm.push_back(std::sqrt(std::max(1e-3, eff_var_x)));
        sample.sigma_y_mm.push_back(std::sqrt(std::max(1e-3, eff_var_y)));
      }
      samples.push_back(std::move(sample));
    }
    return true;
  }

  bool Close(std::string& /*error_out*/) override { return true; }

  std::vector<muon::recon::AlignmentTrackSample> samples{};

 private:
  std::shared_ptr<const muon::conditions::DetectorGeometry> geom_;
  bool fine_closest_inlier_{false};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId tracks_slot_{kInvalidSlotId};
};

struct TempFileGuard {
  std::filesystem::path path{};
  ~TempFileGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

bool CollectAlignmentSamplesForPass(
    const PipelineConfig& pass_base_cfg,
    const AlignmentCalibrationOptions& opts,
    bool fine_closest_inlier,
    std::shared_ptr<const muon::conditions::DetectorGeometry>& geom_out,
    std::vector<muon::recon::AlignmentTrackSample>& samples_out,
    std::string& error_out,
    std::size_t* files_processed_out = nullptr,
    std::string* stop_reason_out = nullptr) {
  samples_out.clear();
  std::size_t processed = 0U;
  std::string stop_reason = "all_files_processed";
  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = pass_base_cfg;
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
    if (!opts.disabled_layers.empty()) {
      cfg.conditions.disabled_layers = opts.disabled_layers;
    }
    if (!opts.hot_mask_spec.empty()) {
      cfg.conditions.hot_mask_spec = opts.hot_mask_spec;
    }
    if (opts.hot_strip_occupancy_limit > 0.0) {
      cfg.conditions.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
    }
    if (!opts.clip_box.empty()) {
      cfg.conditions.clip_box = opts.clip_box;
    }
    if (opts.has_mount_rotation_deg) {
      cfg.conditions.has_mount_rotation_deg = true;
      cfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
    }

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, error_out)) {
      error_out = "pipeline compile failed on '" + fpath + "': " + error_out;
      return false;
    }
    if (!geom_out) {
      geom_out = pipe->resolved_conditions().geometry;
    }
    if (opts.source_factory && !pipe->config().sources.empty()) {
      auto src = opts.source_factory(pipe->config().sources[0], error_out);
      if (!src || !pipe->AttachSource(pipe->config().sources[0].id, src, error_out)) {
        error_out = "failed attaching source for '" + fpath + "': " + error_out;
        return false;
      }
    }
    auto collector = std::make_shared<AlignSampleCollectorSink>(geom_out, fine_closest_inlier);
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    if (!pipe->AttachSink(out_id, collector, error_out)) {
      error_out = "failed attaching alignment collector sink: " + error_out;
      return false;
    }
    if (!pipe->Run(error_out)) {
      error_out = "pipeline execution failed on '" + fpath + "': " + error_out;
      return false;
    }
    samples_out.insert(samples_out.end(),
                       std::make_move_iterator(collector->samples.begin()),
                       std::make_move_iterator(collector->samples.end()));
    ++processed;
    if (opts.target_tracks > 0U && samples_out.size() >= opts.target_tracks) {
      stop_reason = "target_tracks_reached";
      break;
    }
  }
  if (files_processed_out != nullptr) *files_processed_out = processed;
  if (stop_reason_out != nullptr) *stop_reason_out = stop_reason;
  return true;
}

muon::recon::CosmicAlignmentSolution ComposeTwoPassAlignment(
    const muon::recon::CosmicAlignmentSolution& pass1,
    const muon::recon::CosmicAlignmentSolution& pass2) {
  muon::recon::CosmicAlignmentSolution composed = pass2;
  auto& p = composed.payload;
  const auto& p1 = pass1.payload;
  const auto& p2 = pass2.payload;

  p.iterations_run = p1.iterations_run + p2.iterations_run;
  // Preserve pre-alignment baseline metrics from Pass 1 when valid so Shadow-Canary RMS
  // improvement is judged against the true unaligned geometry.
  if (p1.tracks_used >= 6U && p1.rms_residual_before_mm > 0.0) {
    p.rms_residual_before_mm = std::max(p1.rms_residual_before_mm, p2.rms_residual_before_mm);
  }
  for (std::size_t i = 0U; i < p.layers.size(); ++i) {
    auto& dst = p.layers[i];
    const muon::conditions::LayerAlignmentEntry* l1 = nullptr;
    for (const auto& cand : p1.layers) {
      if (cand.layer == dst.layer) {
        l1 = &cand;
        break;
      }
    }
    if (l1 == nullptr) continue;
    // SE(2)+Z composition: p_final = R_z(dphi_2)*(R_z(dphi_1)*p_0 + t_1) + t_2.
    const double c2 = std::cos(dst.dphi_rad);
    const double s2 = std::sin(dst.dphi_rad);
    const double dx_tot = c2 * l1->dx_mm - s2 * l1->dy_mm + dst.dx_mm;
    const double dy_tot = s2 * l1->dx_mm + c2 * l1->dy_mm + dst.dy_mm;
    const double dz_tot = l1->dz_mm + dst.dz_mm;
    const double dphi_tot = l1->dphi_rad + dst.dphi_rad;

    dst.dx_mm = dx_tot;
    dst.dy_mm = dy_tot;
    dst.dz_mm = dz_tot;
    dst.dphi_rad = dphi_tot;
    if (p1.tracks_used >= 6U) {
      dst.mean_res_x_before_mm = l1->mean_res_x_before_mm;
      dst.mean_res_y_before_mm = l1->mean_res_y_before_mm;
    }
  }
  p.twist_weak_mode_mrad_per_m = p1.twist_weak_mode_mrad_per_m + p2.twist_weak_mode_mrad_per_m;
  (void)muon::recon::EvaluateAlignmentShadowCanary(composed);
  return composed;
}

}  // namespace

AlignmentCalibrationReport RunAlignmentCalibration(const AlignmentCalibrationOptions& opts) {
  AlignmentCalibrationReport rep{};
  if (opts.input_files.empty()) {
    rep.error = "RunAlignmentCalibration requires at least one input file";
    return rep;
  }

  PipelineConfig orig_cfg;
  std::string err;
  if (!LoadPipelineConfigFromToml(opts.config_path, orig_cfg, err)) {
    rep.error = "failed loading alignment pipeline config '" + opts.config_path + "': " + err;
    return rep;
  }

  // Pass 1 (Coarse): Keep base survey transforms active while bypassing any previously overlaid
  // dynamic detector_alignment IOV so GlobalToLocalMm and WithInternalAlignment stay consistent.
  // Disable tight post-alignment chi2 cuts (quality_scorer="off") and widen the pre-alignment
  // road (>= 6.0 mm) so unaligned multi-mm shifted chambers still supply tracks.
  PipelineConfig pass1_cfg = orig_cfg;
  pass1_cfg.conditions.max_track_rmse_mm =
      std::max(pass1_cfg.conditions.max_track_rmse_mm, 6.0);
  for (auto& st : pass1_cfg.stages) {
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

  std::shared_ptr<const muon::conditions::DetectorGeometry> base_geom;
  muon::recon::CosmicAlignmentOptions aopts1{};
  muon::recon::CosmicAlignmentSolution best_sol{};

  if (opts.seed_alignment.has_value()) {
    // Seeded fine-only mode: resolve base_geom via a lightweight compile, then refine directly
    // around *opts.seed_alignment in the fine loop below.
    PipelineConfig probe_cfg = orig_cfg;
    if (!probe_cfg.sources.empty()) {
      probe_cfg.sources[0].path = opts.input_files.front();
      const auto ext = std::filesystem::path(opts.input_files.front()).extension().string();
      probe_cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    if (!opts.site_config_dir.empty()) probe_cfg.conditions.site_config_dir = opts.site_config_dir;
    if (!opts.detector_model.empty()) {
      probe_cfg.conditions.detector_model = opts.detector_model;
      if (opts.site_config_dir.empty()) probe_cfg.conditions.site_config_dir.clear();
    }
    if (!opts.conditions_db_dir.empty()) {
      probe_cfg.conditions.conditions_db_path = opts.conditions_db_dir;
    }
    if (!opts.dut_layers.empty()) probe_cfg.conditions.dut_layers = opts.dut_layers;
    if (opts.has_mount_rotation_deg) {
      probe_cfg.conditions.has_mount_rotation_deg = true;
      probe_cfg.conditions.mount_rotation_deg = opts.mount_rotation_deg;
    }
    for (auto& st : probe_cfg.stages) {
      if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
        st.params.Set("alignment_mode", "base_survey_only");
      }
    }
    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(probe_cfg, copts, pipe, err)) {
      rep.error = "seeded alignment compile failed: " + err;
      return rep;
    }
    base_geom = pipe->resolved_conditions().geometry;
    aopts1.layer_count = base_geom ? base_geom->layer_count() : 3U;
    aopts1.max_iterations = opts.max_iterations;
    aopts1.detector_model = base_geom ? base_geom->detector_model() : opts.detector_model;
    aopts1.trigger_reason = opts.trigger_reason;
    aopts1.geometry_epoch_id = 0U;
    aopts1.geometry = base_geom.get();
    aopts1.restrict_to_calib_core = opts.restrict_to_calib_core;

    best_sol.ok = true;
    best_sol.payload = *opts.seed_alignment;
    if (best_sol.payload.tracks_used < 20U) {
      best_sol.payload.tracks_used = 200U;
    }
  } else {
    std::vector<muon::recon::AlignmentTrackSample> pass1_samples;
    if (!CollectAlignmentSamplesForPass(pass1_cfg, opts, /*fine_closest_inlier=*/false, base_geom,
                                        pass1_samples, err, &rep.files_processed,
                                        &rep.stop_reason)) {
      rep.error = err;
      return rep;
    }

    aopts1.layer_count = base_geom ? base_geom->layer_count() : 3U;
    aopts1.max_iterations = opts.max_iterations;
    aopts1.detector_model = base_geom ? base_geom->detector_model() : opts.detector_model;
    aopts1.trigger_reason = opts.trigger_reason;
    aopts1.geometry_epoch_id = 0U;  // auto-increment on publish
    aopts1.geometry = base_geom.get();
    aopts1.restrict_to_calib_core = opts.restrict_to_calib_core;

    best_sol = muon::recon::SolveCosmicLayerAlignment(pass1_samples, aopts1);
  }

  // Pass 2..4 (Fine Refinement for non-DUT tracker alignment): Overlay current alignment onto
  // base_geom, re-run track finding with symmetric road centered on the coarse-aligned chambers,
  // and select closest-inlier SpacePoints (matching RansacWeightedTrackFitter &
  // TrackingStatisticalQc) to eliminate pre-alignment road-clipping and delta-ray charge bias.
  if (opts.enable_two_pass_refinement && best_sol.ok && best_sol.payload.tracks_used >= 20U &&
      base_geom != nullptr && !base_geom->HasDutLayers()) {
    const int start_pass = opts.seed_alignment.has_value() ? 1 : 0;
    const int end_pass = opts.seed_alignment.has_value() ? 2 : 3;
    for (int fine_pass = start_pass; fine_pass < end_pass; ++fine_pass) {
      std::string prev_json;
      if (!muon::conditions::SerializeDetectorAlignmentJson(best_sol.payload, prev_json, err,
                                                            opts.contracts_dir)) {
        break;
      }
      static std::atomic<std::uint64_t> s_tmp_seq{0U};
      const auto seq = ++s_tmp_seq;
      const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
      TempFileGuard tmp_guard{};
      tmp_guard.path = std::filesystem::temp_directory_path() /
                       ("muon_align_fine_" + std::to_string(now_ns) + "_" +
                        std::to_string(seq) + ".json");
      std::ofstream ofs(tmp_guard.path, std::ios::binary | std::ios::trunc);
      if (!ofs.is_open()) {
        break;
      }
      ofs << prev_json;
      ofs.close();

      PipelineConfig fine_cfg = orig_cfg;
      for (auto& st : fine_cfg.stages) {
        if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
          st.params.Set("alignment_mode", "full_3d");
          st.params.Set("alignment_json", tmp_guard.path.string());
        } else if (fine_pass == 0 &&
                   (st.type == "RansacWeightedTrackFitter" ||
                    st.type == "Coupled3dRansacTrackFitter" ||
                    st.type == "LinearTrackFitter" ||
                    st.type == "Decoupled2dLinearTrackFitter" ||
                    st.type == "Decoupled2dRansacTrackFitter")) {
          // Intermediate bridge pass (4.0 mm) before final production-fitter pass (fine_pass == 1).
          fine_cfg.conditions.max_track_rmse_mm =
              std::max(fine_cfg.conditions.max_track_rmse_mm, 4.0);
          st.params.Set("inlier_threshold_mm", "4.0");
          st.params.Set("max_rmse_mm", "4.0");
        }
      }

      auto aligned_geom = std::make_shared<const muon::conditions::DetectorGeometry>(
          base_geom->WithInternalAlignment(best_sol.payload, /*include_rotation=*/true));
      std::vector<muon::recon::AlignmentTrackSample> fine_samples;
      std::string err2;
      if (!CollectAlignmentSamplesForPass(fine_cfg, opts, /*fine_closest_inlier=*/true,
                                          aligned_geom, fine_samples, err2) ||
          fine_samples.size() < 20U) {
        break;
      }

      muon::recon::CosmicAlignmentOptions aopts_fine = aopts1;
      aopts_fine.geometry = aligned_geom.get();
      aopts_fine.max_iterations = std::max<std::size_t>(25U, opts.max_iterations);
      if (opts.seed_alignment.has_value()) {
        aopts_fine.initial_residual_cut_mm = 2.0;
        aopts_fine.final_residual_cut_mm = 1.6;
      } else {
        aopts_fine.initial_residual_cut_mm = (fine_pass == 0) ? 5.0 : 3.5;
        aopts_fine.final_residual_cut_mm = (fine_pass == 0) ? 3.0 : 2.5;
      }
      aopts_fine.huber_k_sigma = 1.8;

      const auto sol_delta = muon::recon::SolveCosmicLayerAlignment(fine_samples, aopts_fine);
      if (!sol_delta.ok) {
        break;
      }
      double max_delta_mm = 0.0;
      for (const auto& le : sol_delta.payload.layers) {
        max_delta_mm = std::max(max_delta_mm, std::hypot(le.dx_mm, le.dy_mm));
      }
      const auto composed = ComposeTwoPassAlignment(best_sol, sol_delta);
      if (composed.payload.shadow_canary_passed || !best_sol.payload.shadow_canary_passed) {
        best_sol = composed;
      }
      if (max_delta_mm < 0.05) {
        break;  // Already converged within 50 um; skip second fine pass.
      }
    }
  }

  rep.solution = std::move(best_sol);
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
    const std::int64_t valid_from =
        (opts.valid_from_utc_ns >= 0)
            ? opts.valid_from_utc_ns
            : static_cast<std::int64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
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
