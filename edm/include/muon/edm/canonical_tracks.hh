#pragma once

#include <cstdint>
#include <string>

#include "muon/edm/reflection.hh"

namespace muon::edm {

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
  std::uint8_t event_status{0};  // 0=complete, 1=partial_window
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
  double cov_x0_kx{0.0};
  double cov_y0_ky{0.0};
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
        MakeField("cov_x0_kx", &Track::cov_x0_kx),
        MakeField("cov_y0_ky", &Track::cov_y0_ky),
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
        MakeField("quality_flags", &Track::quality_flags));
  }
};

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
