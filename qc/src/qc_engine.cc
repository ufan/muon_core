#include "muon/qc/qc_engine.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>

#include "muon/conditions/v3/registry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"

namespace muon::qc {

namespace {

struct RegistryState {
  mutable std::mutex mu{};
  std::map<std::string, QcComponentRegistry::FactoryFn> factories{};
};

RegistryState& GetRegistryState() {
  static RegistryState st;
  return st;
}

bool IsChamberExcludedAsDutOrDisabled(
    std::int32_t chamber_id,
    const muon::conditions::v3::PlanarEffectiveChamber& ch,
    const muon::pipeline::PipelineTuningConfig& tuning) noexcept {
  if (!ch.enabled) return true;
  if (std::find(tuning.disabled_chambers.begin(), tuning.disabled_chambers.end(), chamber_id) !=
      tuning.disabled_chambers.end()) {
    return true;
  }
  if (std::find(tuning.dut_chambers.begin(), tuning.dut_chambers.end(), chamber_id) !=
      tuning.dut_chambers.end()) {
    return true;
  }
  return false;
}

std::string MakeRegimeKey(const muon::conditions::v3::ConditionsSlice* slice) {
  if (slice == nullptr) return {};
  const auto& reg = muon::conditions::v3::ConditionTypeRegistry::Instance();
  std::string key;
  if (const auto ctx = slice->Get<muon::conditions::v3::StationContext>(
          reg.SlotForType(muon::conditions::v3::StationContext::kTypeId))) {
    key += ctx->noise_level + "|" + ctx->motion_state + "|" + ctx->regime_label;
  }
  if (const auto gas = slice->Get<muon::conditions::v3::GasOperatingState>(
          reg.SlotForType(muon::conditions::v3::GasOperatingState::kTypeId))) {
    key += "|" + gas->hv_state + "|" + gas->gas_protection_state + "|" + gas->gas_mode;
  }
  return key;
}

UsabilityStatus ClassifyUsability(const QcProfile& profile,
                                  const QcReport& report) noexcept {
  if (report.events_evaluated < profile.min_events_qc &&
      report.tracks_total < profile.min_tracks_qc) {
    return UsabilityStatus::kInconclusiveLowStats;
  }

  bool has_hard_reject = false;
  bool has_recalib = false;
  bool has_degraded = false;
  bool has_low_stats_only = false;

  for (const auto& f : report.findings) {
    if (f.severity == QcSeverity::kFail) {
      if (f.component_id == "alignment_residual_qc" ||
          f.component_id == "calibration_health_qc" ||
          f.check_id == "pull_mean" || f.check_id == "pull_mad_sigma" ||
          f.check_id == "align_residual_mean" || f.check_id == "rotational_shear") {
        has_recalib = true;
      } else {
        has_hard_reject = true;
      }
    } else if (f.severity == QcSeverity::kWarn) {
      if (f.component_id == "alignment_residual_qc" ||
          f.check_id == "pull_mean" || f.check_id == "align_residual_mean" ||
          f.check_id.find("align_res_mean") != std::string::npos) {
        has_recalib = true;
      } else {
        has_degraded = true;
      }
    } else if (f.severity == QcSeverity::kInconclusiveLowStats) {
      has_low_stats_only = true;
    }
  }

  if (has_hard_reject) {
    return UsabilityStatus::kRejectUnusable;
  }
  if (has_recalib) {
    return UsabilityStatus::kRecalibrationNeeded;
  }
  if (has_low_stats_only) {
    return UsabilityStatus::kInconclusiveLowStats;
  }
  if (has_degraded) {
    return UsabilityStatus::kDegradedUsable;
  }
  return UsabilityStatus::kScienceReady;
}

}  // namespace

QcComponentRegistry::QcComponentRegistry() = default;

QcComponentRegistry& QcComponentRegistry::Instance() {
  static QcComponentRegistry inst;
  return inst;
}

void QcComponentRegistry::Register(std::string id, FactoryFn factory) {
  auto& st = GetRegistryState();
  std::lock_guard<std::mutex> lk(st.mu);
  st.factories[std::move(id)] = std::move(factory);
}

std::unique_ptr<IQcComponent> QcComponentRegistry::Create(std::string_view id) const {
  auto& st = GetRegistryState();
  std::lock_guard<std::mutex> lk(st.mu);
  const auto it = st.factories.find(std::string(id));
  if (it == st.factories.end()) {
    return nullptr;
  }
  return it->second();
}

std::vector<std::string> QcComponentRegistry::ListIds() const {
  auto& st = GetRegistryState();
  std::lock_guard<std::mutex> lk(st.mu);
  std::vector<std::string> out;
  out.reserve(st.factories.size());
  for (const auto& [k, _] : st.factories) {
    out.push_back(k);
  }
  return out;
}

QcEngine::QcEngine() {
  RegisterBuiltinQcComponents();
  muon::conditions::v3::RegisterBuiltinAcceptanceModels();
}

QcEngine::~QcEngine() = default;

bool QcEngine::Configure(
    const QcProfile& profile,
    std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice,
    const muon::pipeline::PipelineTuningConfig& tuning,
    const muon::edm::BatchSchema& schema,
    std::string& error_out) {
  muon::pipeline::ConditionsBundle bundle{};
  bundle.initial_slice = std::move(slice);
  bundle.tuning = tuning;
  return Configure(profile, bundle, schema, error_out);
}

bool QcEngine::Configure(const QcProfile& profile,
                         const muon::pipeline::ConditionsBundle& conds,
                         const muon::edm::BatchSchema& schema,
                         std::string& error_out) {
  RegisterBuiltinQcComponents();
  muon::conditions::v3::RegisterBuiltinAcceptanceModels();
  std::lock_guard<std::mutex> lk(mu_);
  profile_ = profile;
  conds_ = conds;
  tuning_ = conds.tuning;
  schema_ = schema;
  configured_ = false;
  initial_slice_ = conds.initial_slice;
  latest_slice_ = initial_slice_;
  eff_geom_ = initial_slice_
                  ? initial_slice_->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>()
                  : nullptr;
  acceptance_model_ =
      muon::conditions::v3::AcceptanceModelRegistry::Instance().Create("planar.acceptance");
  epochs_.clear();
  last_regime_key_.clear();
  events_slot_ = schema.FindSlot("events");
  clusters_slot_ = schema.FindSlot("event.clusters");
  if (clusters_slot_ == muon::edm::kInvalidSlotId) {
    clusters_slot_ = schema.FindSlot("clusters");
  }
  tracks_slot_ = schema.FindSlot("tracks.world");
  if (tracks_slot_ == muon::edm::kInvalidSlotId) {
    tracks_slot_ = schema.FindSlot("tracks");
  }
  diags_slot_ = schema.FindSlot("event.chips.diag");
  if (diags_slot_ == muon::edm::kInvalidSlotId) {
    diags_slot_ = schema.FindSlot("chips.diag");
  }
  total_events_ = 0U;
  total_clusters_ = 0U;
  total_tracks_ = 0U;
  observed_adm_gain_f_.fill(0U);
  latest_observed_gain_f_ = 0U;
  reg0_gain_mismatch_digis_ = 0U;
  components_.clear();

  std::vector<std::string> ids = profile_.enabled_components;
  if (ids.empty()) {
    ids = QcComponentRegistry::Instance().ListIds();
  }
  for (const auto& id : ids) {
    auto comp = QcComponentRegistry::Instance().Create(id);
    if (!comp) {
      error_out = "unknown QC component: '" + id + "'";
      return false;
    }
    if (!comp->Configure(profile_, conds_, schema, error_out)) {
      return false;
    }
    components_.push_back(std::move(comp));
  }
  configured_ = true;
  return true;
}

void QcEngine::UpdateExposureEpochLocked(
    const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& frame_slice,
    std::int64_t frame_t0_ns,
    std::int64_t frame_t1_ns) {
  const std::string digest = frame_slice ? frame_slice->slice_digest_sha256 : std::string{};
  const std::string regime = MakeRegimeKey(frame_slice.get());

  bool start_new = epochs_.empty();
  if (!start_new) {
    const auto& cur = epochs_.back();
    if (digest != cur.slice_digest_sha256 || regime != last_regime_key_) {
      start_new = true;
    } else if (epoch_gap_ns_ > 0 && frame_t0_ns > cur.valid_to_utc_ns &&
               (frame_t0_ns - cur.valid_to_utc_ns) > epoch_gap_ns_) {
      start_new = true;
    }
  }

  if (start_new) {
    muon::conditions::v3::ExposureEpochSummary ep{};
    ep.epoch_idx = static_cast<std::uint32_t>(epochs_.size());
    ep.valid_from_utc_ns = frame_t0_ns;
    ep.valid_to_utc_ns = std::max(frame_t0_ns, frame_t1_ns);
    ep.valid_live_seconds =
        (ep.valid_to_utc_ns > ep.valid_from_utc_ns)
            ? static_cast<double>(ep.valid_to_utc_ns - ep.valid_from_utc_ns) * 1e-9
            : 0.0;
    ep.slice_digest_sha256 = digest;
    if (frame_slice) {
      if (const auto fc =
              frame_slice->GetDerived<muon::conditions::v3::StationFrameChain>()) {
        ep.T_level_from_det = fc->T_level_from_det;
        ep.T_site_from_det = fc->T_site_from_det;
      }
      if (acceptance_model_) {
        ep.acceptance_model = std::string(acceptance_model_->ModelId());
        std::string acc_err;
        (void)acceptance_model_->ComputeAcceptance(*frame_slice, ep.acceptance_state, acc_err);
      }
    }
    epochs_.push_back(std::move(ep));
    last_regime_key_ = regime;
  } else {
    auto& cur = epochs_.back();
    if (frame_t0_ns > 0 && (cur.valid_from_utc_ns == 0 || frame_t0_ns < cur.valid_from_utc_ns)) {
      cur.valid_from_utc_ns = frame_t0_ns;
    }
    if (frame_t1_ns > cur.valid_to_utc_ns) {
      cur.valid_to_utc_ns = frame_t1_ns;
    }
    if (cur.valid_to_utc_ns > cur.valid_from_utc_ns && cur.valid_from_utc_ns > 0) {
      cur.valid_live_seconds =
          static_cast<double>(cur.valid_to_utc_ns - cur.valid_from_utc_ns) * 1e-9;
    }
  }
}

void QcEngine::Observe(const muon::edm::BatchFrame& frame) {
  std::lock_guard<std::mutex> lk(mu_);
  constexpr std::int64_t kUtcEpochFloorNs = 1000000000000000000LL;
  const std::int64_t frame_ts = static_cast<std::int64_t>(frame.timestamp_ns());
  std::int64_t t_min = frame_ts;
  std::int64_t t_max = t_min;
  if (events_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(events_slot_)) {
    const auto& evs = frame.ConstColumn<muon::edm::EventHeader>(events_slot_);
    total_events_ += evs.size();
    for (const auto& ev : evs.rows()) {
      if (ev.t0_ns > 0U) {
        const auto ts = static_cast<std::int64_t>(ev.t0_ns);
        if (frame_ts == 0 || frame_ts < kUtcEpochFloorNs || ts >= kUtcEpochFloorNs) {
          if (t_min == 0 || ts < t_min) t_min = ts;
          if (ts > t_max) t_max = ts;
        }
      }
    }
  }
  if (clusters_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
    total_clusters_ += frame.ConstColumn<muon::edm::Cluster1D>(clusters_slot_).size();
  }
  if (tracks_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(tracks_slot_)) {
    total_tracks_ += frame.ConstColumn<muon::edm::Track>(tracks_slot_).size();
  }

  auto frame_slice = std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
      frame.conditions_slice_opaque());
  if (frame_slice) {
    latest_slice_ = frame_slice;
  } else {
    frame_slice = initial_slice_;
  }
  if (frame_slice) {
    if (const auto eg =
            frame_slice->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>()) {
      eff_geom_ = eg;
    }
  }
  if (diags_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(diags_slot_)) {
    std::shared_ptr<const muon::conditions::v3::PlanarChannelMap> cmap;
    if (frame_slice) {
      const auto& reg = muon::conditions::v3::ConditionTypeRegistry::Instance();
      cmap = frame_slice->Get<muon::conditions::v3::PlanarChannelMap>(
          reg.SlotForType(muon::conditions::v3::PlanarChannelMap::kTypeId));
    }
    const auto& diags = frame.ConstColumn<muon::edm::ChipDiag>(diags_slot_);
    for (const auto& cd : diags.rows()) {
      const std::uint8_t hw_f = muon::edm::ExtractValidAdas1128Reg0GainCode(cd);
      if (hw_f == 0U) continue;
      latest_observed_gain_f_ = hw_f;
      if (cd.adm < observed_adm_gain_f_.size()) {
        observed_adm_gain_f_[cd.adm] = hw_f;
      }
      double nominal_fc = 15.0 * muon::edm::kAdas1128FcCoeffPerGainCode;
      if (cmap && !cmap->adc_fc_per_lsb.empty()) {
        if (cd.adm < cmap->adc_fc_per_lsb.size() && cmap->adc_fc_per_lsb[cd.adm] > 0.0) {
          nominal_fc = cmap->adc_fc_per_lsb[cd.adm];
        } else {
          for (double v : cmap->adc_fc_per_lsb) {
            if (v > 0.0) {
              nominal_fc = v;
              break;
            }
          }
        }
      }
      const double hw_fc = static_cast<double>(hw_f) * muon::edm::kAdas1128FcCoeffPerGainCode;
      if (std::fabs(hw_fc - nominal_fc) > 1e-3 * std::max(1e-6, nominal_fc)) {
        reg0_gain_mismatch_digis_ +=
            (cd.hit_count > 0U) ? static_cast<std::uint64_t>(cd.hit_count) : 1ULL;
      }
    }
  }
  UpdateExposureEpochLocked(frame_slice, t_min, t_max);

