#include "muon/calibration/alignment_calibrator.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_map>

#include "calib_v3_helpers.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/ids.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::calibration {

namespace {

using namespace muon::edm;
using namespace muon::pipeline;
namespace v3 = muon::conditions::v3;

void ApplyBindingOverridesToConfig(PipelineConfig& cfg,
                                   const AlignmentCalibrationOptions& opts) {
  if (opts.conditions_binding.has_value()) {
    cfg.conditions.binding = *opts.conditions_binding;
  }
  if (!opts.conditions_db_path.empty()) {
    cfg.conditions.binding.db_path = opts.conditions_db_path;
    cfg.conditions.binding.package_dir.reset();
    if (!cfg.conditions.binding.spec.defaults.source.empty()) {
      cfg.conditions.binding.spec.sources.erase(cfg.conditions.binding.spec.defaults.source);
      cfg.conditions.binding.spec.defaults.source.clear();
    }
    cfg.conditions.binding.spec.sources.erase("base");
  }
  if (!opts.conditions_package_dir.empty()) {
    cfg.conditions.binding.package_dir = opts.conditions_package_dir;
    cfg.conditions.binding.db_path.reset();
    if (!cfg.conditions.binding.spec.defaults.source.empty()) {
      cfg.conditions.binding.spec.sources.erase(cfg.conditions.binding.spec.defaults.source);
      cfg.conditions.binding.spec.defaults.source.clear();
    }
    cfg.conditions.binding.spec.sources.erase("base");
  }
  if (!opts.candidate_overlays.empty()) {
    cfg.conditions.binding.candidate_overlay_paths = opts.candidate_overlays;
    if (cfg.conditions.binding.spec.defaults.condition_set.empty() ||
        cfg.conditions.binding.spec.defaults.condition_set == v3::kConditionSetLiveOnline) {
      for (const auto& ov : opts.candidate_overlays) {
        if (muon::calibration::detail::OverlayPrefersLatestReconciled(ov)) {
          cfg.conditions.binding.spec.defaults.condition_set = v3::kConditionSetLatestReconciled;
          break;
        }
      }
    }
  }
  for (const auto& ov : opts.cli_overrides) {
    cfg.conditions.binding.cli_overrides.push_back(ov);
  }
  if (!opts.run_id.empty()) {
    cfg.conditions.run_id = opts.run_id;
    cfg.conditions.binding.run_id = opts.run_id;
  }
  if (!opts.dut_layers.empty()) cfg.tuning.dut_chambers = opts.dut_layers;
  if (!opts.disabled_layers.empty()) cfg.tuning.disabled_chambers = opts.disabled_layers;
  if (!opts.hot_mask_spec.empty()) cfg.tuning.hot_mask_spec = opts.hot_mask_spec;
  if (opts.hot_strip_occupancy_limit > 0.0) {
    cfg.tuning.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
  }
  if (!opts.clip_box.empty()) cfg.tuning.clip_box = opts.clip_box;
  if (opts.has_mount_rotation_deg) {
    cfg.tuning.has_override_pose_deg = true;
    cfg.tuning.override_pose_deg = opts.mount_rotation_deg;
  }
}

class AlignSampleCollectorSink final : public IDataSink {
 public:
  AlignSampleCollectorSink(std::shared_ptr<const v3::PlanarEffectiveGeometry> eff_geom,
                           std::vector<std::int32_t> dut_chambers,
                           bool fine_closest_inlier)
      : eff_geom_(std::move(eff_geom)),
        dut_chambers_(std::move(dut_chambers)),
        fine_closest_inlier_(fine_closest_inlier) {}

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
    const v3::PlanarEffectiveGeometry* frame_geom = eff_geom_.get();
    if (const auto& op = frame.conditions_slice_opaque()) {
      const auto* sl = static_cast<const v3::ConditionsSlice*>(op.get());
      if (sl != nullptr) {
        if (const auto dg = sl->GetDerived<v3::PlanarEffectiveGeometry>()) {
          frame_geom = dg.get();
        }
      }
    }

    const auto& sp_tbl = frame.ConstColumn<SpacePoint>(sp_slot_);
    const auto& tr_tbl = frame.ConstColumn<Track>(tracks_slot_);
    const std::size_t n_layers =
        (frame_geom != nullptr && !frame_geom->chambers.empty()) ? frame_geom->chambers.size() : 3U;

