#include "muon/calibration/chamber_response_tuner.hh"

#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_map>
#include <vector>

#include "calib_v3_helpers.hh"
#include "muon/calibration/alignment_calibrator.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/pipeline_compiler.hh"

namespace muon::calibration {

namespace {

using namespace muon::edm;
using namespace muon::pipeline;
namespace v3 = muon::conditions::v3;

constexpr double kPi = 3.14159265358979323846;

void ApplyTuningBinding(PipelineConfig& cfg, const ChamberResponseTuningOptions& opts) {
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
  cfg.tuning.scorer_mode = opts.scorer_mode;
}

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

void ChamberGlobalToLocal(const v3::PlanarEffectiveChamber& ch,
                          double gx,
                          double gy,
                          double& lx,
                          double& ly) noexcept {
  const double c = std::cos(ch.dphi_z_rad);
  const double s = std::sin(ch.dphi_z_rad);
  const double rx = gx - ch.dx_mm;
  const double ry = gy - ch.dy_mm;
  lx = c * rx + s * ry;
  ly = -s * rx + c * ry;
}

double TagProbeMatchRadiusMm(const v3::PlanarEffectiveGeometry* geom,
                             std::int32_t cid) noexcept {
  if (geom == nullptr) return 15.0;
  const auto* ch = geom->FindChamber(cid);
  if (ch == nullptr) return 15.0;
  const auto* vx = ch->FindView("X");
  const auto* vy = ch->FindView("Y");
  const double px = (vx != nullptr && vx->pitch_mm > 0.05) ? vx->pitch_mm : 1.6;
  const double py = (vy != nullptr && vy->pitch_mm > 0.05) ? vy->pitch_mm : px;
  const double pitch = std::max(px, py);
  const double sx = ch->apertures.readout.max_x_mm - ch->apertures.readout.min_x_mm;
  const double sy = ch->apertures.readout.max_y_mm - ch->apertures.readout.min_y_mm;
  const double min_size = std::max(20.0, std::min(sx, sy));
  return std::clamp(10.0 * pitch, 4.0, std::min(15.0, 0.08 * min_size));
}

const SpacePoint* SelectCleanTagPoint(const std::vector<const SpacePoint*>& cands,
                                      const v3::PlanarEffectiveGeometry* geom,
                                      std::int32_t cid) noexcept {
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
  if (geom != nullptr) {
    if (const auto* ch = geom->FindChamber(cid); ch != nullptr && ch->log_w0 > 0.5) {
      q_mpv = std::clamp(std::exp(ch->log_w0), 10.0, 300.0);
    }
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
  TuningCollectorSink(std::shared_ptr<const v3::PlanarEffectiveGeometry> geom,
                      std::vector<std::int32_t> dut_chambers,
                      std::vector<std::int32_t> disabled_chambers)
      : geom_(std::move(geom)),
        dut_chambers_(std::move(dut_chambers)),
        disabled_chambers_(std::move(disabled_chambers)) {
    const std::size_t nl = (geom_ && !geom_->chambers.empty()) ? geom_->chambers.size() : 3U;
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

  std::string_view Name() const noexcept override { return "chamber_response_collector"; }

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

  bool is_dut(std::int32_t cid) const noexcept {
    return std::find(dut_chambers_.begin(), dut_chambers_.end(), cid) != dut_chambers_.end();
  }
  bool is_disabled(std::int32_t cid) const noexcept {
    if (std::find(disabled_chambers_.begin(), disabled_chambers_.end(), cid) !=
        disabled_chambers_.end()) {
      return true;
    }
    if (geom_) {
      if (const auto* ch = geom_->FindChamber(cid); ch != nullptr && !ch->enabled) {
        return true;
      }
    }
    return false;
  }
  bool is_tracker(std::int32_t cid) const noexcept {
    return !is_dut(cid) && !is_disabled(cid);
  }

  bool Consume(const BatchFrame& frame, std::string& /*error_out*/) override {
    if (events_slot_ != kInvalidSlotId && frame.SlotWritten(events_slot_)) {
      events_seen += frame.ConstColumn<EventHeader>(events_slot_).size();
    }
    if (hits_slot_ != kInvalidSlotId && frame.SlotWritten(hits_slot_)) {
      const auto& hits = frame.ConstColumn<StripHit>(hits_slot_);
      for (const auto& h : hits.rows()) {
        if (!is_tracker(h.layer)) continue;
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.layer)) << 24U) |
            (static_cast<std::uint64_t>(static_cast<std::uint8_t>(h.axis)) << 16U) |
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(std::max<int>(0, h.strip)));
        ++strip_counts[key];
      }
    } else if (clusters_slot_ != kInvalidSlotId && frame.SlotWritten(clusters_slot_)) {
      const auto& cls = frame.ConstColumn<Cluster1D>(clusters_slot_);
      for (const auto& c : cls.rows()) {
        if (!is_tracker(c.layer)) continue;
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

    if (nl >= 3U) {
      for (const auto& [_, sps] : by_ev) {
        std::vector<std::vector<const SpacePoint*>> by_l(nl);
        for (const SpacePoint* p : sps) {
          by_l[static_cast<std::size_t>(p->layer)].push_back(p);
        }
        for (std::size_t probe = 0U; probe < nl; ++probe) {
          if (is_disabled(static_cast<std::int32_t>(probe))) continue;
          std::vector<const SpacePoint*> tag_pts;
          bool clean = true;
          for (std::size_t l = 0U; l < nl; ++l) {
            if (l == probe) continue;
            if (!is_tracker(static_cast<std::int32_t>(l))) continue;
            const SpacePoint* tag =
                SelectCleanTagPoint(by_l[l], geom_.get(), static_cast<std::int32_t>(l));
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
          const auto* pch = geom_ ? geom_->FindChamber(static_cast<std::int32_t>(probe)) : nullptr;
          const double zp = (pch != nullptr) ? (pch->z_center_mm + pch->dz_mm) : 0.0;
          const double px = sx * inv_n + kx * (zp - zb);
          const double py = sy * inv_n + ky * (zp - zb);
          if (pch != nullptr) {
            double lx = px, ly = py;
            ChamberGlobalToLocal(*pch, px, py, lx, ly);
            if (!pch->apertures.calib_core.Contains(lx, ly)) continue;
          }
          ++tp_tags_2d[probe];
          const double match_r = TagProbeMatchRadiusMm(geom_.get(), static_cast<std::int32_t>(probe));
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

    std::size_t trk_count = 0U;
    for (std::size_t l = 0U; l < nl; ++l) {
      if (is_tracker(static_cast<std::int32_t>(l))) ++trk_count;
    }

    for (const auto& tr : tr_tbl.rows()) {
      if (!IsTrackFullPlane(tr.quality_flags)) continue;
      if (tr.frame_id != kTrackFrameDetector) continue;
      const auto it = by_ev.find(tr.event_key);
      if (it == by_ev.end() || it->second.size() < trk_count) continue;

      std::vector<const SpacePoint*> chosen(nl, nullptr);
      std::vector<double> best_d2(nl, 25.0);
      for (const SpacePoint* sp : it->second) {
        const auto l = static_cast<std::size_t>(sp->layer);
        if (is_disabled(sp->layer)) continue;
        const bool dut_ch = is_dut(sp->layer);
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double rx = sp->x_mm - (tr.x0_mm + tr.kx * dz);
        const double ry = sp->y_mm - (tr.y0_mm + tr.ky * dz);
        const double d2 = rx * rx + ry * ry;
        const double lim_d2 = dut_ch ? 225.0 : 25.0;
        if (d2 < std::min(best_d2[l], lim_d2)) {
          best_d2[l] = d2;
          chosen[l] = sp;
        }
      }
      bool complete = true;
      for (std::size_t l = 0U; l < nl; ++l) {
        if (!is_tracker(static_cast<std::int32_t>(l))) continue;
        if (chosen[l] == nullptr) {
          complete = false;
          break;
        }
      }
      if (!complete) continue;
      ++full_tracks_seen;
      if (tr.theta_deg < 2.0) ++vertical_tracks_seen;

      for (std::size_t l = 0U; l < nl; ++l) {
        const SpacePoint* sp = chosen[l];
        if (sp == nullptr) continue;
        const bool dut_ch = is_dut(sp->layer);
        const double dz = sp->z_mm - tr.ref_z_mm;
        const double px = tr.x0_mm + tr.kx * dz;
        const double py = tr.y0_mm + tr.ky * dz;
        const double rx = sp->x_mm - px;
        const double ry = sp->y_mm - py;

        double lx = sp->x_mm;
        double ly = sp->y_mm;
        const auto* ch = geom_ ? geom_->FindChamber(sp->layer) : nullptr;
        if (ch != nullptr) {
          ChamberGlobalToLocal(*ch, sp->x_mm, sp->y_mm, lx, ly);
        }
        layer_x_min[l] = std::min(layer_x_min[l], lx);
        layer_x_max[l] = std::max(layer_x_max[l], lx);
        layer_y_min[l] = std::min(layer_y_min[l], ly);
        layer_y_max[l] = std::max(layer_y_max[l], ly);

        const bool in_core =
            (ch == nullptr) ||
            (dut_ch ? ch->apertures.fiducial.Contains(lx, ly)
                    : ch->apertures.calib_core.Contains(lx, ly));
        if (!in_core) continue;

        const double sec_t = std::sqrt(1.0 + tr.kx * tr.kx + tr.ky * tr.ky);
        if (sp->x_charge_fc > 5.0f && sp->y_charge_fc > 5.0f &&
            layer_charges_fc[l].size() < 20000U) {
          layer_charges_fc[l].push_back(
              0.5 * (static_cast<double>(sp->x_charge_fc) + static_cast<double>(sp->y_charge_fc)) /
              sec_t);
        }

        const double drift_c =
            (ch != nullptr && ch->drift_broadening_mm_per_slope > 0.0)
                ? ch->drift_broadening_mm_per_slope
                : (0.116 * std::max(1.0, ch ? ch->drift_gap_mm : 5.0));
        const double s_mcs = 0.15;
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
        const double denom_x = dut_ch ? (var_mx + var_fit_x) : (var_mx - var_fit_x);
        const double denom_y = dut_ch ? (var_my + var_fit_y) : (var_my - var_fit_y);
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
  std::shared_ptr<const v3::PlanarEffectiveGeometry> geom_;
  std::vector<std::int32_t> dut_chambers_;
  std::vector<std::int32_t> disabled_chambers_;
  SlotId events_slot_{kInvalidSlotId};
  SlotId hits_slot_{kInvalidSlotId};
  SlotId clusters_slot_{kInvalidSlotId};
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

bool BuildChamberResponseDoc(const ChamberResponseTuningReport& rep,
                             const ChamberResponseTuningOptions& opts,
                             v3::ConditionDocument& doc_out,
                             std::string& toml_out,
                             std::string& error_out) {
  v3::RegisterBuiltinConditionTypes();
  const auto codec =
      v3::ConditionTypeRegistry::Instance().FindCodec(v3::PlanarChamberResponse::kTypeId);
  if (!codec) {
    error_out = "missing v3 codec for planar.chamber_response";
    return false;
  }

  v3::ConditionMeta meta{};
  meta.author = "muon-calibration";
  meta.created_utc =
      muon::calibration::detail::FormatUtcRfc3339Z(muon::calibration::detail::NowUtcNs());
  meta.detector_model = opts.detector_model.empty() ? std::string("shentie") : opts.detector_model;
  meta.pedigree = "CALIBRATED";
  meta.label = opts.profile_id.empty() ? std::string("chamber-response") : opts.profile_id;
  meta.description = "ChamberResponseTuner T1..T5 empirical response and gas gain calibration";

  if (!codec->Decompile(&rep.response, meta, doc_out, error_out)) {
    return false;
  }

  const nlohmann::json solver_params{
      {"profile_id", opts.profile_id},
      {"scorer_mode", opts.scorer_mode},
      {"min_tracks_for_qualification", opts.min_tracks_for_qualification},
      {"max_top_strip_occupancy", opts.max_top_strip_occupancy},
      {"min_tag_probe_eff", opts.min_tag_probe_eff},
  };
  const nlohmann::json diag{
      {"tracks_evaluated", rep.tracks_evaluated},
      {"top_strip_occupancy", rep.top_strip_occupancy},
      {"min_tracker_tag_probe_eff", rep.min_tracker_tag_probe_eff},
      {"vertical_spike_fraction", rep.vertical_spike_fraction},
      {"condition_number", rep.pull_condition_number},
      {"neg_control_events", rep.neg_control_events},
      {"neg_control_fake_tracks", rep.neg_control_fake_tracks},
      {"qualification_reason", rep.qualification_reason},
  };
  const std::string rid = opts.run_id.empty()
                              ? (!opts.input_files.empty()
                                     ? std::filesystem::path(opts.input_files.front()).stem().string()
                                     : std::string("tune-run"))
                              : opts.run_id;
  auto cert = muon::calibration::detail::BuildCalibrationCertificate(
      opts.input_files, rid, rep.upstream_conditions, "ChamberResponseTuner", solver_params,
      rep.quality_grade, rep.residual_warnings, diag);
  doc_out.set_calibration(std::move(cert));
  if (!codec->Validate(doc_out, error_out)) {
    return false;
  }
  return v3::FormatCondToml(doc_out, toml_out, error_out);
}

}  // namespace

ChamberResponseTuningReport RunChamberResponseTuning(const ChamberResponseTuningOptions& opts) {
  ChamberResponseTuningReport rep{};
  if (opts.input_files.empty()) {
    rep.error = "RunChamberResponseTuning requires at least one cosmic input file";
    return rep;
  }
  if (opts.config_path.empty()) {
    rep.error = "RunChamberResponseTuning requires --config <pipeline.toml>";
    return rep;
  }

  PipelineConfig base_cfg;
  std::string err;
  if (!LoadPipelineConfigFromToml(opts.config_path, base_cfg, err)) {
    rep.error = "failed loading tuning pipeline config '" + opts.config_path + "': " + err;
    return rep;
  }
  for (auto& st : base_cfg.stages) {
    if (st.type == "PlanarSpacePointBuilder" || st.type == "LayerSpacePointBuilder") {
      st.params.Set("enforce_hitrange", "false");
    }
  }

  std::shared_ptr<const v3::PlanarEffectiveGeometry> eff_geom;
  std::shared_ptr<const v3::PlanarChamberResponse> prev_resp;
  std::shared_ptr<const v3::PlanarAlignment> prev_align;
  std::shared_ptr<const v3::PlanarChannelMap> cmap;
  std::string inferred_detector_model = opts.detector_model;
  std::optional<std::int64_t> min_observed_utc_ns;
  v3::ConditionsReceipt receipt{};
  std::shared_ptr<TuningCollectorSink> collector;
  auto consider_utc_ts = [&](std::int64_t ts) {
    if (ts >= muon::calibration::detail::kMinValidUtcEpochNs &&
        (!min_observed_utc_ns.has_value() || ts < *min_observed_utc_ns)) {
      min_observed_utc_ns = ts;
    }
  };

  for (const auto& fpath : opts.input_files) {
    PipelineConfig cfg = base_cfg;
    if (!cfg.sources.empty()) {
      cfg.sources[0].path = fpath;
      const auto ext = std::filesystem::path(fpath).extension().string();
      cfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
    }
    ApplyTuningBinding(cfg, opts);

    CompileOptions copts{};
    copts.until_stage = "track_fitter";
    if (opts.source_factory && !cfg.sources.empty()) {
      auto pre_src = opts.source_factory(cfg.sources[0], err);
      if (!pre_src) {
        rep.error = "failed creating tuning source for '" + fpath + "': " + err;
        return rep;
      }
      if (const auto ts_opt = pre_src->InitialTimestampUtcNs(); ts_opt.has_value()) {
        consider_utc_ts(*ts_opt);
      }
      copts.preattached_sources[cfg.sources[0].id] = std::move(pre_src);
    }
    std::unique_ptr<CompiledPipeline> pipe;
    if (!PipelineCompiler::Compile(cfg, copts, pipe, err)) {
      rep.error = "tuning pipeline compile failed on '" + fpath + "': " + err;
      return rep;
    }
    if (!eff_geom && pipe->initial_conditions_slice()) {
      eff_geom = pipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
      const auto rslot =
          v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChamberResponse::kTypeId);
      prev_resp = pipe->initial_conditions_slice()->Get<v3::PlanarChamberResponse>(rslot);
      const auto aslot =
          v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarAlignment::kTypeId);
      prev_align = pipe->initial_conditions_slice()->Get<v3::PlanarAlignment>(aslot);
      const auto cslot =
          v3::ConditionTypeRegistry::Instance().SlotForType(v3::PlanarChannelMap::kTypeId);
      cmap = pipe->initial_conditions_slice()->Get<v3::PlanarChannelMap>(cslot);
      if (inferred_detector_model.empty()) {
        inferred_detector_model = muon::calibration::detail::InferDetectorModelFromConditions(
            pipe->config().conditions.binding, eff_geom.get(), cmap.get());
      }
      receipt = pipe->conditions_receipt();
      collector = std::make_shared<TuningCollectorSink>(eff_geom, opts.dut_layers,
                                                        opts.disabled_layers);
    }
    const std::string out_id =
        pipe->config().outputs.empty() ? std::string("default") : pipe->config().outputs[0].id;
    if (!collector || !pipe->AttachSink(out_id, collector, err) || !pipe->Run(err)) {
      rep.error = "tuning pipeline run failed on '" + fpath + "': " + (err.empty() ? "no collector" : err);
      return rep;
    }
    for (const auto& ep : pipe->exposure_epochs()) {
      consider_utc_ts(ep.valid_from_utc_ns);
    }
  }

  if (!eff_geom || !collector) {
    rep.error = "failed to resolve v3 PlanarEffectiveGeometry or collect tuning statistics";
    return rep;
  }

  muon::calibration::detail::PopulateUpstreamFromReceipt(receipt, rep.upstream_conditions);
  rep.upstream_conditions.erase(std::string(v3::PlanarChamberResponse::kTypeId));
  rep.tracks_evaluated = collector->full_tracks_seen;

  if (prev_resp) {
    rep.response.gas_gain_model = prev_resp->gas_gain_model;
  }
  const std::size_t nl = eff_geom->chambers.size();
  rep.response.chambers.resize(nl);
  rep.chamber_diagnostics.resize(nl);

  double min_scale = 1e9;
  double max_scale = 0.0;
  for (std::size_t l = 0U; l < nl; ++l) {
    const auto& ch = eff_geom->chambers[l];
    auto& cr = rep.response.chambers[l];
    auto& cd = rep.chamber_diagnostics[l];
    cr.chamber_id = ch.chamber_id;
    cr.enabled = !collector->is_disabled(ch.chamber_id);
    cr.ref_mesh_hv_v = (ch.ref_mesh_hv_v > 0.0) ? ch.ref_mesh_hv_v : 880.0;
    cr.log_w0 = (ch.log_w0 > 0.1) ? ch.log_w0 : std::log(45.0);
    cr.pos_sigma_scale = (ch.pos_sigma_scale > 0.0) ? ch.pos_sigma_scale : 1.0;
    cr.drift_broadening_mm_per_slope =
        (ch.drift_broadening_mm_per_slope > 0.0) ? ch.drift_broadening_mm_per_slope : 0.58;
    for (const auto& v : ch.views) {
      cr.views.push_back(v3::PlanarViewResponse{v.view_id, v.eff, v.sigma_eff});
    }
    if (cr.views.empty()) {
      cr.views.push_back(v3::PlanarViewResponse{"X", 1.0, 0.0});
      cr.views.push_back(v3::PlanarViewResponse{"Y", 1.0, 0.0});
    }
    cd.chamber_id = ch.chamber_id;
    cd.empirical_apertures = ch.apertures;

    // T1 empirical aperture check
    if (!collector->is_dut(ch.chamber_id) && collector->full_tracks_seen >= 30U &&
        collector->layer_x_max[l] > collector->layer_x_min[l] &&
        collector->layer_y_max[l] > collector->layer_y_min[l]) {
      const double rx_min = std::min(ch.apertures.readout.min_x_mm, collector->layer_x_min[l]);
      const double rx_max = std::max(ch.apertures.readout.max_x_mm, collector->layer_x_max[l]);
      const double ry_min = std::min(ch.apertures.readout.min_y_mm, collector->layer_y_min[l]);
      const double ry_max = std::max(ch.apertures.readout.max_y_mm, collector->layer_y_max[l]);
      cd.empirical_apertures.readout = {rx_min, rx_max, ry_min, ry_max};
    }

    // Tag-and-probe view efficiency (with binomial uncertainty sigma_eff)
    if (l < collector->tp_tags_2d.size() && collector->tp_tags_2d[l] > 0U) {
      constexpr double kAreaRatio2D = (15.0 * 15.0) / (60.0 * 60.0 - 30.0 * 30.0);
      const double n_tags = static_cast<double>(collector->tp_tags_2d[l]);
      const double raw = static_cast<double>(collector->tp_hits_2d[l]) / n_tags;
      const double acc = std::clamp(kAreaRatio2D * static_cast<double>(collector->tp_sb_2d[l]) /
                                        n_tags,
                                    0.0, 0.99);
      const double net = std::clamp((raw - acc) / std::max(1e-6, 1.0 - acc), 0.0, 1.0);
      const double sig_eff =
          std::sqrt(std::max(1e-12, net * (1.0 - net) / std::max(1.0, n_tags)));
      cd.tag_probe_eff_x = net;
      cd.tag_probe_eff_y = net;
      for (auto& vw : cr.views) {
        vw.eff = net;
        vw.sigma_eff = sig_eff;
      }
    }

    // T2 Landau MPV -> log_w0
    if (collector->layer_charges_fc[l].size() >= 20U) {
      const double med_q = ComputeMedian(collector->layer_charges_fc[l]);
      const double mpv = std::clamp(med_q / 1.18, 10.0, 300.0);
      cd.mpv_charge_fc = mpv;
      cr.log_w0 = std::log(mpv);
    }

    // T3 Studentized pull MAD -> pos_sigma_scale
    if (collector->layer_pulls_x[l].size() >= 20U) {
      cd.loo_pull_mad_x = ComputeMadSigma(collector->layer_pulls_x[l]);
    }
    if (collector->layer_pulls_y[l].size() >= 20U) {
      cd.loo_pull_mad_y = ComputeMadSigma(collector->layer_pulls_y[l]);
    }
    if (collector->layer_pulls_x[l].size() >= 20U && collector->layer_pulls_y[l].size() >= 20U) {
      const double avg_mad = 0.5 * (cd.loo_pull_mad_x + cd.loo_pull_mad_y);
      cr.pos_sigma_scale = std::clamp(cr.pos_sigma_scale * avg_mad, 0.25, 3.0);
      cr.drift_broadening_mm_per_slope =
          std::clamp(cr.drift_broadening_mm_per_slope * avg_mad, 0.05, 1.80);
    }
    min_scale = std::min(min_scale, cr.pos_sigma_scale);
    max_scale = std::max(max_scale, cr.pos_sigma_scale);
  }
  rep.pull_condition_number =
      (min_scale > 1e-6 && max_scale >= min_scale) ? (max_scale / min_scale) : 1.0;

  double max_mad_dev = 0.0;
  for (const auto& cd : rep.chamber_diagnostics) {
    if (cd.loo_pull_mad_x > 0.0) max_mad_dev = std::max(max_mad_dev, std::fabs(cd.loo_pull_mad_x - 1.0));
    if (cd.loo_pull_mad_y > 0.0) max_mad_dev = std::max(max_mad_dev, std::fabs(cd.loo_pull_mad_y - 1.0));
  }

  // Self-consistent T3 second pass when MAD deviates > 15%
  if (max_mad_dev > 0.15 && collector->full_tracks_seen >= 30U) {
    v3::ConditionDocument tmp_doc;
    std::string tmp_toml;
    rep.quality_grade = "PASS";
    rep.qualification_reason = "PRE_REFINE";
    if (BuildChamberResponseDoc(rep, opts, tmp_doc, tmp_toml, err)) {
      static std::atomic<std::uint64_t> s_tmp_seq{0U};
      TempFileGuard tmp_guard{};
      tmp_guard.path = std::filesystem::temp_directory_path() /
                       ("muon_tune_ref_" + std::to_string(::getpid()) + "_" +
                        std::to_string(++s_tmp_seq) + ".cond.toml");
      std::ofstream ofs(tmp_guard.path, std::ios::binary | std::ios::trunc);
      if (ofs.is_open()) {
        ofs << tmp_toml;
        ofs.close();
        ChamberResponseTuningOptions ref_opts = opts;
        ref_opts.cli_overrides.push_back("planar.chamber_response=" + tmp_guard.path.string());

        std::shared_ptr<TuningCollectorSink> ref_collector;
        bool ref_ok = true;
        for (const auto& fpath : opts.input_files) {
          PipelineConfig rcfg = base_cfg;
          if (!rcfg.sources.empty()) {
            rcfg.sources[0].path = fpath;
            const auto ext = std::filesystem::path(fpath).extension().string();
            rcfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
          }
          ApplyTuningBinding(rcfg, ref_opts);
          CompileOptions copts{};
          copts.until_stage = "track_fitter";
          if (opts.source_factory && !rcfg.sources.empty()) {
            auto pre_src = opts.source_factory(rcfg.sources[0], err);
            if (!pre_src) {
              ref_ok = false;
              break;
            }
            copts.preattached_sources[rcfg.sources[0].id] = std::move(pre_src);
          }
          std::unique_ptr<CompiledPipeline> rpipe;
          if (!PipelineCompiler::Compile(rcfg, copts, rpipe, err)) {
            ref_ok = false;
            break;
          }
          if (!ref_collector && rpipe->initial_conditions_slice()) {
            auto rg = rpipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
            ref_collector =
                std::make_shared<TuningCollectorSink>(rg, opts.dut_layers, opts.disabled_layers);
          }
          const std::string out_id =
              rpipe->config().outputs.empty() ? std::string("default") : rpipe->config().outputs[0].id;
          if (!ref_collector || !rpipe->AttachSink(out_id, ref_collector, err) || !rpipe->Run(err)) {
            ref_ok = false;
            break;
          }
        }
        if (ref_ok && ref_collector && ref_collector->full_tracks_seen >= 30U) {
          min_scale = 1e9;
          max_scale = 0.0;
          for (std::size_t l = 0U; l < nl; ++l) {
            auto& cr = rep.response.chambers[l];
            auto& cd = rep.chamber_diagnostics[l];
            if (ref_collector->layer_pulls_x[l].size() >= 20U &&
                ref_collector->layer_pulls_y[l].size() >= 20U) {
              const double mx = ComputeMadSigma(ref_collector->layer_pulls_x[l]);
              const double my = ComputeMadSigma(ref_collector->layer_pulls_y[l]);
              const double avg2 = 0.5 * (mx + my);
              cr.pos_sigma_scale = std::clamp(cr.pos_sigma_scale * avg2, 0.25, 3.0);
              cr.drift_broadening_mm_per_slope =
                  std::clamp(cr.drift_broadening_mm_per_slope * avg2, 0.05, 1.80);
              cd.loo_pull_mad_x = mx / std::max(0.25, avg2);
              cd.loo_pull_mad_y = my / std::max(0.25, avg2);
            }
            min_scale = std::min(min_scale, cr.pos_sigma_scale);
            max_scale = std::max(max_scale, cr.pos_sigma_scale);
          }
          rep.pull_condition_number =
              (min_scale > 1e-6 && max_scale >= min_scale) ? (max_scale / min_scale) : 1.0;
        }
      }
    }
  }

  if (inferred_detector_model.empty()) {
    inferred_detector_model = "shentie";
  }
  ChamberResponseTuningOptions eff_opts = opts;
  eff_opts.detector_model = inferred_detector_model;

  // Materialize temporary Response(1) for T4 negative control & T5 polish-align so
  // both evaluate the newly tuned response before any candidate DB write occurs.
  TempFileGuard tmp_resp1_guard{};
  auto ensure_tmp_resp1_file = [&](std::string& path_out, std::string& ferr) -> bool {
    if (!tmp_resp1_guard.path.empty()) {
      path_out = tmp_resp1_guard.path.string();
      return true;
    }
    v3::ConditionDocument tmp_doc;
    std::string tmp_toml;
    const std::string saved_grade = rep.quality_grade;
    const std::string saved_reason = rep.qualification_reason;
    if (rep.quality_grade.empty() || rep.quality_grade == "FAIL") {
      rep.quality_grade = "PASS";
    }
    if (rep.qualification_reason.empty() || rep.qualification_reason == "UNINITIALIZED") {
      rep.qualification_reason = "TEMP_RESPONSE_1";
    }
    const bool built = BuildChamberResponseDoc(rep, eff_opts, tmp_doc, tmp_toml, ferr);
    rep.quality_grade = saved_grade;
    rep.qualification_reason = saved_reason;
    if (!built) {
      return false;
    }
    static std::atomic<std::uint64_t> s_resp1_seq{0U};
    tmp_resp1_guard.path = std::filesystem::temp_directory_path() /
                           ("muon_tune_resp1_" + std::to_string(::getpid()) + "_" +
                            std::to_string(++s_resp1_seq) + ".cond.toml");
    std::ofstream ofs(tmp_resp1_guard.path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      ferr = "failed to open temporary chamber_response file: '" + tmp_resp1_guard.path.string() + "'";
      return false;
    }
    ofs << tmp_toml;
    ofs.flush();
    if (!ofs.good()) {
      ferr = "failed writing temporary chamber_response file: '" + tmp_resp1_guard.path.string() + "'";
      return false;
    }
    ofs.close();
    path_out = tmp_resp1_guard.path.string();
    return true;
  };

  // T4 Optional negative control (evaluated WITH the candidate Response(1) active)
  if (!opts.negative_control_files.empty()) {
    ChamberResponseTuningOptions neg_opts = opts;
    std::string tmp_resp1_path;
    std::string tmp_err;
    if (ensure_tmp_resp1_file(tmp_resp1_path, tmp_err)) {
      neg_opts.cli_overrides.push_back("planar.chamber_response=" + tmp_resp1_path);
    }
    auto neg_collector = std::make_shared<TuningCollectorSink>(eff_geom, opts.dut_layers,
                                                               opts.disabled_layers);
    for (const auto& nf : opts.negative_control_files) {
      PipelineConfig ncfg = base_cfg;
      if (!ncfg.sources.empty()) {
        ncfg.sources[0].path = nf;
        const auto ext = std::filesystem::path(nf).extension().string();
        ncfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
      }
      ApplyTuningBinding(ncfg, neg_opts);
      CompileOptions copts{};
      copts.until_stage = "track_fitter";
      bool src_ok = true;
      if (opts.source_factory && !ncfg.sources.empty()) {
        auto pre_src = opts.source_factory(ncfg.sources[0], err);
        src_ok = (pre_src != nullptr);
        if (src_ok) {
          copts.preattached_sources[ncfg.sources[0].id] = std::move(pre_src);
        }
      }
      std::unique_ptr<CompiledPipeline> npipe;
      if (src_ok && PipelineCompiler::Compile(ncfg, copts, npipe, err)) {
        const std::string out_id =
            npipe->config().outputs.empty() ? std::string("default") : npipe->config().outputs[0].id;
        if (npipe->AttachSink(out_id, neg_collector, err)) {
          (void)npipe->Run(err);
        }
      }
    }
    rep.neg_control_events = neg_collector->events_seen;
    rep.neg_control_fake_tracks = neg_collector->tracks_seen;
  }

  // T5 Stage-2 qualification gate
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
  for (std::size_t l = 0U; l < nl; ++l) {
    const auto cid = rep.response.chambers[l].chamber_id;
    if (!collector->is_tracker(cid)) continue;
    if (l < collector->tp_tags_2d.size() && collector->tp_tags_2d[l] >= opts.min_tag_probe_tags) {
      has_tracker_eff = true;
      min_tracker_eff = std::min(min_tracker_eff, rep.chamber_diagnostics[l].tag_probe_eff_x);
    }
  }
  rep.min_tracker_tag_probe_eff = has_tracker_eff ? min_tracker_eff : 1.0;

  const bool stats_ok = (collector->full_tracks_seen >= opts.min_tracks_for_qualification);
  const bool neg_ok =
      (rep.neg_control_events == 0U) ||
      (static_cast<double>(rep.neg_control_fake_tracks) /
           static_cast<double>(std::max<std::uint64_t>(1U, rep.neg_control_events)) <
       0.005);
  const bool hot_strip_ok =
      (opts.max_top_strip_occupancy <= 0.0) || (collector->events_seen < 50U) ||
      (rep.top_strip_occupancy <= opts.max_top_strip_occupancy);
  const bool eff_ok = (opts.min_tag_probe_eff <= 0.0) || !has_tracker_eff ||
                      (rep.min_tracker_tag_probe_eff >= opts.min_tag_probe_eff);
  const bool angular_ok =
      (opts.max_vertical_spike_fraction <= 0.0) || (collector->full_tracks_seen < 30U) ||
      (rep.vertical_spike_fraction <= opts.max_vertical_spike_fraction);

  rep.qualified = stats_ok && neg_ok && hot_strip_ok && eff_ok && angular_ok;
  if (rep.qualified) {
    rep.qualification_reason = "QUALIFIED_PASS";
    rep.quality_grade = "PASS";
  } else if (!stats_ok) {
    rep.qualification_reason = "INSUFFICIENT_TUNING_TRACKS";
    rep.quality_grade = "FAIL";
    rep.residual_warnings.push_back(rep.qualification_reason);
  } else if (!hot_strip_ok) {
    rep.qualification_reason = "HOT_STRIP_CONTAMINATION";
    rep.quality_grade = "DEGRADED";
    rep.residual_warnings.push_back(rep.qualification_reason);
  } else if (!eff_ok) {
    rep.qualification_reason = "LOW_TRACKER_EFFICIENCY";
    rep.quality_grade = "DEGRADED";
    rep.residual_warnings.push_back(rep.qualification_reason);
  } else if (!angular_ok) {
    rep.qualification_reason = "VERTICAL_SPIKE_CONTAMINATION";
    rep.quality_grade = "DEGRADED";
    rep.residual_warnings.push_back(rep.qualification_reason);
  } else {
    rep.qualification_reason = "NEGATIVE_CONTROL_CONTAMINATION";
    rep.quality_grade = "FAIL";
    rep.residual_warnings.push_back(rep.qualification_reason);
  }
  rep.ok = stats_ok;
  if (!rep.ok) {
    rep.error = "Stage-2 tuning gate failed: full_tracks_seen=" +
                std::to_string(collector->full_tracks_seen) + " < " +
                std::to_string(opts.min_tracks_for_qualification);
  }

  const std::int64_t eff_valid_from_ns =
      (opts.valid_from_utc_ns >= 0) ? opts.valid_from_utc_ns : min_observed_utc_ns.value_or(0);
  const bool want_write =
      !opts.out_candidate_file_or_dir.empty() || !opts.out_candidate_overlay_db.empty();
  if (want_write && !rep.qualified && !opts.force_candidate) {
    v3::ConditionDocument preview_doc;
    (void)BuildChamberResponseDoc(rep, eff_opts, preview_doc, rep.payload_toml, err);
    rep.error = "tuning qualification failed (" + rep.qualification_reason +
                "); refusing to write candidate without --force";
    rep.ok = false;
    return rep;
  }

  // TD-QUAL-27 Acyclic 3-Stage Closure:
  // Commit Polish-Align `Align(*)` FIRST using in-memory `Response(1)` override, optionally
  // refresh LOO pull variance if `Align(*)` shifted > 25 um or > 0.10 mrad, then stamp
  // `Response(*)`'s `upstream_conditions["planar.alignment"] = Align(*).sha256` and commit
  // `Response(*)` SECOND so the provenance DAG is strictly acyclic (`Align(*) -> Response(*)`).
  std::error_code dir_ec;
  const bool out_is_dir =
      !opts.out_candidate_file_or_dir.empty() &&
      (std::filesystem::is_directory(opts.out_candidate_file_or_dir, dir_ec) ||
       opts.out_candidate_file_or_dir.back() == '/' ||
       opts.out_candidate_file_or_dir.back() == '\\');
  const std::string eff_out_align_file =
      !opts.out_alignment_file.empty()
          ? opts.out_alignment_file
          : (out_is_dir ? opts.out_candidate_file_or_dir : std::string{});
  const bool should_polish_align =
      opts.polish_alignment && (rep.qualified || opts.force_candidate) &&
      (!opts.out_candidate_overlay_db.empty() || !eff_out_align_file.empty());
  if (should_polish_align) {
    std::string tmp_resp1_path;
    if (!ensure_tmp_resp1_file(tmp_resp1_path, err)) {
      rep.error = "failed preparing temporary chamber_response for alignment polish: " + err;
      rep.ok = false;
      return rep;
    }
    AlignmentCalibrationOptions aopts{};
    aopts.input_files = opts.input_files;
    aopts.config_path = opts.config_path;
    aopts.run_id = opts.run_id;
    aopts.detector_model = eff_opts.detector_model;
    aopts.conditions_db_path = opts.conditions_db_path;
    aopts.conditions_package_dir = opts.conditions_package_dir;
    aopts.conditions_binding = opts.conditions_binding;
    aopts.candidate_overlays = opts.candidate_overlays;
    aopts.cli_overrides = opts.cli_overrides;
    aopts.cli_overrides.push_back("planar.chamber_response=" + tmp_resp1_path);
    aopts.dut_layers = opts.dut_layers;
    aopts.disabled_layers = opts.disabled_layers;
    aopts.hot_mask_spec = opts.hot_mask_spec;
    aopts.hot_strip_occupancy_limit = opts.hot_strip_occupancy_limit;
    aopts.clip_box = opts.clip_box;
    aopts.has_mount_rotation_deg = opts.has_mount_rotation_deg;
    aopts.mount_rotation_deg = opts.mount_rotation_deg;
    aopts.trigger_reason = "post_tune_alignment_polish";
    aopts.valid_from_utc_ns = eff_valid_from_ns;
    aopts.min_tracks_for_qualification = std::min<std::size_t>(
        50U, static_cast<std::size_t>(std::max<std::uint64_t>(6U, opts.min_tracks_for_qualification)));
    aopts.out_candidate_file_or_dir = eff_out_align_file;
    aopts.out_candidate_overlay_db = opts.out_candidate_overlay_db;
    aopts.force_candidate = opts.force_candidate;
    aopts.source_factory = opts.source_factory;

    bool has_nonzero_seed = false;
    if (prev_align && opts.dut_layers.empty()) {
      for (const auto& ch : prev_align->chambers) {
        if (std::fabs(ch.dx_mm) > 1e-6 || std::fabs(ch.dy_mm) > 1e-6 ||
            std::fabs(ch.dz_mm) > 1e-6 || std::fabs(ch.dphi_z_rad) > 1e-8) {
          has_nonzero_seed = true;
          break;
        }
      }
    }
    AlignmentCalibrationReport arep{};
    if (has_nonzero_seed) {
      aopts.seed_alignment = *prev_align;
      arep = RunAlignmentCalibration(aopts);
      if (!arep.candidate_written) {
        aopts.seed_alignment.reset();
        arep = RunAlignmentCalibration(aopts);
      }
    } else {
      arep = RunAlignmentCalibration(aopts);
    }
    if (arep.candidate_written) {
      rep.alignment_polished = true;
      rep.alignment_written_file = arep.written_file;
      rep.alignment_blob_sha256 = arep.blob_sha256;
      rep.alignment_payload_toml = arep.payload_toml;
      if (arep.blob_sha256.size() == 64U) {
        rep.upstream_conditions[std::string(v3::PlanarAlignment::kTypeId)] = arep.blob_sha256;
      }

      // Conditional LOO pull variance refresh when Align(*) shifted > 25 um or > 0.10 mrad.
      double max_shift_mm = 0.0;
      double max_rot_rad = 0.0;
      for (const auto& ch_new : arep.solution.alignment.chambers) {
        const auto* ch_old = prev_align ? prev_align->FindChamber(ch_new.chamber_id) : nullptr;
        const double old_dx = ch_old ? ch_old->dx_mm : 0.0;
        const double old_dy = ch_old ? ch_old->dy_mm : 0.0;
        const double old_dphi = ch_old ? ch_old->dphi_z_rad : 0.0;
        max_shift_mm = std::max(max_shift_mm, std::fabs(ch_new.dx_mm - old_dx));
        max_shift_mm = std::max(max_shift_mm, std::fabs(ch_new.dy_mm - old_dy));
        max_rot_rad = std::max(max_rot_rad, std::fabs(ch_new.dphi_z_rad - old_dphi));
      }
      if ((max_shift_mm > 0.025 || max_rot_rad > 1.0e-4) && collector->full_tracks_seen >= 30U) {
        TempFileGuard tmp_aln_guard{};
        std::string aln_override_path = arep.written_file;
        if (aln_override_path.empty() && !arep.payload_toml.empty()) {
          static std::atomic<std::uint64_t> s_aln_ref_seq{0U};
          tmp_aln_guard.path = std::filesystem::temp_directory_path() /
                               ("muon_tune_aln_ref_" + std::to_string(::getpid()) + "_" +
                                std::to_string(++s_aln_ref_seq) + ".cond.toml");
          std::ofstream aofs(tmp_aln_guard.path, std::ios::binary | std::ios::trunc);
          if (aofs.is_open()) {
            aofs << arep.payload_toml;
            aofs.close();
            aln_override_path = tmp_aln_guard.path.string();
          }
        }
        if (!aln_override_path.empty()) {
          ChamberResponseTuningOptions var_opts = opts;
          var_opts.cli_overrides.push_back("planar.chamber_response=" + tmp_resp1_path);
          var_opts.cli_overrides.push_back("planar.alignment=" + aln_override_path);
          std::shared_ptr<TuningCollectorSink> var_collector;
          bool var_ok = true;
          std::string verr;
          for (const auto& fpath : opts.input_files) {
            PipelineConfig vcfg = base_cfg;
            if (!vcfg.sources.empty()) {
              vcfg.sources[0].path = fpath;
              const auto ext = std::filesystem::path(fpath).extension().string();
              vcfg.sources[0].kind = (ext == ".mcap") ? "mcap" : ((ext == ".edm") ? "edm" : "raw_dat");
            }
            ApplyTuningBinding(vcfg, var_opts);
            CompileOptions copts{};
            copts.until_stage = "track_fitter";
            if (opts.source_factory && !vcfg.sources.empty()) {
              auto pre_src = opts.source_factory(vcfg.sources[0], verr);
              if (!pre_src) {
                var_ok = false;
                break;
              }
              copts.preattached_sources[vcfg.sources[0].id] = std::move(pre_src);
            }
            std::unique_ptr<CompiledPipeline> vpipe;
            if (!PipelineCompiler::Compile(vcfg, copts, vpipe, verr)) {
              var_ok = false;
              break;
            }
            if (!var_collector && vpipe->initial_conditions_slice()) {
              auto vg = vpipe->initial_conditions_slice()->GetDerived<v3::PlanarEffectiveGeometry>();
              var_collector =
                  std::make_shared<TuningCollectorSink>(vg, opts.dut_layers, opts.disabled_layers);
            }
            const std::string out_id =
                vpipe->config().outputs.empty() ? std::string("default") : vpipe->config().outputs[0].id;
            if (!var_collector || !vpipe->AttachSink(out_id, var_collector, verr) ||
                !vpipe->Run(verr)) {
              var_ok = false;
              break;
            }
          }
          if (var_ok && var_collector && var_collector->full_tracks_seen >= 30U) {
            min_scale = 1e9;
            max_scale = 0.0;
            for (std::size_t l = 0U; l < nl; ++l) {
              auto& cr = rep.response.chambers[l];
              auto& cd = rep.chamber_diagnostics[l];
              if (var_collector->layer_pulls_x[l].size() >= 20U &&
                  var_collector->layer_pulls_y[l].size() >= 20U) {
                const double mx = ComputeMadSigma(var_collector->layer_pulls_x[l]);
                const double my = ComputeMadSigma(var_collector->layer_pulls_y[l]);
                const double avg_v = 0.5 * (mx + my);
                cr.pos_sigma_scale = std::clamp(cr.pos_sigma_scale * avg_v, 0.25, 3.0);
                cr.drift_broadening_mm_per_slope =
                    std::clamp(cr.drift_broadening_mm_per_slope * avg_v, 0.05, 1.80);
                cd.loo_pull_mad_x = mx / std::max(0.25, avg_v);
                cd.loo_pull_mad_y = my / std::max(0.25, avg_v);
              }
              min_scale = std::min(min_scale, cr.pos_sigma_scale);
              max_scale = std::max(max_scale, cr.pos_sigma_scale);
            }
            rep.pull_condition_number =
                (min_scale > 1e-6 && max_scale >= min_scale) ? (max_scale / min_scale) : 1.0;
          }
        }
      }
    } else if (!opts.out_alignment_file.empty()) {
      rep.error = "post-tune alignment polish failed: " + arep.error;
      rep.ok = false;
      return rep;
    } else if (!arep.error.empty()) {
      rep.residual_warnings.push_back("post_tune_alignment_polish_skipped: " + arep.error);
    }
  }

  v3::ConditionDocument doc;
  if (!BuildChamberResponseDoc(rep, eff_opts, doc, rep.payload_toml, err)) {
    rep.error = "failed building v3 planar.chamber_response document: " + err;
    rep.ok = false;
    return rep;
  }

  if (want_write) {
    if (!muon::calibration::detail::WriteCandidateDocumentAndOverlay(
            doc, opts.out_candidate_file_or_dir, opts.out_candidate_overlay_db,
            eff_valid_from_ns, eff_opts.detector_model, rep.written_file, rep.blob_sha256,
            err)) {
      rep.error = "failed writing planar.chamber_response candidate: " + err;
      rep.ok = false;
      return rep;
    }
    rep.candidate_written = true;
  }

  return rep;
}

}  // namespace muon::calibration
