#include "muon/observables/observables.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "muon/edm/planar_edm.hh"

namespace muon::observables {

namespace {

namespace v3 = muon::conditions::v3;
using namespace muon::edm;

constexpr double kPi = 3.14159265358979323846;

double ParseDoubleParam(const std::unordered_map<std::string, std::string>& params,
                        std::string_view key,
                        double fallback) noexcept {
  const auto it = params.find(std::string(key));
  if (it == params.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const double v = std::strtod(it->second.c_str(), &endp);
  if (endp == it->second.c_str() || !std::isfinite(v)) {
    return fallback;
  }
  return v;
}

std::size_t ParseSizeParam(const std::unordered_map<std::string, std::string>& params,
                           std::string_view key,
                           std::size_t fallback) noexcept {
  const auto it = params.find(std::string(key));
  if (it == params.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const unsigned long long v = std::strtoull(it->second.c_str(), &endp, 10);
  if (endp == it->second.c_str() || v == 0ULL) {
    return fallback;
  }
  return static_cast<std::size_t>(v);
}

SlotId FindFirstColumnOfType(const BatchSchema& schema,
                             std::initializer_list<std::string_view> preferred_tags,
                             std::string_view expected_type) {
  for (std::string_view tag : preferred_tags) {
    const SlotId sid = schema.FindSlot(tag);
    if (sid != kInvalidSlotId) {
      const auto* spec = schema.Spec(sid);
      if (spec != nullptr && spec->type_name == expected_type) {
        return sid;
      }
    }
  }
  for (const auto& col : schema.specs()) {
    if (col.type_name == expected_type) {
      return col.slot;
    }
  }
  return kInvalidSlotId;
}

// Solid angle element dOmega(kx, ky) = dkx * dky / (1 + kx^2 + ky^2)^(3/2).
double BinSolidAngleSr(double kx_center, double ky_center, double dkx, double dky) noexcept {
  const double r2 = 1.0 + kx_center * kx_center + ky_center * ky_center;
  return (dkx * dky) / std::pow(r2, 1.5);
}

std::array<double, 3> WorldRayToDetRay(const v3::ExposureEpochSummary& ep,
                                       bool tracks_in_world_frame,
                                       double kx,
                                       double ky) noexcept {
  if (!tracks_in_world_frame) {
    return {kx, ky, 1.0};
  }
  // T_site_from_det.matrix_4x4 is row-major 4x4 with orthonormal 3x3 rotation R_{site<-det};
  // inverse rotation R_{det<-site} = R^T.
  const auto& m = ep.T_site_from_det.matrix_4x4;
  const double norm2 = m[0] * m[0] + m[4] * m[4] + m[8] * m[8];
  if (norm2 < 0.5) {
    return {kx, ky, 1.0};
  }
  return {
      m[0] * kx + m[4] * ky + m[8] * 1.0,
      m[1] * kx + m[5] * ky + m[9] * 1.0,
      m[2] * kx + m[6] * ky + m[10] * 1.0,
  };
}

bool PopulateDirectionalFluxArtifactFromGrid(
    const DirectionalFluxGridConfig& cfg,
    const std::vector<double>& counts,
    std::uint64_t total_tracks,
    std::uint64_t in_grid_tracks,
    bool tracks_in_world_frame,
    const std::vector<v3::ExposureEpochSummary>* epochs,
    double fallback_live_seconds,
    const ObservableArtifact* empirical_ref,
    ObservableArtifact& out,
    std::string& error_out) {
  if (cfg.bins_kx == 0U || cfg.bins_ky == 0U || !(cfg.kx_max > cfg.kx_min) ||
      !(cfg.ky_max > cfg.ky_min)) {
    error_out = "Invalid DirectionalFluxGridConfig bounds or zero bin count";
    return false;
  }
  const std::size_t n_cells = cfg.bins_kx * cfg.bins_ky;
  if (counts.size() != n_cells) {
    error_out = "DirectionalFlux counts size mismatch";
    return false;
  }

  const std::vector<double>* ref_flux_vec = nullptr;
  const std::vector<double>* ref_flux_err_vec = nullptr;
  if (empirical_ref != nullptr) {
    const auto it_f = empirical_ref->series.find("angular_flux");
    if (it_f == empirical_ref->series.end() || it_f->second.size() != n_cells) {
      error_out = "Empirical reference artifact missing matching 'angular_flux' grid series";
      return false;
    }
    ref_flux_vec = &it_f->second;
    const auto it_e = empirical_ref->series.find("angular_flux_err");
    if (it_e != empirical_ref->series.end() && it_e->second.size() == n_cells) {
      ref_flux_err_vec = &it_e->second;
    }
  }

  const double dkx = (cfg.kx_max - cfg.kx_min) / static_cast<double>(cfg.bins_kx);
  const double dky = (cfg.ky_max - cfg.ky_min) / static_cast<double>(cfg.bins_ky);

  std::vector<double> solid_angle_sr(n_cells, 0.0);
  std::vector<double> exposure_acc_s(n_cells, 0.0);
  std::vector<double> angular_flux(n_cells, 0.0);
  std::vector<double> angular_flux_err(n_cells, 0.0);
  std::vector<double> ref_flux(n_cells, 0.0);
  std::vector<double> transmission_ratio(n_cells, 0.0);
  std::vector<double> transmission_err(n_cells, 0.0);
  std::vector<double> opacity_ln(n_cells, 0.0);

  double total_live_s = 0.0;
  if (epochs != nullptr && !epochs->empty()) {
    for (const auto& ep : *epochs) {
      total_live_s += std::max(0.0, ep.valid_live_seconds);
    }
  }
  if (total_live_s <= 0.0) {
    total_live_s = std::max(0.0, fallback_live_seconds);
  }

  // Pre-create acceptance models once across epochs to avoid per-cell registry overhead.
  v3::RegisterBuiltinAcceptanceModels();
  std::vector<std::unique_ptr<v3::IAcceptanceModel>> epoch_models;
  if (epochs != nullptr) {
    epoch_models.reserve(epochs->size());
    for (const auto& ep : *epochs) {
      const std::string mid =
          ep.acceptance_model.empty() ? std::string("planar.acceptance") : ep.acceptance_model;
      epoch_models.push_back(v3::AcceptanceModelRegistry::Instance().Create(mid));
    }
  }

  double analytical_scale = cfg.analytical_i0_flux_hz_per_sr;
  if (ref_flux_vec == nullptr && analytical_scale <= 0.0) {
    analytical_scale = 1.0;
  }

  for (std::size_t iy = 0; iy < cfg.bins_ky; ++iy) {
    const double ky_c = cfg.ky_min + (static_cast<double>(iy) + 0.5) * dky;
    for (std::size_t ix = 0; ix < cfg.bins_kx; ++ix) {
      const double kx_c = cfg.kx_min + (static_cast<double>(ix) + 0.5) * dkx;
      const std::size_t idx = iy * cfg.bins_kx + ix;
      const double d_omega = BinSolidAngleSr(kx_c, ky_c, dkx, dky);
      solid_angle_sr[idx] = d_omega;

      double exp_s = 0.0;
      if (epochs != nullptr && !epochs->empty()) {
        for (std::size_t ei = 0; ei < epochs->size(); ++ei) {
          const auto& ep = (*epochs)[ei];
          const double dt = std::max(0.0, ep.valid_live_seconds);
          if (dt <= 0.0) continue;
          double acc = 1.0;
          if (epoch_models[ei] &&
              (!ep.acceptance_state.view_states.empty() || ep.acceptance_state.geometry_context)) {
            const auto dir_det = WorldRayToDetRay(ep, tracks_in_world_frame, kx_c, ky_c);
            acc = std::clamp(
                epoch_models[ei]->EvaluateRayAcceptance(
                    ep.acceptance_state, cfg.ray_origin_det_mm, dir_det),
                0.0, 1.0);
          }
          exp_s += dt * acc;
        }
      } else {
        exp_s = total_live_s;
      }
      exposure_acc_s[idx] = exp_s;

      const double n_obs = counts[idx];
      const double denom = exp_s * d_omega;
      if (denom > 1e-15) {
        angular_flux[idx] = n_obs / denom;
        angular_flux_err[idx] = std::sqrt(std::max(0.0, n_obs)) / denom;
      }

      double phi_ref = 0.0;
      double phi_ref_err = 0.0;
      if (ref_flux_vec != nullptr) {
        phi_ref = (*ref_flux_vec)[idx];
        if (ref_flux_err_vec != nullptr) {
          phi_ref_err = (*ref_flux_err_vec)[idx];
        }
      } else {
        const double cos_theta = 1.0 / std::sqrt(1.0 + kx_c * kx_c + ky_c * ky_c);
        phi_ref = analytical_scale * std::pow(cos_theta, cfg.analytical_cos_exponent);
      }
      ref_flux[idx] = phi_ref;

      if (phi_ref > 1e-15 && denom > 1e-15) {
        const double r = angular_flux[idx] / phi_ref;
        transmission_ratio[idx] = r;
        const double rel_obs = (n_obs > 0.0) ? (1.0 / n_obs) : 0.0;
        const double rel_ref =
            (phi_ref_err > 0.0) ? ((phi_ref_err / phi_ref) * (phi_ref_err / phi_ref)) : 0.0;
        if (n_obs > 0.0) {
          transmission_err[idx] = r * std::sqrt(rel_obs + rel_ref);
          opacity_ln[idx] = -std::log(std::max(r, 1e-12));
        } else {
          // Poisson 1-sigma upper fluctuation scale when N_obs == 0
          transmission_err[idx] = (1.0 / denom) / phi_ref;
          opacity_ln[idx] = 0.0;
        }
      }
    }
  }

  out = ObservableArtifact{};
  out.id = "directional_flux";
  out.kind = "grid_2d";
  out.unit = "sr^-1 s^-1";
  out.description =
      "Pre-inversion multi-epoch acceptance-weighted directional exposure, angular flux, "
      "relative transmission ratio R(kx, ky), and logarithmic opacity -ln(R)";
  out.producer_type_id = "observables.directional_flux";
  out.axes = {
      ObservableAxisSpec{"kx", "tan_rad", cfg.bins_kx, cfg.kx_min, cfg.kx_max, {}},
      ObservableAxisSpec{"ky", "tan_rad", cfg.bins_ky, cfg.ky_min, cfg.ky_max, {}},
  };
  out.series["counts"] = counts;
  out.series["solid_angle_sr"] = std::move(solid_angle_sr);
  out.series["exposure_acc_s"] = std::move(exposure_acc_s);
  out.series["angular_flux"] = std::move(angular_flux);
  out.series["angular_flux_err"] = std::move(angular_flux_err);
  out.series["reference_flux"] = std::move(ref_flux);
  out.series["transmission_ratio"] = std::move(transmission_ratio);
  out.series["transmission_err"] = std::move(transmission_err);
  out.series["opacity_ln"] = std::move(opacity_ln);
  out.scalars["total_tracks"] = static_cast<double>(total_tracks);
  out.scalars["in_grid_tracks"] = static_cast<double>(in_grid_tracks);
  out.scalars["live_seconds"] = total_live_s;
  out.scalars["epoch_count"] =
      static_cast<double>((epochs != nullptr) ? epochs->size() : 0U);
  out.attributes["reference_mode"] =
      (ref_flux_vec != nullptr) ? "empirical_reference" : "analytical_cos_n";
  return true;
}

class DirectionalFluxCalculator final : public IObservableCalculator {
 public:
  std::string_view TypeId() const noexcept override { return "observables.directional_flux"; }
  std::string_view Description() const noexcept override {
    return "2D (kx, ky) multi-epoch directional exposure, angular flux, and relative transmission";
  }

  bool Bind(const BatchSchema& schema,
            const ObservableContext& ctx,
            std::string& error_out) override {
    cfg_ = DirectionalFluxGridConfig{};
    cfg_.bins_kx = ParseSizeParam(ctx.params, "bins_kx", cfg_.bins_kx);
    cfg_.bins_ky = ParseSizeParam(ctx.params, "bins_ky", cfg_.bins_ky);
    cfg_.kx_min = ParseDoubleParam(ctx.params, "kx_min", cfg_.kx_min);
    cfg_.kx_max = ParseDoubleParam(ctx.params, "kx_max", cfg_.kx_max);
    cfg_.ky_min = ParseDoubleParam(ctx.params, "ky_min", cfg_.ky_min);
    cfg_.ky_max = ParseDoubleParam(ctx.params, "ky_max", cfg_.ky_max);
    cfg_.analytical_cos_exponent =
        ParseDoubleParam(ctx.params, "analytical_cos_exponent", cfg_.analytical_cos_exponent);
    cfg_.analytical_i0_flux_hz_per_sr = ParseDoubleParam(
        ctx.params, "analytical_i0_flux_hz_per_sr", cfg_.analytical_i0_flux_hz_per_sr);

    if (cfg_.bins_kx == 0U || cfg_.bins_ky == 0U || !(cfg_.kx_max > cfg_.kx_min) ||
        !(cfg_.ky_max > cfg_.ky_min)) {
      error_out = "observables.directional_flux: invalid grid bounds";
      return false;
    }

    const auto custom_col = ctx.params.find("track_column");
    if (custom_col != ctx.params.end() && !custom_col->second.empty()) {
      track_slot_ = schema.FindSlot(custom_col->second);
    } else {
      track_slot_ = FindFirstColumnOfType(schema, {"tracks.world", "tracks"}, Track::kTypeName);
    }
    if (track_slot_ == kInvalidSlotId) {
      error_out = "observables.directional_flux: schema has no Track column";
      return false;
    }
    Reset();
    return true;
  }

  void Reset() override {
    counts_.assign(cfg_.bins_kx * cfg_.bins_ky, 0.0);
    total_tracks_ = 0U;
    in_grid_tracks_ = 0U;
    saw_world_frame_ = false;
  }

  void Accumulate(const BatchFrame& frame, const ObservableContext&) override {
    if (track_slot_ == kInvalidSlotId || !frame.SlotWritten(track_slot_)) {
      return;
    }
    const double dkx = (cfg_.kx_max - cfg_.kx_min) / static_cast<double>(cfg_.bins_kx);
    const double dky = (cfg_.ky_max - cfg_.ky_min) / static_cast<double>(cfg_.bins_ky);
    const auto& tracks = frame.ConstColumn<Track>(track_slot_).rows();
    for (const auto& tr : tracks) {
      ++total_tracks_;
      if (tr.frame_id == kTrackFrameWorld) {
        saw_world_frame_ = true;
      }
      if (tr.kx < cfg_.kx_min || tr.kx >= cfg_.kx_max || tr.ky < cfg_.ky_min ||
          tr.ky >= cfg_.ky_max) {
        continue;
      }
      const auto ix = static_cast<std::size_t>((tr.kx - cfg_.kx_min) / dkx);
      const auto iy = static_cast<std::size_t>((tr.ky - cfg_.ky_min) / dky);
      if (ix < cfg_.bins_kx && iy < cfg_.bins_ky) {
        counts_[iy * cfg_.bins_kx + ix] += 1.0;
        ++in_grid_tracks_;
      }
    }
  }

  bool Finalize(const ObservableContext& ctx,
                std::vector<ObservableArtifact>& artifacts_out,
                std::string& error_out) const override {
    ObservableArtifact art;
    if (!PopulateDirectionalFluxArtifactFromGrid(
            cfg_, counts_, total_tracks_, in_grid_tracks_, saw_world_frame_, ctx.exposure_epochs,
            ctx.fallback_live_seconds, ctx.reference_artifact, art, error_out)) {
      return false;
    }
    artifacts_out.push_back(std::move(art));
    return true;
  }

 private:
  DirectionalFluxGridConfig cfg_{};
  SlotId track_slot_{kInvalidSlotId};
  std::vector<double> counts_{};
  std::uint64_t total_tracks_{0U};
  std::uint64_t in_grid_tracks_{0U};
  bool saw_world_frame_{false};
};

class TrackDistributionsCalculator final : public IObservableCalculator {
 public:
  std::string_view TypeId() const noexcept override { return "observables.track_distributions"; }
  std::string_view Description() const noexcept override {
    return "Zenith angle, spatial residual, and cluster charge observable distributions";
  }

  bool Bind(const BatchSchema& schema,
            const ObservableContext& ctx,
            std::string& error_out) override {
    zenith_bins_count_ = ParseSizeParam(ctx.params, "zenith_bins", 30U);
    residual_bins_count_ = ParseSizeParam(ctx.params, "residual_bins", 36U);
    residual_half_range_mm_ = ParseDoubleParam(ctx.params, "residual_half_range_mm", 1.5);
    charge_bins_count_ = ParseSizeParam(ctx.params, "charge_bins", 40U);
    charge_max_fc_ = ParseDoubleParam(ctx.params, "charge_max_fc", 200.0);

    track_slot_ = FindFirstColumnOfType(schema, {"tracks.world", "tracks"}, Track::kTypeName);
    sp_slot_ = FindFirstColumnOfType(schema, {"spacepoints"}, SpacePoint::kTypeName);
    cluster_slot_ = FindFirstColumnOfType(schema, {"clusters"}, Cluster1D::kTypeName);
    event_slot_ = FindFirstColumnOfType(schema, {"events"}, EventHeader::kTypeName);

    if (track_slot_ == kInvalidSlotId && cluster_slot_ == kInvalidSlotId) {
      error_out = "observables.track_distributions: schema has neither Track nor Cluster1D column";
      return false;
    }
    Reset();
    return true;
  }

  void Reset() override {
    zenith_counts_.assign(zenith_bins_count_, 0.0);
    residual_counts_.assign(residual_bins_count_, 0.0);
    charge_counts_.assign(charge_bins_count_, 0.0);
    track_count_ = 0U;
    residual_entries_ = 0U;
    charge_entries_ = 0U;
  }

  void Accumulate(const BatchFrame& frame, const ObservableContext&) override {
    std::unordered_map<std::uint64_t, const Track*> track_by_event;
    if (track_slot_ != kInvalidSlotId && frame.SlotWritten(track_slot_)) {
      const auto& tracks = frame.ConstColumn<Track>(track_slot_).rows();
      const double z_bw = 90.0 / static_cast<double>(zenith_bins_count_);
      for (const auto& tr : tracks) {
        ++track_count_;
        double theta_deg = tr.theta_deg;
        if (!(theta_deg > 0.0) && (tr.kx != 0.0 || tr.ky != 0.0)) {
          theta_deg = std::atan(std::hypot(tr.kx, tr.ky)) * (180.0 / kPi);
        }
        if (theta_deg >= 0.0 && theta_deg <= 90.0) {
          const int zb = std::clamp(static_cast<int>(theta_deg / z_bw), 0,
                                    static_cast<int>(zenith_bins_count_) - 1);
          zenith_counts_[static_cast<std::size_t>(zb)] += 1.0;
        }
        track_by_event.emplace(tr.event_key, &tr);
      }
    }

    const double r_min = -residual_half_range_mm_;
    const double r_max = residual_half_range_mm_;
    const double r_bw = (r_max - r_min) / static_cast<double>(residual_bins_count_);
    auto bin_residual = [&](double r_mm) {
      if (r_mm >= r_min && r_mm < r_max) {
        const auto rb = static_cast<std::size_t>((r_mm - r_min) / r_bw);
        if (rb < residual_bins_count_) {
          residual_counts_[rb] += 1.0;
          ++residual_entries_;
        }
      }
    };

    if (sp_slot_ != kInvalidSlotId && frame.SlotWritten(sp_slot_) && !track_by_event.empty()) {
      const auto& sps = frame.ConstColumn<SpacePoint>(sp_slot_).rows();
      for (const auto& sp : sps) {
        const auto it = track_by_event.find(sp.event_key);
        if (it == track_by_event.end()) continue;
        const Track& tr = *(it->second);
        const double dz = sp.z_mm - tr.ref_z_mm;
        bin_residual(sp.x_mm - (tr.x0_mm + tr.kx * dz));
        bin_residual(sp.y_mm - (tr.y0_mm + tr.ky * dz));
      }
    } else if (track_slot_ != kInvalidSlotId && frame.SlotWritten(track_slot_)) {
      // Honest symmetric projection from reconstructed track RMSE when SpacePoints were not kept.
      const auto& tracks = frame.ConstColumn<Track>(track_slot_).rows();
      for (const auto& tr : tracks) {
        if (tr.ndf > 0U) {
          bin_residual(tr.rmse_x_mm);
          bin_residual(-tr.rmse_y_mm);
        }
      }
    }

    const double q_bw = charge_max_fc_ / static_cast<double>(charge_bins_count_);
    auto bin_charge = [&](double q_fc) {
      if (q_fc > 0.0 && q_fc < charge_max_fc_) {
        const auto qb = static_cast<std::size_t>(q_fc / q_bw);
        if (qb < charge_bins_count_) {
          charge_counts_[qb] += 1.0;
          ++charge_entries_;
        }
      }
    };

    if (cluster_slot_ != kInvalidSlotId && frame.SlotWritten(cluster_slot_)) {
      for (const auto& cl : frame.ConstColumn<Cluster1D>(cluster_slot_).rows()) {
        bin_charge(static_cast<double>(cl.total_charge_fc));
      }
    } else if (sp_slot_ != kInvalidSlotId && frame.SlotWritten(sp_slot_)) {
      for (const auto& sp : frame.ConstColumn<SpacePoint>(sp_slot_).rows()) {
        bin_charge(static_cast<double>(sp.charge_fc));
      }
    } else if (event_slot_ != kInvalidSlotId && frame.SlotWritten(event_slot_)) {
      for (const auto& ev : frame.ConstColumn<EventHeader>(event_slot_).rows()) {
        bin_charge(static_cast<double>(ev.total_charge_fc));
      }
    }
  }

  bool Finalize(const ObservableContext&,
                std::vector<ObservableArtifact>& artifacts_out,
                std::string&) const override {
    ObservableArtifact zen{};
    zen.id = "zenith_distribution";
    zen.kind = "hist_1d";
    zen.unit = "counts";
    zen.description = "Reconstructed track zenith angle distribution (0..90 deg)";
    zen.producer_type_id = std::string(TypeId());
    zen.axes = {ObservableAxisSpec{"theta_deg", "deg", zenith_bins_count_, 0.0, 90.0, {}}};
    zen.series["counts"] = zenith_counts_;
    zen.scalars["total_tracks"] = static_cast<double>(track_count_);
    artifacts_out.push_back(std::move(zen));

    ObservableArtifact res{};
    res.id = "spatial_residuals";
    res.kind = "hist_1d";
    res.unit = "counts";
    res.description = "Track-to-measurement spatial residual distribution";
    res.producer_type_id = std::string(TypeId());
    res.axes = {ObservableAxisSpec{"residual_mm", "mm", residual_bins_count_,
                                   -residual_half_range_mm_, residual_half_range_mm_, {}}};
    res.series["counts"] = residual_counts_;
    res.scalars["entries"] = static_cast<double>(residual_entries_);
    artifacts_out.push_back(std::move(res));

    ObservableArtifact chg{};
    chg.id = "cluster_charge";
    chg.kind = "hist_1d";
    chg.unit = "counts";
    chg.description = "Measured detector cluster/spacepoint charge distribution";
    chg.producer_type_id = std::string(TypeId());
    chg.axes = {ObservableAxisSpec{"charge_fc", "fC", charge_bins_count_, 0.0, charge_max_fc_, {}}};
    chg.series["counts"] = charge_counts_;
    chg.scalars["entries"] = static_cast<double>(charge_entries_);
    artifacts_out.push_back(std::move(chg));
    return true;
  }

 private:
  std::size_t zenith_bins_count_{30U};
  std::size_t residual_bins_count_{36U};
  double residual_half_range_mm_{1.5};
  std::size_t charge_bins_count_{40U};
  double charge_max_fc_{200.0};

  SlotId track_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
  SlotId cluster_slot_{kInvalidSlotId};
  SlotId event_slot_{kInvalidSlotId};

  std::vector<double> zenith_counts_{};
  std::vector<double> residual_counts_{};
  std::vector<double> charge_counts_{};
  std::uint64_t track_count_{0U};
  std::uint64_t residual_entries_{0U};
  std::uint64_t charge_entries_{0U};
};

class PlanarDutEfficiencyCalculator final : public IObservableCalculator {
 public:
  std::string_view TypeId() const noexcept override { return "observables.planar_dut_efficiency"; }
  std::string_view Description() const noexcept override {
    return "2D (x, y) planar detector layer / DUT spatial efficiency map from reference tracks";
  }

  bool Bind(const BatchSchema& schema,
            const ObservableContext& ctx,
            std::string& error_out) override {
    bins_x_ = ParseSizeParam(ctx.params, "bins_x", 20U);
    bins_y_ = ParseSizeParam(ctx.params, "bins_y", 20U);
    half_extent_mm_ = ParseDoubleParam(ctx.params, "half_extent_mm", 200.0);
    target_z_mm_ = ParseDoubleParam(ctx.params, "target_z_mm", -147.0);
    min_full_planes_ = ParseSizeParam(ctx.params, "min_full_planes", 6U);

    track_slot_ = FindFirstColumnOfType(schema, {"tracks", "tracks.world"}, Track::kTypeName);
    if (track_slot_ == kInvalidSlotId) {
      error_out = "observables.planar_dut_efficiency: schema has no Track column";
      return false;
    }
    Reset();
    return true;
  }

  void Reset() override {
    trials_.assign(bins_x_ * bins_y_, 0.0);
    passes_.assign(bins_x_ * bins_y_, 0.0);
  }

  void Accumulate(const BatchFrame& frame, const ObservableContext&) override {
    if (track_slot_ == kInvalidSlotId || !frame.SlotWritten(track_slot_)) {
      return;
    }
    const double span = 2.0 * half_extent_mm_;
    const double dx = span / static_cast<double>(bins_x_);
    const double dy = span / static_cast<double>(bins_y_);
    for (const auto& tr : frame.ConstColumn<Track>(track_slot_).rows()) {
      const double dz = target_z_mm_ - tr.ref_z_mm;
      const double x = tr.x0_mm + tr.kx * dz;
      const double y = tr.y0_mm + tr.ky * dz;
      if (x < -half_extent_mm_ || x >= half_extent_mm_ || y < -half_extent_mm_ ||
          y >= half_extent_mm_) {
        continue;
      }
      const auto ix = static_cast<std::size_t>((x + half_extent_mm_) / dx);
      const auto iy = static_cast<std::size_t>((y + half_extent_mm_) / dy);
      if (ix < bins_x_ && iy < bins_y_) {
        const std::size_t idx = iy * bins_x_ + ix;
        trials_[idx] += 1.0;
        const std::size_t planes =
            static_cast<std::size_t>(tr.n_layers_x) + static_cast<std::size_t>(tr.n_layers_y);
        if (planes >= min_full_planes_ && IsTrackFullPlane(tr.quality_flags)) {
          passes_[idx] += 1.0;
        }
      }
    }
  }

  bool Finalize(const ObservableContext&,
                std::vector<ObservableArtifact>& artifacts_out,
                std::string&) const override {
    const std::size_t n = bins_x_ * bins_y_;
    std::vector<double> eff(n, 0.0);
    double tot_trials = 0.0;
    double tot_passes = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
      tot_trials += trials_[i];
      tot_passes += passes_[i];
      if (trials_[i] > 0.0) {
        eff[i] = passes_[i] / trials_[i];
      }
    }
    ObservableArtifact art{};
    art.id = "dut_efficiency_2d";
    art.kind = "grid_2d";
    art.unit = "efficiency";
    art.description = "2D planar detector / DUT spatial pass/trial efficiency map";
    art.producer_type_id = std::string(TypeId());
    art.axes = {
        ObservableAxisSpec{"x_mm", "mm", bins_x_, -half_extent_mm_, half_extent_mm_, {}},
        ObservableAxisSpec{"y_mm", "mm", bins_y_, -half_extent_mm_, half_extent_mm_, {}},
    };
    art.series["trials"] = trials_;
    art.series["passes"] = passes_;
    art.series["efficiency"] = std::move(eff);
    art.scalars["total_trials"] = tot_trials;
    art.scalars["total_passes"] = tot_passes;
    art.scalars["mean_efficiency"] = (tot_trials > 0.0) ? (tot_passes / tot_trials) : 0.0;
    artifacts_out.push_back(std::move(art));
    return true;
  }

 private:
  std::size_t bins_x_{20U};
  std::size_t bins_y_{20U};
  double half_extent_mm_{200.0};
  double target_z_mm_{-147.0};
  std::size_t min_full_planes_{6U};
  SlotId track_slot_{kInvalidSlotId};
  std::vector<double> trials_{};
  std::vector<double> passes_{};
};

}  // namespace

ObservableRegistry::ObservableRegistry() = default;

ObservableRegistry& ObservableRegistry::Instance() {
  static ObservableRegistry inst;
  return inst;
}

bool ObservableRegistry::RegisterCalculator(muon::component::ComponentMeta meta,
                                            FactoryFn factory) {
  return components_.Register(std::move(meta), std::move(factory));
}

bool ObservableRegistry::RegisterCalculator(std::string type_id,
                                            std::string description,
                                            FactoryFn factory) {
  muon::component::ComponentMeta meta{};
  meta.type_id = std::move(type_id);
  meta.display_name = meta.type_id;
  meta.category = "observables";
  meta.description = std::move(description);
  meta.param_schema.json_schema = R"({"type":"object"})";
  return components_.Register(std::move(meta), std::move(factory));
}

bool ObservableRegistry::Has(std::string_view type_id) const {
  return components_.Has(type_id);
}

std::unique_ptr<IObservableCalculator> ObservableRegistry::Create(std::string_view type_id) const {
  return components_.Create(type_id);
}

std::vector<std::string> ObservableRegistry::ListTypeIds() const {
  const auto metas = components_.ListMetadata();
  std::vector<std::string> ids;
  ids.reserve(metas.size());
  for (const auto& m : metas) {
    ids.push_back(m.type_id);
  }
  return ids;
}

bool ObservableRegistry::LoadPlugin(const std::string& so_path, std::string& error_out) {
  using RegisterFn = void (*)(ObservableRegistry*);
  muon::component::Diagnostic diag{};
  const bool ok = components_.LoadPlugin(
      so_path, "MuonRegisterObservables", /*allow_legacy_without_info=*/false,
      [this](void* sym) {
        auto fn = reinterpret_cast<RegisterFn>(sym);
        if (fn != nullptr) {
          fn(this);
        }
      },
      diag);
  if (!ok) {
    error_out = diag.message;
  }
  return ok;
}

void RegisterBuiltinObservables() {
  auto& reg = ObservableRegistry::Instance();
  if (!reg.Has("observables.directional_flux")) {
    reg.RegisterCalculator(
        "observables.directional_flux",
        "2D (kx, ky) multi-epoch directional exposure, angular flux, and relative transmission",
        []() { return std::make_unique<DirectionalFluxCalculator>(); });
  }
  if (!reg.Has("observables.track_distributions")) {
    reg.RegisterCalculator(
        "observables.track_distributions",
        "Zenith angle, spatial residual, and cluster charge observable distributions",
        []() { return std::make_unique<TrackDistributionsCalculator>(); });
  }
  if (!reg.Has("observables.planar_dut_efficiency")) {
    reg.RegisterCalculator(
        "observables.planar_dut_efficiency",
        "2D (x, y) planar detector layer / DUT spatial efficiency map from reference tracks",
        []() { return std::make_unique<PlanarDutEfficiencyCalculator>(); });
  }
}

bool ObservableSession::Configure(
    const std::vector<std::string>& calculator_type_ids,
    const std::unordered_map<std::string, ObservableContext>& per_calc_ctx,
    std::string& error_out) {
  RegisterBuiltinObservables();
  items_.clear();
  const std::vector<std::string> ids =
      calculator_type_ids.empty()
          ? std::vector<std::string>{"observables.directional_flux",
                                     "observables.track_distributions",
                                     "observables.planar_dut_efficiency"}
          : calculator_type_ids;
  for (const auto& id : ids) {
    auto calc = ObservableRegistry::Instance().Create(id);
    if (!calc) {
      error_out = "Unknown observable calculator type '" + id + "'";
      items_.clear();
      return false;
    }
    ObservableContext ctx{};
    const auto it = per_calc_ctx.find(id);
    if (it != per_calc_ctx.end()) {
      ctx = it->second;
    }
    items_.push_back(BoundItem{std::move(calc), std::move(ctx)});
  }
  return true;
}

void ObservableSession::AddCalculator(std::unique_ptr<IObservableCalculator> calc,
                                      ObservableContext ctx) {
  if (calc) {
    items_.push_back(BoundItem{std::move(calc), std::move(ctx)});
  }
}

bool ObservableSession::Bind(const BatchSchema& schema, std::string& error_out) {
  for (auto& item : items_) {
    if (shared_epochs_ != nullptr && item.ctx.exposure_epochs == nullptr) {
      item.ctx.exposure_epochs = shared_epochs_;
    }
    if (shared_live_seconds_ > 0.0 && item.ctx.fallback_live_seconds <= 0.0) {
      item.ctx.fallback_live_seconds = shared_live_seconds_;
    }
    if (!item.calc->Bind(schema, item.ctx, error_out)) {
      return false;
    }
  }
  return true;
}

void ObservableSession::Reset() {
  for (auto& item : items_) {
    item.calc->Reset();
  }
}

void ObservableSession::Accumulate(const BatchFrame& frame) {
  for (auto& item : items_) {
    item.calc->Accumulate(frame, item.ctx);
  }
}

void ObservableSession::SetExposureEpochs(const std::vector<v3::ExposureEpochSummary>* epochs) {
  shared_epochs_ = epochs;
  for (auto& item : items_) {
    item.ctx.exposure_epochs = epochs;
  }
}

void ObservableSession::SetFallbackLiveSeconds(double live_seconds) noexcept {
  shared_live_seconds_ = live_seconds;
  for (auto& item : items_) {
    if (item.ctx.fallback_live_seconds <= 0.0) {
      item.ctx.fallback_live_seconds = live_seconds;
    }
  }
}

bool ObservableSession::Finalize(std::vector<ObservableArtifact>& artifacts_out,
                                 std::string& error_out) const {
  artifacts_out.clear();
  for (const auto& item : items_) {
    ObservableContext eff = item.ctx;
    if (eff.exposure_epochs == nullptr) {
      eff.exposure_epochs = shared_epochs_;
    }
    if (eff.fallback_live_seconds <= 0.0) {
      eff.fallback_live_seconds = shared_live_seconds_;
    }
    if (!item.calc->Finalize(eff, artifacts_out, error_out)) {
      return false;
    }
  }
  return true;
}

ObservableSink::ObservableSink(std::vector<std::string> calculator_type_ids,
                               std::unordered_map<std::string, ObservableContext> per_calc_ctx)
    : requested_ids_(std::move(calculator_type_ids)),
      per_calc_ctx_(std::move(per_calc_ctx)) {}

ObservableSink::~ObservableSink() = default;

bool ObservableSink::Open(const BatchSchema& schema, std::string& error_out) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!session_.Configure(requested_ids_, per_calc_ctx_, error_out)) {
    return false;
  }
  return session_.Bind(schema, error_out);
}