  for (auto& c : components_) {
    c->Observe(frame);
  }
}

void QcEngine::SetRunMetadata(std::string run_id,
                              std::string run_dir,
                              std::size_t segments_checked,
                              std::uint64_t geometry_epoch_id) {
  std::lock_guard<std::mutex> lk(mu_);
  run_id_ = std::move(run_id);
  run_dir_ = std::move(run_dir);
  segments_checked_ = segments_checked;
  geometry_epoch_id_ = geometry_epoch_id;
}

void QcEngine::SetEpochGapThresholdNs(std::int64_t gap_ns) noexcept {
  std::lock_guard<std::mutex> lk(mu_);
  epoch_gap_ns_ = gap_ns;
}

void QcEngine::SetProfile(const QcProfile& profile) {
  std::lock_guard<std::mutex> lk(mu_);
  const bool same_components = (profile.enabled_components == profile_.enabled_components);
  profile_ = profile;
  if (configured_ && !same_components) {
    components_.clear();
    std::vector<std::string> ids = profile_.enabled_components;
    if (ids.empty()) {
      ids = QcComponentRegistry::Instance().ListIds();
    }
    std::string err_ignored;
    for (const auto& id : ids) {
      auto comp = QcComponentRegistry::Instance().Create(id);
      if (comp && comp->Configure(profile_, conds_, schema_, err_ignored)) {
        components_.push_back(std::move(comp));
      }
    }
  }
}

