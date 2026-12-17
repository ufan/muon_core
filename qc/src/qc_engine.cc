#include "muon/qc/qc_engine.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/planar_edm.hh"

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

QcEngine::QcEngine() { RegisterBuiltinQcComponents(); }

QcEngine::~QcEngine() = default;

bool QcEngine::Configure(const QcProfile& profile,
                         const muon::pipeline::ConditionsBundle& conds,
                         const muon::edm::BatchSchema& schema,
                         std::string& error_out) {
  RegisterBuiltinQcComponents();
  std::lock_guard<std::mutex> lk(mu_);
  profile_ = profile;
  conds_ = conds;
  schema_ = schema;
  configured_ = false;
  geom_ = conds.geometry;
  events_slot_ = schema.FindSlot("events");
  clusters_slot_ = schema.FindSlot("event.clusters");
  if (clusters_slot_ == muon::edm::kInvalidSlotId) {
    clusters_slot_ = schema.FindSlot("clusters");
  }
  tracks_slot_ = schema.FindSlot("tracks.world");
  if (tracks_slot_ == muon::edm::kInvalidSlotId) {
    tracks_slot_ = schema.FindSlot("tracks");
  }
  total_events_ = 0U;
  total_clusters_ = 0U;
  total_tracks_ = 0U;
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
    if (!comp->Configure(profile_, conds, schema, error_out)) {
      return false;
    }
    components_.push_back(std::move(comp));
  }
  configured_ = true;
  return true;
}

void QcEngine::Observe(const muon::edm::BatchFrame& frame) {
  std::lock_guard<std::mutex> lk(mu_);
  if (events_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(events_slot_)) {
    total_events_ += frame.ConstColumn<muon::edm::EventHeader>(events_slot_).size();
  }
  if (clusters_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
    total_clusters_ += frame.ConstColumn<muon::edm::Cluster1D>(clusters_slot_).size();
  }
  if (tracks_slot_ != muon::edm::kInvalidSlotId && frame.SlotWritten(tracks_slot_)) {
    total_tracks_ += frame.ConstColumn<muon::edm::Track>(tracks_slot_).size();
  }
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

  if (geom_ && geom_->layer_count() > 0U) {
    const bool has_dut = geom_->HasDutLayers();
    double min_wx = std::numeric_limits<double>::max();
    double min_wy = std::numeric_limits<double>::max();
    double min_z = std::numeric_limits<double>::max();
    double max_z = std::numeric_limits<double>::lowest();
    double fc_per_adc = 0.0;
    for (const auto& lg : geom_->layers()) {
      if (has_dut && lg.role == muon::conditions::LayerRole::kDut) continue;
      if (lg.size_x_mm > 0.0) min_wx = std::min(min_wx, lg.size_x_mm);
      if (lg.size_y_mm > 0.0) min_wy = std::min(min_wy, lg.size_y_mm);
      const double z_eff = lg.z_mm + lg.alignment_params[2];
      min_z = std::min(min_z, z_eff);
      max_z = std::max(max_z, z_eff);
      if (fc_per_adc <= 0.0 && lg.x_plane.fc_per_adc() > 0.0) {
        fc_per_adc = lg.x_plane.fc_per_adc();
      }
    }
    if (min_wx < std::numeric_limits<double>::max()) report.detector_aperture_x_mm = min_wx;
    if (min_wy < std::numeric_limits<double>::max()) report.detector_aperture_y_mm = min_wy;
    if (max_z > min_z) report.detector_lever_arm_z_mm = max_z - min_z;
    if (fc_per_adc > 0.0) report.adc_clip_charge_fc = 16384.0 * fc_per_adc;
    const auto rot = geom_->site_rotation_deg();
    const double eff_roll = live_roll_override_deg_.value_or(rot[0]);
    const double eff_pitch = live_pitch_override_deg_.value_or(rot[1]);
    // Net polar tilt from zenith cos(tilt) = cos(roll)*cos(pitch)
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    const double cos_tilt =
        std::clamp(std::cos(eff_roll * kDegToRad) * std::cos(eff_pitch * kDegToRad), -1.0, 1.0);
    report.detector_pitch_tilt_deg = std::acos(std::fabs(cos_tilt)) / kDegToRad;
  }

  QcEvalContext ctx{};
  ctx.profile = &profile_;
  ctx.geometry = geom_.get();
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
  total_events_ = 0U;
  total_clusters_ = 0U;
  total_tracks_ = 0U;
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