bool ObservableSink::Consume(const BatchFrame& frame, std::string&) {
  std::lock_guard<std::mutex> lk(mu_);
  session_.Accumulate(frame);
  return true;
}

bool ObservableSink::Close(std::string&) { return true; }

bool ComputeDirectionalFluxArtifact(const std::vector<Track>& tracks,
                                    const std::vector<v3::ExposureEpochSummary>& epochs,
                                    const DirectionalFluxGridConfig& cfg,
                                    const ObservableArtifact* empirical_reference,
                                    ObservableArtifact& artifact_out,
                                    std::string& error_out) {
  if (cfg.bins_kx == 0U || cfg.bins_ky == 0U || !(cfg.kx_max > cfg.kx_min) ||
      !(cfg.ky_max > cfg.ky_min)) {
    error_out = "Invalid DirectionalFluxGridConfig";
    return false;
  }
  std::vector<double> counts(cfg.bins_kx * cfg.bins_ky, 0.0);
  const double dkx = (cfg.kx_max - cfg.kx_min) / static_cast<double>(cfg.bins_kx);
  const double dky = (cfg.ky_max - cfg.ky_min) / static_cast<double>(cfg.bins_ky);
  std::uint64_t in_grid = 0U;
  bool saw_world = false;
  for (const auto& tr : tracks) {
    if (tr.frame_id == kTrackFrameWorld) {
      saw_world = true;
    }
    if (tr.kx < cfg.kx_min || tr.kx >= cfg.kx_max || tr.ky < cfg.ky_min || tr.ky >= cfg.ky_max) {
      continue;
    }
    const auto ix = static_cast<std::size_t>((tr.kx - cfg.kx_min) / dkx);
    const auto iy = static_cast<std::size_t>((tr.ky - cfg.ky_min) / dky);
    if (ix < cfg.bins_kx && iy < cfg.bins_ky) {
      counts[iy * cfg.bins_kx + ix] += 1.0;
      ++in_grid;
    }
  }
  return PopulateDirectionalFluxArtifactFromGrid(cfg, counts, tracks.size(), in_grid, saw_world,
                                                 &epochs, 0.0, empirical_reference, artifact_out,
                                                 error_out);
}

std::string FormatObservableArtifactsJson(const std::vector<ObservableArtifact>& artifacts,
                                          int indent) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& art : artifacts) {
    nlohmann::json axes_j = nlohmann::json::array();
    for (const auto& ax : art.axes) {
      nlohmann::json ax_j = {
          {"name", ax.name},
          {"unit", ax.unit},
          {"bins", ax.bins},
          {"min_value", ax.min_value},
          {"max_value", ax.max_value},
      };
      if (!ax.bin_edges.empty()) {
        ax_j["bin_edges"] = ax.bin_edges;
      }
      axes_j.push_back(std::move(ax_j));
    }
    arr.push_back({
        {"id", art.id},
        {"kind", art.kind},
        {"unit", art.unit},
        {"description", art.description},
        {"producer_type_id", art.producer_type_id},
        {"axes", std::move(axes_j)},
        {"series", art.series},
        {"scalars", art.scalars},
        {"attributes", art.attributes},
    });
  }
  nlohmann::json doc = {
      {"schema", "muon.observables.v1"},
      {"artifacts", std::move(arr)},
  };
  return (indent >= 0) ? doc.dump(indent) : doc.dump();
}

}  // namespace muon::observables