void QcEngine::SetLiveTiltOverrideDeg(std::optional<double> roll_deg,
                                      std::optional<double> pitch_deg) {
  std::lock_guard<std::mutex> lk(mu_);
  live_roll_override_deg_ = roll_deg;
  live_pitch_override_deg_ = pitch_deg;
}

QcProfile QcEngine::ActiveProfile() const {
  std::lock_guard<std::mutex> lk(mu_);
  return profile_;
}

std::vector<muon::conditions::v3::ExposureEpochSummary> QcEngine::BuildExposureEpochs() const {
  std::lock_guard<std::mutex> lk(mu_);
  return epochs_;
}

QcReport QcEngine::BuildReport() const {
  std::lock_guard<std::mutex> lk(mu_);
  QcReport report{};
  report.profile_id = profile_.profile_id;
  report.run_id = run_id_;
  report.run_dir = run_dir_;
  report.segments_checked = segments_checked_;
  report.geometry_epoch_id = geometry_epoch_id_;
  report.events_evaluated = total_events_;
  report.clusters_evaluated = total_clusters_;
  report.tracks_total = total_tracks_;
  report.exposure_epochs = epochs_;

  const auto* slice = latest_slice_ ? latest_slice_.get() : initial_slice_.get();
  const auto* eg = eff_geom_.get();
  if (eg != nullptr && !eg->chambers.empty()) {
    double min_wx = std::numeric_limits<double>::max();
    double min_wy = std::numeric_limits<double>::max();
    double min_z = std::numeric_limits<double>::max();
    double max_z = std::numeric_limits<double>::lowest();
    for (const auto& ch : eg->chambers) {
      if (IsChamberExcludedAsDutOrDisabled(ch.chamber_id, ch, tuning_)) continue;
      const double wx = ch.apertures.readout.max_x_mm - ch.apertures.readout.min_x_mm;
      const double wy = ch.apertures.readout.max_y_mm - ch.apertures.readout.min_y_mm;
      if (wx > 0.0) min_wx = std::min(min_wx, wx);
      if (wy > 0.0) min_wy = std::min(min_wy, wy);
      const double z_eff = ch.z_center_mm + ch.dz_mm;
      min_z = std::min(min_z, z_eff);
      max_z = std::max(max_z, z_eff);
    }
    if (min_wx < std::numeric_limits<double>::max()) report.detector_aperture_x_mm = min_wx;
    if (min_wy < std::numeric_limits<double>::max()) report.detector_aperture_y_mm = min_wy;
    if (max_z > min_z) report.detector_lever_arm_z_mm = max_z - min_z;
  }

  double nominal_fc_per_lsb = 0.0;
  if (slice != nullptr) {
    const auto& reg = muon::conditions::v3::ConditionTypeRegistry::Instance();
    if (const auto cmap = slice->Get<muon::conditions::v3::PlanarChannelMap>(
            reg.SlotForType(muon::conditions::v3::PlanarChannelMap::kTypeId))) {
      for (double v : cmap->adc_fc_per_lsb) {
        if (v > 0.0) {
          nominal_fc_per_lsb = v;
          break;
        }
      }
    }
  }
  std::uint8_t hw_f = latest_observed_gain_f_;
  if (hw_f == 0U) {
    for (std::uint8_t f : observed_adm_gain_f_) {
      if (f != 0U) {
        hw_f = f;
        break;
      }
    }
  }
  report.observed_adc_gain_code_f = hw_f;
  report.reg0_gain_mismatch_digis = reg0_gain_mismatch_digis_;
  const double effective_fc_per_lsb =
      (hw_f > 0U) ? (static_cast<double>(hw_f) * muon::edm::kAdas1128FcCoeffPerGainCode)
                  : nominal_fc_per_lsb;
  if (effective_fc_per_lsb > 0.0) {
    report.adc_clip_charge_fc = 16384.0 * effective_fc_per_lsb;
  }

  constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
  if (live_roll_override_deg_.has_value() || live_pitch_override_deg_.has_value()) {
    const double eff_roll = live_roll_override_deg_.value_or(0.0);
    const double eff_pitch = live_pitch_override_deg_.value_or(0.0);
    const double cos_tilt =
        std::clamp(std::cos(eff_roll * kDegToRad) * std::cos(eff_pitch * kDegToRad), -1.0, 1.0);
    report.detector_pitch_tilt_deg = std::acos(std::fabs(cos_tilt)) / kDegToRad;
  } else if (slice != nullptr) {
    const auto fc = slice->GetDerived<muon::conditions::v3::StationFrameChain>();
    const bool use_override = tuning_.has_override_pose_deg && (!fc || !fc->has_extrinsics);
    if (use_override) {
      const double cos_tilt = std::clamp(
          std::cos(tuning_.override_pose_deg[0] * kDegToRad) *
              std::cos(tuning_.override_pose_deg[1] * kDegToRad),
          -1.0, 1.0);
      report.detector_pitch_tilt_deg = std::acos(std::fabs(cos_tilt)) / kDegToRad;
    } else if (fc) {
      const double cos_tilt = std::clamp(fc->T_site_from_det.matrix_4x4[10], -1.0, 1.0);
      report.detector_pitch_tilt_deg = std::acos(std::fabs(cos_tilt)) / kDegToRad;
    }
  } else if (tuning_.has_override_pose_deg) {
    const double cos_tilt = std::clamp(
        std::cos(tuning_.override_pose_deg[0] * kDegToRad) *
            std::cos(tuning_.override_pose_deg[1] * kDegToRad),
        -1.0, 1.0);
    report.detector_pitch_tilt_deg = std::acos(std::fabs(cos_tilt)) / kDegToRad;
  }

  QcEvalContext ctx{};
  ctx.profile = &profile_;
  ctx.eff_geometry = eg;
  ctx.slice = slice;
  ctx.tuning = &tuning_;
  ctx.total_events = total_events_;
  ctx.total_clusters = total_clusters_;
  ctx.total_tracks = total_tracks_;

  for (const auto& c : components_) {
    c->Evaluate(ctx, report);
  }

  report.usability_status = ClassifyUsability(profile_, report);
  report.overall_pass = (report.usability_status == UsabilityStatus::kScienceReady ||
                         report.usability_status == UsabilityStatus::kDegradedUsable);
  return report;
}