    auto is_dut_fn = [&](std::int32_t cid) -> bool {
      return std::find(dut_chambers_.begin(), dut_chambers_.end(), cid) != dut_chambers_.end();
    };
    std::size_t n_ref_layers = n_layers;
    if (frame_geom != nullptr && !dut_chambers_.empty()) {
      std::size_t trk = 0U;
      for (const auto& ch : frame_geom->chambers) {
        if (ch.enabled && !is_dut_fn(ch.chamber_id)) ++trk;
      }
      if (trk >= 2U) n_ref_layers = trk;
    }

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
        const bool is_dut = is_dut_fn(sp->layer);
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
          better = (chosen[l] == nullptr) || (d2 < best_d2[l]);
        } else {
          better = (chosen[l] == nullptr) || (q > best_q[l] + 1e-6) ||
                   (std::fabs(q - best_q[l]) <= 1e-6 && d2 < best_d2[l]);
        }
        if (better) {
          chosen[l] = sp;
          best_d2[l] = d2;
          best_q[l] = q;
        }
      }

      std::size_t count = 0U;
      for (const auto* sp : chosen) {
        if (sp != nullptr) ++count;
      }
      if (count < n_layers) continue;

      muon::recon::AlignmentTrackSample sample;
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
        sample.sigma_x_mm.push_back(std::sqrt(std::max(1e-4, static_cast<double>(sp->cov_xx))));
        sample.sigma_y_mm.push_back(std::sqrt(std::max(1e-4, static_cast<double>(sp->cov_yy))));
      }
      samples.push_back(std::move(sample));
    }
    return true;
  }

  bool Close(std::string& /*error_out*/) override { return true; }

  std::vector<muon::recon::AlignmentTrackSample> samples{};

 private:
  std::shared_ptr<const v3::PlanarEffectiveGeometry> eff_geom_;
  std::vector<std::int32_t> dut_chambers_;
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
    const PipelineConfig& template_cfg,
    const AlignmentCalibrationOptions& opts,
    bool fine_closest_inlier,
    std::shared_ptr<const v3::PlanarEffectiveGeometry>& geom_out,
    v3::ConditionsReceipt& receipt_out,
    std::vector<muon::recon::AlignmentTrackSample>& samples_out,
    std::string& error_out,
    std::size_t* files_processed_out = nullptr,
    std::string* stop_reason_out = nullptr,
    std::string* inferred_detector_model_out = nullptr,
    std::optional<std::int64_t>* min_observed_utc_ns_out = nullptr) {
  samples_out.clear();
  std::size_t processed = 0U;
  std::string stop_reason = "all_files_processed";
  auto consider_utc_ts = [&](std::int64_t ts) {
    if (min_observed_utc_ns_out == nullptr) return;
    if (ts >= muon::calibration::detail::kMinValidUtcEpochNs &&
        (!min_observed_utc_ns_out->has_value() || ts < **min_observed_utc_ns_out)) {
      *min_observed_utc_ns_out = ts;
    }
  };

  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = template_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const auto ext = std::filesystem::path(fpath).extension().string();
      cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    ApplyBindingOverridesToConfig(cfg, opts);

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    if (opts.source_factory && !cfg.sources.empty()) {
      auto pre_src = opts.source_factory(cfg.sources[0], error_out);
      if (!pre_src) {
        error_out = "failed creating source for '" + fpath + "': " + error_out;
        return false;
      }
      if (const auto ts_opt = pre_src->InitialTimestampUtcNs(); ts_opt.has_value()) {
        consider_utc_ts(*ts_opt);
      }
      copts.preattached_sources[cfg.sources[0].id] = std::move(pre_src);
    }
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, error_out)) {
      error_out = "pipeline compile failed on '" + fpath + "': " + error_out;
      return false;
    }
    if (!geom_out && pipe->initial_conditions_slice()) {
      geom_out = pipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
      receipt_out = pipe->conditions_receipt();
      if (inferred_detector_model_out != nullptr && inferred_detector_model_out->empty()) {
        const auto cslot =
            v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId);
        const auto cmap = pipe->initial_conditions_slice()->Get<v3::PlanarChannelMap>(cslot);
        *inferred_detector_model_out =
            muon::calibration::detail::InferDetectorModelFromConditions(
                pipe->config().conditions.binding, geom_out.get(), cmap.get());
      }
    }
    auto collector =
        std::make_shared<AlignSampleCollectorSink>(geom_out, opts.dut_layers, fine_closest_inlier);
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
    for (const auto& ep : pipe->exposure_epochs()) {
      consider_utc_ts(ep.valid_from_utc_ns);
    }
    if (receipt_out.entries.empty()) {
      receipt_out = pipe->conditions_receipt();
    }
    if (!geom_out && pipe->initial_conditions_slice()) {
      geom_out = pipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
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
  if (p1.tracks_used >= 6U && p1.rms_residual_before_mm > 0.0) {
    p.rms_residual_before_mm = std::max(p1.rms_residual_before_mm, p2.rms_residual_before_mm);
  }
  for (std::size_t i = 0U; i < p.layers.size(); ++i) {
    auto& dst = p.layers[i];
    const muon::recon::CosmicAlignmentLayerDiag* l1 = nullptr;
    for (const auto& cand : p1.layers) {
      if (cand.layer == dst.layer) {
        l1 = &cand;
        break;
      }
    }
    if (l1 == nullptr) continue;
    const double c2 = std::cos(dst.dphi_rad);
    const double s2 = std::sin(dst.dphi_rad);
    dst.dx_mm = c2 * l1->dx_mm - s2 * l1->dy_mm + dst.dx_mm;
    dst.dy_mm = s2 * l1->dx_mm + c2 * l1->dy_mm + dst.dy_mm;
    dst.dz_mm = l1->dz_mm + dst.dz_mm;
    dst.dphi_rad = l1->dphi_rad + dst.dphi_rad;
    if (!(dst.sigma_dx_mm > 0.0) && l1->sigma_dx_mm > 0.0) {
      dst.sigma_dx_mm = l1->sigma_dx_mm;
    }
    if (!(dst.sigma_dy_mm > 0.0) && l1->sigma_dy_mm > 0.0) {
      dst.sigma_dy_mm = l1->sigma_dy_mm;
    }
    if (!(dst.sigma_dphi_rad > 0.0) && l1->sigma_dphi_rad > 0.0) {
      dst.sigma_dphi_rad = l1->sigma_dphi_rad;
    }
    dst.mean_res_x_before_mm = l1->mean_res_x_before_mm;
    dst.mean_res_y_before_mm = l1->mean_res_y_before_mm;

    for (auto& ch : composed.alignment.chambers) {
      if (ch.chamber_id == dst.layer) {
        ch.dx_mm = dst.dx_mm;
        ch.dy_mm = dst.dy_mm;
        ch.dz_mm = dst.dz_mm;
        ch.dphi_z_rad = dst.dphi_rad;
        ch.sigma_dx_mm = dst.sigma_dx_mm;
        ch.sigma_dy_mm = dst.sigma_dy_mm;
        ch.sigma_dphi_z_rad = dst.sigma_dphi_rad;
      }
    }
  }
  (void)muon::recon::EvaluateAlignmentShadowCanary(composed);
  return composed;
}

