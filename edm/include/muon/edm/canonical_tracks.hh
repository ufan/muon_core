#pragma once

#include <cstdint>
#include <string>

#include "muon/edm/reflection.hh"

namespace muon::edm {

struct Cluster1D;

enum TrackFrameId : std::uint8_t {
  kTrackFrameDetector = 0,
  kTrackFrameStation = 1,
  kTrackFrameWorld = 2,
};

enum SpacePointQualityFlags : std::uint16_t {
  kSpacePointNone = 0U,
  kSpacePointSingleAxisX = 1U << 0U,
  kSpacePointSingleAxisY = 1U << 1U,
  kSpacePointMuxResolved = 1U << 2U,
  kSpacePointTpcDrift = 1U << 3U,
  kSpacePoint1DProjected = 1U << 4U,
};

enum EventStatusFlags : std::uint8_t {
  kEventStatusComplete = 0U,
  kEventStatusPartialWindow = 1U << 0U,
  kEventStatusCoherentBurst = 1U << 1U,
  kEventStatusPedFallback = 1U << 2U,
};

// Canonical built event header (core:ADR-001).
struct EventHeader {
  static constexpr const char* kTypeName = "muon.edm.EventHeader";

  std::uint64_t event_key{0};
  std::uint64_t t0_ns{0};
  std::uint32_t trigger_id{0};
  std::uint32_t cluster_count{0};
  std::uint16_t fired_layer_mask{0};
  std::uint8_t x_plane_count{0};
  std::uint8_t y_plane_count{0};
  std::uint8_t event_status{kEventStatusComplete};  // bitmask of EventStatusFlags
  float total_charge_fc{0.0f};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &EventHeader::event_key),
        MakeField("t0_ns", &EventHeader::t0_ns),
        MakeField("trigger_id", &EventHeader::trigger_id),
        MakeField("cluster_count", &EventHeader::cluster_count),
        MakeField("fired_layer_mask", &EventHeader::fired_layer_mask),
        MakeField("x_plane_count", &EventHeader::x_plane_count),
        MakeField("y_plane_count", &EventHeader::y_plane_count),
        MakeField("event_status", &EventHeader::event_status),
        MakeField("total_charge_fc", &EventHeader::total_charge_fc));
  }
};

// Universal canonical 3D SpacePoint with 3x3 covariance & timing (Planar / TPC / Pixel).
struct SpacePoint {
  static constexpr const char* kTypeName = "muon.edm.SpacePoint";

  std::uint64_t event_key{0};
  std::uint32_t trigger_id{0};
  OneToOne<Cluster1D> x_cluster{};
  OneToOne<Cluster1D> y_cluster{};
  double x_mm{0.0};
  double y_mm{0.0};
  double z_mm{0.0};
  float cov_xx{0.0f};
  float cov_xy{0.0f};
  float cov_xz{0.0f};
  float cov_yy{0.0f};
  float cov_yz{0.0f};
  float cov_zz{0.0f};
  std::uint64_t time_ns{0};
  float sigma_t_ns{0.0f};
  float charge_fc{0.0f};
  float x_charge_fc{0.0f};
  float y_charge_fc{0.0f};
  float x_max_sn{0.0f};
  float y_max_sn{0.0f};
  std::uint16_t x_cluster_size{0};
  std::uint16_t y_cluster_size{0};
  std::uint16_t plane_cluster_mult{0};
  std::int8_t layer{-1};
  std::uint8_t subdet_kind{0};  // SubdetKind: 0=kPlanarStrip, 1=kTpcPad, 2=kPixel
  std::uint16_t quality_flags{kSpacePointNone};
  // Exact 1D strip measurement projection normal angle & 1D resolution when
  // (quality_flags & kSpacePoint1DProjected) != 0 (avoids 1000 mm dummy covariance bias).
  float meas_angle_rad{0.0f};
  float meas_sigma_mm{0.0f};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &SpacePoint::event_key),
        MakeField("trigger_id", &SpacePoint::trigger_id),
        MakeRelField("x_cluster", &SpacePoint::x_cluster),
        MakeRelField("y_cluster", &SpacePoint::y_cluster),
        MakeField("x_mm", &SpacePoint::x_mm),
        MakeField("y_mm", &SpacePoint::y_mm),
        MakeField("z_mm", &SpacePoint::z_mm),
        MakeField("cov_xx", &SpacePoint::cov_xx),
        MakeField("cov_xy", &SpacePoint::cov_xy),
        MakeField("cov_xz", &SpacePoint::cov_xz),
        MakeField("cov_yy", &SpacePoint::cov_yy),
        MakeField("cov_yz", &SpacePoint::cov_yz),
        MakeField("cov_zz", &SpacePoint::cov_zz),
        MakeField("time_ns", &SpacePoint::time_ns),
        MakeField("sigma_t_ns", &SpacePoint::sigma_t_ns),
        MakeField("charge_fc", &SpacePoint::charge_fc),
        MakeField("x_charge_fc", &SpacePoint::x_charge_fc),
        MakeField("y_charge_fc", &SpacePoint::y_charge_fc),
        MakeField("x_max_sn", &SpacePoint::x_max_sn),
        MakeField("y_max_sn", &SpacePoint::y_max_sn),
        MakeField("x_cluster_size", &SpacePoint::x_cluster_size),
        MakeField("y_cluster_size", &SpacePoint::y_cluster_size),
        MakeField("plane_cluster_mult", &SpacePoint::plane_cluster_mult),
        MakeField("layer", &SpacePoint::layer),
        MakeField("subdet_kind", &SpacePoint::subdet_kind),
        MakeField("quality_flags", &SpacePoint::quality_flags),
        MakeField("meas_angle_rad", &SpacePoint::meas_angle_rad),
        MakeField("meas_sigma_mm", &SpacePoint::meas_sigma_mm));
  }
};

