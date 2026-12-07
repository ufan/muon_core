#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "muon/conditions/channel_map.hh"

namespace muon::conditions {

inline constexpr double kAdas2048FcCoeff = 2.048 * 0.15492 * 0.001;

struct PlaneGeom {
  std::int8_t layer{-1};
  char axis{'-'};
  std::int16_t link{-1};
  std::int16_t idx{-1};
  bool is_pos{true};
  std::int32_t lsb{15};
  double width_mm{1.6};
  double offset_mm{-204.0};
  double z_mm{0.0};
  std::uint32_t n_strips{256U};
  double fc_per_adc() const noexcept {
    return static_cast<double>(lsb) * kAdas2048FcCoeff;
  }
};

struct LayerGeom {
  std::int8_t layer{-1};
  double z_mm{0.0};
  std::uint32_t n_strips_x{256U};
  std::uint32_t n_strips_y{256U};
  double size_x_mm{409.6};
  double size_y_mm{409.6};
  PlaneGeom x_plane{};
  PlaneGeom y_plane{};
  // Legacy alignmentbase row (8 numbers) & rotatebase 3x3 row-major matrix.
  std::array<double, 8> alignment_params{{0, 0, 0, 0, 0, 0, 0, 0}};
  std::array<double, 9> rotation_3x3{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
  // Optional fiducial hitrange bounds in local plane coordinates (detector_hitrange).
  bool has_hitrange{false};
  double hit_min_x_mm{-1e6};
  double hit_max_x_mm{1e6};
  double hit_min_y_mm{-1e6};
  double hit_max_y_mm{1e6};
};

// Detector geometry & alignment parameters for planar Micromegas stations
// (shentie 3-layer 409.6mm, nankeda 4-layer 153.6mm, or JSON/TOML configured).
class DetectorGeometry {
 public:
  DetectorGeometry() = default;

  [[nodiscard]] static DetectorGeometry MakeDefaultShentie();
  [[nodiscard]] static DetectorGeometry MakeDefaultNankeda();

  [[nodiscard]] static bool LoadFromLegacySiteDir(const std::string& site_dir,
                                                  DetectorGeometry& out,
                                                  std::string& error_out);

  // Builds a ChannelMap matching the site geometry (supports both shentie and nankeda).
  [[nodiscard]] bool LoadChannelMapFromLegacySiteDir(const std::string& site_dir,
                                                     ChannelMap& out,
                                                     std::string& error_out) const;

  [[nodiscard]] std::size_t layer_count() const noexcept { return layers_.size(); }
  [[nodiscard]] const LayerGeom* Layer(std::int8_t layer) const noexcept;
  [[nodiscard]] const PlaneGeom* Plane(std::int8_t layer, char axis) const noexcept;
  [[nodiscard]] const std::vector<LayerGeom>& layers() const noexcept { return layers_; }

  [[nodiscard]] double StripToLocalMm(std::int8_t layer,
                                      char axis,
                                      double strip_coord) const noexcept;
  [[nodiscard]] double AdcToChargeFc(std::int8_t layer,
                                     char axis,
                                     double signal_adc) const noexcept;

  // Transforms local (x_mm, y_mm, z_mm) into site world coordinates using layer alignment +
  // site origin/rotation.
  void LocalToWorld(std::int8_t layer,
                    double local_x_mm,
                    double local_y_mm,
                    double& world_x_mm,
                    double& world_y_mm,
                    double& world_z_mm) const noexcept;

  [[nodiscard]] bool WithinFiducialHitRange(std::int8_t layer,
                                            double local_x_mm,
                                            double local_y_mm) const noexcept;

  [[nodiscard]] const std::string& detector_model() const noexcept { return detector_model_; }
  [[nodiscard]] const std::array<double, 3>& site_origin_mm() const noexcept {
    return site_origin_mm_;
  }
  [[nodiscard]] const std::array<double, 3>& site_rotation_deg() const noexcept {
    return site_rotation_deg_;
  }

  void set_site_origin_mm(const std::array<double, 3>& origin) noexcept {
    site_origin_mm_ = origin;
  }
  void set_site_rotation_deg(const std::array<double, 3>& rot) noexcept {
    site_rotation_deg_ = rot;
  }

 private:
  std::string detector_model_{"shentie"};
  std::vector<LayerGeom> layers_{};
  std::array<double, 3> site_origin_mm_{{0.0, 0.0, 0.0}};
  std::array<double, 3> site_rotation_deg_{{0.0, 0.0, 0.0}};
  double theta_min_deg_{0.0};
  double theta_max_deg_{65.0};
};

}  // namespace muon::conditions