bool BuildAlignmentDocument(const muon::recon::CosmicAlignmentSolution& sol,
                            const AlignmentCalibrationOptions& opts,
                            const std::map<std::string, std::string>& upstream_conditions,
                            std::string_view quality_grade,
                            const std::vector<std::string>& warnings,
                            v3::ConditionDocument& doc_out,
                            std::string& toml_out,
                            std::string& error_out) {
  v3::RegisterBuiltinConditionTypes();
  const auto codec = v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarAlignment::kTypeId);
  if (!codec) {
    error_out = "missing v3 codec for planar.alignment";
    return false;
  }

  v3::ConditionMeta meta{};
  meta.author = "muon-calibration";
  meta.created_utc =
      muon::calibration::detail::FormatUtcRfc3339Z(muon::calibration::detail::NowUtcNs());
  meta.detector_model =
      opts.detector_model.empty() ? sol.payload.detector_model : opts.detector_model;
  meta.pedigree = "CALIBRATED";
  meta.label = opts.trigger_reason.empty() ? std::string("cosmic-align") : opts.trigger_reason;
  meta.description = "CosmicTrackAligner Schur-complement internal planar alignment";

  if (!codec->Decompile(&sol.alignment, meta, doc_out, error_out)) {
    return false;
  }

  const nlohmann::json solver_params{
      {"max_iterations", opts.max_iterations},
      {"restrict_to_calib_core", opts.restrict_to_calib_core},
      {"enable_two_pass_refinement", opts.enable_two_pass_refinement},
      {"from_base_survey", opts.from_base_survey},
      {"min_tracks_for_qualification", opts.min_tracks_for_qualification},
  };
  const nlohmann::json diag{
      {"tracks_used", sol.payload.tracks_used},
      {"iterations_run", sol.payload.iterations_run},
      {"converged", sol.payload.converged},
      {"condition_number",
       std::isfinite(sol.payload.condition_number) ? sol.payload.condition_number : 0.0},
      {"rms_residual_before_mm", sol.payload.rms_residual_before_mm},
      {"rms_residual_after_mm", sol.payload.rms_residual_after_mm},
      {"shadow_canary_passed", sol.shadow_canary_passed},
      {"shadow_canary_reason", sol.payload.shadow_canary_reason},
  };
  const std::string rid = opts.run_id.empty()
                              ? (!opts.input_files.empty()
                                     ? std::filesystem::path(opts.input_files.front()).stem().string()
                                     : std::string("align-run"))
                              : opts.run_id;
  auto cert = muon::calibration::detail::BuildCalibrationCertificate(
      opts.input_files, rid, upstream_conditions, "AlignmentCalibrator", solver_params,
      quality_grade, warnings, diag);
  doc_out.set_calibration(std::move(cert));
  if (!codec->Validate(doc_out, error_out)) {
    return false;
  }
  return v3::FormatCondToml(doc_out, toml_out, error_out);
}

}  // namespace