using SpacePoint3D = SpacePoint;

// Bitmask flags for Track::quality_flags (bit 0 = topology completeness; bits 1..3 = working points).
enum TrackQualityFlags : std::uint8_t {
  kTrackQualityFullPlane = 0U,
  kTrackMissingPlane = 1U << 0U,        // Single-missing-plane rescue track (e.g., 5-of-6)
  kTrackPassTier1Tight = 1U << 1U,      // Passes Tier-1 conservative analytical baseline (`analytic_baseline`)
  kTrackPassTier2Mva = 1U << 2U,        // Passes Tier-2 physics MVA scorer (`gbdt_phys` / `mlp_phys` / `svd_qda`)
  kTrackPassStabilityGuard = 1U << 3U,  // Passes event-occupancy & sliding six_plane_fraction stability guard
};

[[nodiscard]] constexpr bool IsTrackFullPlane(std::uint8_t quality_flags) noexcept {
  return (quality_flags & kTrackMissingPlane) == 0U;
}

[[nodiscard]] constexpr bool TrackPassesTier1Tight(std::uint8_t quality_flags) noexcept {
  // Legacy tracks produced with quality_scorer="off" or without working-point bits default to full-plane check
  // only when neither Tier-1 nor Tier-2 bit is stamped.
  return (quality_flags & (kTrackPassTier1Tight | kTrackPassTier2Mva)) == 0U
             ? true
             : ((quality_flags & kTrackPassTier1Tight) != 0U);
}

[[nodiscard]] constexpr bool TrackPassesTier2Mva(std::uint8_t quality_flags) noexcept {
  return (quality_flags & (kTrackPassTier1Tight | kTrackPassTier2Mva)) == 0U
             ? true
             : ((quality_flags & kTrackPassTier2Mva) != 0U);
}

[[nodiscard]] constexpr bool TrackPassesGuardedMva(std::uint8_t quality_flags) noexcept {
  if ((quality_flags & (kTrackPassTier1Tight | kTrackPassTier2Mva)) == 0U) {
    return true;
  }
  if ((quality_flags & kTrackPassTier1Tight) != 0U) {
    return true;
  }
  return (quality_flags & (kTrackPassTier2Mva | kTrackPassStabilityGuard)) ==
         (kTrackPassTier2Mva | kTrackPassStabilityGuard);
}

// Canonical scientific track output (core:ADR-001) — unified handoff to imaging & analysis.
struct Track {
  static constexpr const char* kTypeName = "muon.edm.Track";