void QcEngine::Reset() {
  std::lock_guard<std::mutex> lk(mu_);
  latest_slice_ = initial_slice_;
  eff_geom_ = initial_slice_
                  ? initial_slice_->GetDerived<muon::conditions::v3::PlanarEffectiveGeometry>()
                  : nullptr;
  total_events_ = 0U;
  total_clusters_ = 0U;
  total_tracks_ = 0U;
  observed_adm_gain_f_.fill(0U);
  latest_observed_gain_f_ = 0U;
  reg0_gain_mismatch_digis_ = 0U;
  epochs_.clear();
  last_regime_key_.clear();
  components_.clear();
  if (!configured_) {
    return;
  }
  std::vector<std::string> ids = profile_.enabled_components;
  if (ids.empty()) {
    ids = QcComponentRegistry::Instance().ListIds();
  }
  std::string err_ignored;
  for (const auto& id : ids) {
    auto comp = QcComponentRegistry::Instance().Create(id);
    if (comp && comp->Configure(profile_, conds_, schema_, err_ignored)) {
      components_.push_back(std::move(comp));
    }
  }
}

QcCollectorSink::QcCollectorSink(
    std::shared_ptr<QcEngine> engine,
    QcProfile profile,
    std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice,
    muon::pipeline::PipelineTuningConfig tuning)
    : engine_(std::move(engine)), profile_(std::move(profile)) {
  conds_.initial_slice = std::move(slice);
  conds_.tuning = std::move(tuning);
}

QcCollectorSink::QcCollectorSink(std::shared_ptr<QcEngine> engine,
                                 QcProfile profile,
                                 muon::pipeline::ConditionsBundle conds)
    : engine_(std::move(engine)),
      profile_(std::move(profile)),
      conds_(std::move(conds)) {}

bool QcCollectorSink::Open(const muon::edm::BatchSchema& schema, std::string& error_out) {
  if (!engine_) {
    error_out = "QcCollectorSink has null QcEngine";
    return false;
  }
  configured_ = engine_->Configure(profile_, conds_, schema, error_out);
  return configured_;
}

bool QcCollectorSink::Consume(const muon::edm::BatchFrame& frame, std::string& error_out) {
  if (!configured_) {
    error_out = "QcCollectorSink not opened";
    return false;
  }
  engine_->Observe(frame);
  return true;
}

bool QcCollectorSink::Close(std::string& /*error_out*/) { return true; }

}  // namespace muon::qc