AlignmentCalibrationReport RunAlignmentCalibration(const AlignmentCalibrationOptions& opts) {
  AlignmentCalibrationReport rep{};
  if (opts.input_files.empty()) {
    rep.error = "RunAlignmentCalibration requires at least one cosmic input file";
    return rep;
  }
  if (opts.config_path.empty()) {
    rep.error = "RunAlignmentCalibration requires --config <pipeline.toml>";
    return rep;
  }

  PipelineConfig orig_cfg;
  std::string err;
  if (!LoadPipelineConfigFromToml(opts.config_path, orig_cfg, err)) {
    rep.error = "failed loading alignment pipeline config '" + opts.config_path + "': " + err;
    return rep;
  }

  PipelineConfig pass1_cfg = orig_cfg;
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

  std::shared_ptr<const v3::PlanarEffectiveGeometry> eff_geom;
  std::string inferred_detector_model = opts.detector_model;
  std::optional<std::int64_t> min_observed_utc_ns;
  v3::ConditionsReceipt receipt{};
  muon::recon::CosmicAlignmentOptions aopts1{};
  muon::recon::CosmicAlignmentSolution best_sol{};

  auto has_nonzero_alignment = [](const v3::PlanarAlignment& aln) noexcept -> bool {
    for (const auto& ch : aln.chambers) {
      if (std::abs(ch.dx_mm) > 1e-6 || std::abs(ch.dy_mm) > 1e-6 ||
          std::abs(ch.dz_mm) > 1e-6 || std::abs(ch.dphi_z_rad) > 1e-7) {
        return true;
      }
    }
    return false;
  };

  auto init_seed_solution = [&](const v3::PlanarAlignment& seed,
                                muon::recon::CosmicAlignmentSolution& out_sol) {
    out_sol = muon::recon::CosmicAlignmentSolution{};
    out_sol.ok = true;
    out_sol.alignment = seed;
    out_sol.payload.tracks_used = 0U;
    out_sol.payload.layers.resize(aopts1.layer_count);
    for (std::size_t l = 0U; l < aopts1.layer_count; ++l) {
      out_sol.payload.layers[l].layer = static_cast<std::int32_t>(l);
      if (const auto* ch = seed.FindChamber(static_cast<std::int32_t>(l))) {
        out_sol.payload.layers[l].dx_mm = ch->dx_mm;
        out_sol.payload.layers[l].dy_mm = ch->dy_mm;
        out_sol.payload.layers[l].dz_mm = ch->dz_mm;
        out_sol.payload.layers[l].dphi_rad = ch->dphi_z_rad;
      }
    }
  };

  std::optional<v3::PlanarAlignment> active_seed = opts.seed_alignment;
  bool auto_seeded_from_conditions = false;

  // Probe active conditions when explicitly seeded or when auto-seeding from non-zero
  // active planar.alignment (unless --from-base-survey is requested).
  const bool want_auto_seed_probe = !active_seed.has_value() && !opts.from_base_survey &&
                                    opts.dut_layers.empty() && opts.enable_two_pass_refinement;
  if (active_seed.has_value() || want_auto_seed_probe) {
    PipelineConfig probe_cfg = orig_cfg;
    if (!probe_cfg.sources.empty()) {
      probe_cfg.sources[0].path = opts.input_files.front();
      const auto ext = std::filesystem::path(opts.input_files.front()).extension().string();
      probe_cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    ApplyBindingOverridesToConfig(probe_cfg, opts);
    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    if (opts.source_factory && !probe_cfg.sources.empty()) {
      std::string serr;
      if (auto pre_src = opts.source_factory(probe_cfg.sources[0], serr)) {
        if (const auto ts_opt = pre_src->InitialTimestampUtcNs();
            ts_opt.has_value() && *ts_opt >= muon::calibration::detail::kMinValidUtcEpochNs) {
          min_observed_utc_ns = *ts_opt;
        }
        copts.preattached_sources[probe_cfg.sources[0].id] = std::move(pre_src);
      }
    }
    std::unique_ptr<CompiledPipeline> pipe;
    if (PipelineCompiler::Compile(probe_cfg, copts, pipe, err)) {
      if (pipe->initial_conditions_slice()) {
        eff_geom = pipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
        if (inferred_detector_model.empty()) {
          const auto cslot =
              v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId);
          const auto cmap = pipe->initial_conditions_slice()->Get<v3::PlanarChannelMap>(cslot);
          inferred_detector_model = muon::calibration::detail::InferDetectorModelFromConditions(
              pipe->config().conditions.binding, eff_geom.get(), cmap.get());
        }
        if (want_auto_seed_probe) {
          const auto aslot =
              v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarAlignment::kTypeId);
          const auto cur_aln = pipe->initial_conditions_slice()->Get<v3::PlanarAlignment>(aslot);
          if (cur_aln && has_nonzero_alignment(*cur_aln)) {
            active_seed = *cur_aln;
            auto_seeded_from_conditions = true;
          }
        }
      }
      receipt = pipe->conditions_receipt();
    } else if (active_seed.has_value()) {
      rep.error = "seeded alignment compile failed: " + err;
      return rep;
    }
  }

  auto run_cold_start_pass1 = [&]() -> bool {
    std::vector<muon::recon::AlignmentTrackSample> pass1_samples;
    if (!CollectAlignmentSamplesForPass(pass1_cfg, opts, /*fine_closest_inlier=*/false, eff_geom,
                                        receipt, pass1_samples, err, &rep.files_processed,
                                        &rep.stop_reason, &inferred_detector_model,
                                        &min_observed_utc_ns)) {
      rep.error = err;
      return false;
    }
    aopts1.layer_count = (eff_geom && !eff_geom->chambers.empty()) ? eff_geom->chambers.size() : 3U;
    aopts1.max_iterations = opts.max_iterations;
    aopts1.detector_model =
        inferred_detector_model.empty() ? std::string("shentie") : inferred_detector_model;
    aopts1.trigger_reason = opts.trigger_reason;
    aopts1.eff_geometry = eff_geom.get();
    aopts1.dut_chambers = opts.dut_layers;
    aopts1.restrict_to_calib_core = opts.restrict_to_calib_core;
    best_sol = muon::recon::SolveCosmicLayerAlignment(pass1_samples, aopts1);
    return true;
  };

  if (active_seed.has_value()) {
    aopts1.layer_count = (eff_geom && !eff_geom->chambers.empty()) ? eff_geom->chambers.size() : 3U;
    aopts1.max_iterations = opts.max_iterations;
    aopts1.detector_model =
        inferred_detector_model.empty() ? std::string("shentie") : inferred_detector_model;
    aopts1.trigger_reason = opts.trigger_reason;
    aopts1.eff_geometry = eff_geom.get();
    aopts1.dut_chambers = opts.dut_layers;
    aopts1.restrict_to_calib_core = opts.restrict_to_calib_core;
    init_seed_solution(*active_seed, best_sol);
  } else {
    if (!run_cold_start_pass1()) {
      return rep;
    }
  }

  muon::calibration::detail::PopulateUpstreamFromReceipt(receipt, rep.upstream_conditions);
  rep.upstream_conditions.erase(std::string(v3::PlanarAlignment::kTypeId));
  rep.upstream_conditions.erase(std::string(v3::PlanarChamberResponse::kTypeId));

  AlignmentCalibrationOptions eff_opts = opts;
  eff_opts.detector_model =
      inferred_detector_model.empty() ? std::string("shentie") : inferred_detector_model;

  auto run_fine_passes = [&](bool seeded_mode) -> bool {
    bool composed_any = false;
    const int start_pass = seeded_mode ? 1 : 0;
    const int end_pass = 3;
    for (int fine_pass = start_pass; fine_pass < end_pass; ++fine_pass) {
      v3::ConditionDocument tmp_doc;
      std::string tmp_toml;
      if (!BuildAlignmentDocument(best_sol, eff_opts, rep.upstream_conditions, "PASS", {}, tmp_doc,
                                  tmp_toml, err)) {
        break;
      }
      static std::atomic<std::uint64_t> s_tmp_seq{0U};
      const auto seq = ++s_tmp_seq;
      const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
      TempFileGuard tmp_guard{};
      tmp_guard.path = std::filesystem::temp_directory_path() /
                       ("muon_align_fine_" + std::to_string(now_ns) + "_" +
                        std::to_string(seq) + ".cond.toml");
      std::ofstream ofs(tmp_guard.path, std::ios::binary | std::ios::trunc);
      if (!ofs.is_open()) break;
      ofs << tmp_toml;
      ofs.close();

      PipelineConfig fine_cfg = orig_cfg;
      for (auto& st : fine_cfg.stages) {
        if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
          st.params.Set("alignment_mode", "full_3d");
        } else if (fine_pass == 0 &&
                   (st.type == "RansacWeightedTrackFitter" ||
                    st.type == "Coupled3dRansacTrackFitter" ||
                    st.type == "LinearTrackFitter" ||
                    st.type == "Decoupled2dLinearTrackFitter" ||
                    st.type == "Decoupled2dRansacTrackFitter")) {
          fine_cfg.tuning.max_track_rmse_mm = std::max(fine_cfg.tuning.max_track_rmse_mm, 4.0);
          st.params.Set("inlier_threshold_mm", "4.0");
          st.params.Set("max_rmse_mm", "4.0");
        }
      }
      AlignmentCalibrationOptions fine_opts = opts;
      fine_opts.cli_overrides.push_back("planar.alignment=" + tmp_guard.path.string());

      std::shared_ptr<const v3::PlanarEffectiveGeometry> aligned_geom;
      v3::ConditionsReceipt fine_rec{};
      std::vector<muon::recon::AlignmentTrackSample> fine_samples;
      std::string err2;
      if (!CollectAlignmentSamplesForPass(fine_cfg, fine_opts, /*fine_closest_inlier=*/true,
                                          aligned_geom, fine_rec, fine_samples, err2,
                                          seeded_mode ? &rep.files_processed : nullptr,
                                          seeded_mode ? &rep.stop_reason : nullptr, nullptr,
                                          &min_observed_utc_ns) ||
          fine_samples.size() < 20U) {
        break;
      }

      muon::recon::CosmicAlignmentOptions aopts_fine = aopts1;
      aopts_fine.eff_geometry = aligned_geom.get();
      aopts_fine.max_iterations = std::max<std::size_t>(25U, opts.max_iterations);
      if (seeded_mode) {
        aopts_fine.initial_residual_cut_mm = 2.0;
        aopts_fine.final_residual_cut_mm = 1.6;
      } else {
        aopts_fine.initial_residual_cut_mm = (fine_pass == 0) ? 5.0 : 3.5;
        aopts_fine.final_residual_cut_mm = (fine_pass == 0) ? 3.0 : 2.5;
      }
      aopts_fine.huber_k_sigma = 1.8;

      const auto sol_delta = muon::recon::SolveCosmicLayerAlignment(fine_samples, aopts_fine);
      if (!sol_delta.ok) break;
      double max_delta_mm = 0.0;
      for (const auto& le : sol_delta.payload.layers) {
        max_delta_mm = std::max(max_delta_mm, std::hypot(le.dx_mm, le.dy_mm));
      }
      const auto composed = ComposeTwoPassAlignment(best_sol, sol_delta);
      if (composed.shadow_canary_passed || !best_sol.shadow_canary_passed) {
        best_sol = composed;
        composed_any = true;
      }
      if (max_delta_mm < 0.05) break;
    }
    return composed_any;
  };

  if (opts.enable_two_pass_refinement && best_sol.ok &&
      (active_seed.has_value() || best_sol.payload.tracks_used >= 20U) &&
      opts.dut_layers.empty()) {
    const bool composed_any = run_fine_passes(active_seed.has_value());
    if (auto_seeded_from_conditions && !composed_any) {
      // Auto-seeded active alignment failed to compose (e.g. corrupt prior); fall back to cold-start.
      if (!run_cold_start_pass1()) {
        return rep;
      }
      muon::calibration::detail::PopulateUpstreamFromReceipt(receipt, rep.upstream_conditions);
      rep.upstream_conditions.erase(std::string(v3::PlanarAlignment::kTypeId));
      rep.upstream_conditions.erase(std::string(v3::PlanarChamberResponse::kTypeId));
      eff_opts.detector_model =
          inferred_detector_model.empty() ? std::string("shentie") : inferred_detector_model;
      if (best_sol.ok && best_sol.payload.tracks_used >= 20U) {
        (void)run_fine_passes(/*seeded_mode=*/false);
      }
    }
  }

  rep.solution = std::move(best_sol);
  rep.shadow_canary_passed = rep.solution.shadow_canary_passed;

  // Stage-2 Input Dataset Qualification Gates:
  const bool tracks_ok = (rep.solution.payload.tracks_used >= opts.min_tracks_for_qualification);
  const bool cond_num_ok =
      std::isfinite(rep.solution.payload.condition_number) &&
      rep.solution.payload.condition_number > 0.0 &&
      rep.solution.payload.condition_number <= opts.max_condition_number;
  if (!tracks_ok) {
    rep.residual_warnings.push_back("insufficient_calib_core_tracks(" +
                                    std::to_string(rep.solution.payload.tracks_used) + "<" +
                                    std::to_string(opts.min_tracks_for_qualification) + ")");
  }
  if (!cond_num_ok) {
    rep.residual_warnings.push_back("condition_number_out_of_range");
  }
  if (!rep.shadow_canary_passed && !rep.solution.payload.shadow_canary_reason.empty()) {
    rep.residual_warnings.push_back(rep.solution.payload.shadow_canary_reason);
  }

  if (!rep.solution.ok || !tracks_ok || !cond_num_ok) {
    rep.quality_grade = "FAIL";
  } else if (rep.shadow_canary_passed) {
    rep.quality_grade = "PASS";
  } else {
    rep.quality_grade = "DEGRADED";
  }
  rep.ok = rep.solution.ok && tracks_ok && cond_num_ok;
  if (!rep.ok && rep.error.empty()) {
    rep.error = "Stage-2 alignment gate failed: tracks_used=" +
                std::to_string(rep.solution.payload.tracks_used) + " (min " +
                std::to_string(opts.min_tracks_for_qualification) +
                "), condition_number=" + std::to_string(rep.solution.payload.condition_number);
  }

  if (!rep.ok && rep.solution.alignment.chambers.empty()) {
    return rep;
  }

  v3::ConditionDocument doc;
  if (!BuildAlignmentDocument(rep.solution, eff_opts, rep.upstream_conditions, rep.quality_grade,
                              rep.residual_warnings, doc, rep.payload_toml, err)) {
    if (rep.error.empty()) {
      rep.error = "failed building v3 planar.alignment document: " + err;
    }
    rep.ok = false;
    return rep;
  }

  const bool want_write =
      !opts.out_candidate_file_or_dir.empty() || !opts.out_candidate_overlay_db.empty();
  if (want_write) {
    if (!rep.shadow_canary_passed && !opts.force_candidate) {
      rep.error = "shadow canary failed (" + rep.solution.payload.shadow_canary_reason +
                  "); refusing to write candidate without --force";
      rep.ok = false;
      return rep;
    }
    const std::int64_t eff_valid_from_ns =
        (opts.valid_from_utc_ns >= 0) ? opts.valid_from_utc_ns : min_observed_utc_ns.value_or(0);
    if (!muon::calibration::detail::WriteCandidateDocumentAndOverlay(
            doc, opts.out_candidate_file_or_dir, opts.out_candidate_overlay_db,
            eff_valid_from_ns, eff_opts.detector_model, rep.written_file, rep.blob_sha256,
            err)) {
      rep.error = "failed writing planar.alignment candidate: " + err;
      rep.ok = false;
      return rep;
    }
    rep.candidate_written = true;
  }

  return rep;
}

}  // namespace muon::calibration