  std::uint64_t event_key{0};
  std::uint64_t t0_ns{0};
  std::uint32_t trigger_id{0};
  double ref_z_mm{0.0};
  double x0_mm{0.0};
  double y0_mm{0.0};
  double kx{0.0};
  double ky{0.0};
  float dir_x{0.0f};
  float dir_y{0.0f};
  float dir_z{1.0f};
  double cov_x0_x0{0.0};
  double cov_kx_kx{0.0};
  double cov_y0_y0{0.0};
  double cov_ky_ky{0.0};
  double cov_x0_kx{0.0};
  double cov_y0_ky{0.0};
  float cov_x0_y0{0.0f};
  float cov_kx_ky{0.0f};
  float cov_x0_ky{0.0f};
  float cov_y0_kx{0.0f};
  float t0_offset_ns{0.0f};
  double rmse_x_mm{0.0};
  double rmse_y_mm{0.0};
  double r2_x{0.0};
  double r2_y{0.0};
  double chi2{0.0};
  double theta_deg{0.0};
  double phi_deg{0.0};
  std::uint16_t ndf{0};
  std::uint16_t n_layers_x{0};
  std::uint16_t n_layers_y{0};
  std::uint16_t n_spacepoints{0};
  std::uint8_t quality_flags{0};
  std::uint8_t frame_id{kTrackFrameDetector};
  std::uint32_t exposure_epoch_idx{0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &Track::event_key),
        MakeField("t0_ns", &Track::t0_ns),
        MakeField("trigger_id", &Track::trigger_id),
        MakeField("ref_z_mm", &Track::ref_z_mm),
        MakeField("x0_mm", &Track::x0_mm),
        MakeField("y0_mm", &Track::y0_mm),
        MakeField("kx", &Track::kx),
        MakeField("ky", &Track::ky),
        MakeField("dir_x", &Track::dir_x),
        MakeField("dir_y", &Track::dir_y),
        MakeField("dir_z", &Track::dir_z),
        MakeField("cov_x0_x0", &Track::cov_x0_x0),
        MakeField("cov_kx_kx", &Track::cov_kx_kx),
        MakeField("cov_y0_y0", &Track::cov_y0_y0),
        MakeField("cov_ky_ky", &Track::cov_ky_ky),
        MakeField("cov_x0_kx", &Track::cov_x0_kx),
        MakeField("cov_y0_ky", &Track::cov_y0_ky),
        MakeField("cov_x0_y0", &Track::cov_x0_y0),
        MakeField("cov_kx_ky", &Track::cov_kx_ky),
        MakeField("cov_x0_ky", &Track::cov_x0_ky),
        MakeField("cov_y0_kx", &Track::cov_y0_kx),
        MakeField("t0_offset_ns", &Track::t0_offset_ns),
        MakeField("rmse_x_mm", &Track::rmse_x_mm),
        MakeField("rmse_y_mm", &Track::rmse_y_mm),
        MakeField("r2_x", &Track::r2_x),
        MakeField("r2_y", &Track::r2_y),
        MakeField("chi2", &Track::chi2),
        MakeField("theta_deg", &Track::theta_deg),
        MakeField("phi_deg", &Track::phi_deg),
        MakeField("ndf", &Track::ndf),
        MakeField("n_layers_x", &Track::n_layers_x),
        MakeField("n_layers_y", &Track::n_layers_y),
        MakeField("n_spacepoints", &Track::n_spacepoints),
        MakeField("quality_flags", &Track::quality_flags),
        MakeField("frame_id", &Track::frame_id),
        MakeField("exposure_epoch_idx", &Track::exposure_epoch_idx));
  }
};

using Track3D = Track;

// Canonical run-level live exposure & provenance summary (core:ADR-001).
struct RunExposure {
  static constexpr const char* kTypeName = "muon.edm.RunExposure";

  std::string run_id{};
  std::string core_git_sha{};
  std::string conditions_sha256{};
  std::uint64_t total_frames{0};
  std::uint64_t total_events{0};
  std::uint64_t total_tracks{0};
  double live_seconds{0.0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("run_id", &RunExposure::run_id),
        MakeField("core_git_sha", &RunExposure::core_git_sha),
        MakeField("conditions_sha256", &RunExposure::conditions_sha256),
        MakeField("total_frames", &RunExposure::total_frames),
        MakeField("total_events", &RunExposure::total_events),
        MakeField("total_tracks", &RunExposure::total_tracks),
        MakeField("live_seconds", &RunExposure::live_seconds));
  }
};

}  // namespace muon::edm
