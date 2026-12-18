#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "muon/conditions/channel_map.hh"

namespace muon::conditions {

struct DetectorAlignmentPayload;
struct LayerTuningProfilePayload;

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

struct Box2dMm {
  double min_x_mm{-1e6};
  double max_x_mm{1e6};
  double min_y_mm{-1e6};
  double max_y_mm{1e6};

  [[nodiscard]] bool Contains(double x_mm, double y_mm) const noexcept {
    return x_mm >= min_x_mm && x_mm <= max_x_mm && y_mm >= min_y_mm && y_mm <= max_y_mm;
  }

  // Positive inside the box (minimum distance to any of the 4 edges), negative outside.
  [[nodiscard]] double InwardMarginMm(double x_mm, double y_mm) const noexcept {
    const double dx = std::min(x_mm - min_x_mm, max_x_mm - x_mm);
    const double dy = std::min(y_mm - min_y_mm, max_y_mm - y_mm);
    return std::min(dx, dy);
  }
};

enum class LayerRole : std::uint8_t {
  kTracker = 0,
  kDut = 1,
  kDisabled = 2,
};

[[nodiscard]] inline const char* ToString(LayerRole role) noexcept {
  switch (role) {
    case LayerRole::kDut:
      return "dut";
    case LayerRole::kDisabled:
      return "disabled";
    case LayerRole::kTracker:
    default:
      return "tracker";
  }
}

[[nodiscard]] inline bool ParseLayerRole(std::string_view text, LayerRole& out) noexcept {
  if (text == "tracker") {
    out = LayerRole::kTracker;
    return true;
  }
  if (text == "dut") {
    out = LayerRole::kDut;
    return true;
  }
  if (text == "disabled") {
    out = LayerRole::kDisabled;
    return true;
  }
  return false;
}

struct LayerGeom {
  std::int8_t layer{-1};
  LayerRole role{LayerRole::kTracker};
  std::string variant_id{};
  // 0 = planar strip (SubdetKind::kPlanarStrip), 1 = TPC pad (kTpcPad), 2 = pixel (kPixel).
  std::uint8_t subdet_kind{0U};
  double z_mm{0.0};
  std::uint32_t n_strips_x{256U};
  std::uint32_t n_strips_y{256U};
  double size_x_mm{409.6};
  double size_y_mm{409.6};
  double drift_gap_mm{5.0};
  double drift_broadening_mm_per_slope{0.0};
  double mcs_sigma_mm{0.15};
  double ref_mesh_hv_v{880.0};
  double mpv_charge_fc{45.0};
  PlaneGeom x_plane{};
  PlaneGeom y_plane{};
  // Legacy alignmentbase row (8 numbers) & rotatebase 3x3 row-major matrix.
  std::array<double, 8> alignment_params{{0, 0, 0, 0, 0, 0, 0, 0}};
  std::array<double, 9> rotation_3x3{{1, 0, 0, 0, 1, 0, 0, 0, 1}};
  // 3-zone spatial apertures in local plane coordinates (mm):
  //   1) readout_box_mm: active physical/unmasked strip envelope (used by PlanarSpacePointBuilder)
  //   2) fiducial_box_mm: 50% efficiency missing-plane extrapolation boundary (used by track fitters)
  //   3) calib_core_box_mm: undistorted drift-field plateau core (used by aligner & Tag-and-Probe QC)
  bool has_zones{false};
  Box2dMm readout_box_mm{};
  Box2dMm fiducial_box_mm{};
  Box2dMm calib_core_box_mm{};
  // Legacy fiducial hitrange mirror (kept synchronized with fiducial_box_mm).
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

  // Loads canonical JSON detector geometry supporting homogeneous and mixed detector variants
  // (0.4x384, 0.8x512, 1.0x384, 1.6x256, minimal TPC prototype).
  [[nodiscard]] static bool LoadFromJson(std::string_view json_text,
                                         DetectorGeometry& out,
                                         std::string& error_out);
  [[nodiscard]] static bool LoadFromJsonFile(const std::string& json_path,
                                             DetectorGeometry& out,
                                             std::string& error_out);

  // Populates default 3-zone spatial apertures (readout/fiducial/calib_core) and variant_id on
  // `lg` from strip dimensions, pitch, drift_gap_mm, and any explicit hitrange.
  static void ComputeDefaultZones(LayerGeom& lg) noexcept;

  // Builds a ChannelMap matching the site geometry (supports both shentie and nankeda).
  [[nodiscard]] bool LoadChannelMapFromLegacySiteDir(const std::string& site_dir,
                                                     ChannelMap& out,
                                                     std::string& error_out) const;

  [[nodiscard]] std::size_t layer_count() const noexcept { return layers_.size(); }
  [[nodiscard]] const LayerGeom* Layer(std::int8_t layer) const noexcept;
  [[nodiscard]] const PlaneGeom* Plane(std::int8_t layer, char axis) const noexcept;
  [[nodiscard]] const std::vector<LayerGeom>& layers() const noexcept { return layers_; }

  [[nodiscard]] bool IsDutLayer(std::int8_t layer) const noexcept;
  [[nodiscard]] bool IsDisabledLayer(std::int8_t layer) const noexcept;
  [[nodiscard]] bool IsTrackerLayer(std::int8_t layer) const noexcept;
  [[nodiscard]] bool HasDutLayers() const noexcept;
  [[nodiscard]] bool HasDisabledLayers() const noexcept;
  [[nodiscard]] std::size_t TrackerLayerCount() const noexcept;
  [[nodiscard]] std::vector<std::int8_t> TrackerLayerIndices() const;
  [[nodiscard]] std::vector<std::int8_t> DutLayerIndices() const;
  [[nodiscard]] std::vector<std::int8_t> DisabledLayerIndices() const;

  // Returns a copy of this DetectorGeometry with the specified layer indices assigned role="dut"
  // or role="disabled", and all remaining layers assigned role="tracker" (no-op copy if both are
  // empty). Disabled takes precedence if a layer appears in both lists.
  [[nodiscard]] DetectorGeometry WithLayerRoles(
      const std::vector<std::int8_t>& dut_layers,
      const std::vector<std::int8_t>& disabled_layers = {}) const;

  // Computes the geometric bounding box on `target_layer` (in local mm) illuminated by rays
  // traversing the fiducial_box_mm of the extremal tracker layers, intersected with `target_layer`
  // fiducial_box_mm. Returns false if fewer than 2 distinct-Z tracker layers exist.
  [[nodiscard]] bool ComputeTrackerIlluminatedBox(std::int8_t target_layer,
                                                  Box2dMm& out_box) const noexcept;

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

  // Transforms detector-frame (det_x_mm, det_y_mm) on `layer` back into layer-local
  // coordinates `(local_x_mm, local_y_mm)` by inverting the layer's internal alignment
  // (translation + 3x3 rotation).
  void GlobalToLocalMm(std::int8_t layer,
                       double det_x_mm,
                       double det_y_mm,
                       double& local_x_mm,
                       double& local_y_mm) const noexcept;

  [[nodiscard]] bool WithinReadoutBox(std::int8_t layer,
                                      double local_x_mm,
                                      double local_y_mm) const noexcept;

  [[nodiscard]] bool WithinFiducialHitRange(std::int8_t layer,
                                            double local_x_mm,
                                            double local_y_mm) const noexcept;

  [[nodiscard]] bool WithinCalibCoreBox(std::int8_t layer,
                                        double local_x_mm,
                                        double local_y_mm) const noexcept;

  [[nodiscard]] double InwardMarginToFiducialBoxMm(std::int8_t layer,
                                                   double local_x_mm,
                                                   double local_y_mm) const noexcept;

  // Returns a copy of this DetectorGeometry with per-layer internal alignment corrections
  // (dx_mm, dy_mm, dz_mm, and dphi_rad when include_rotation == true) composed onto the base
  // survey LayerGeom transforms without mutating this base geometry.
  [[nodiscard]] DetectorGeometry WithInternalAlignment(const DetectorAlignmentPayload& align,
                                                       bool include_rotation = true) const;

  // Returns a copy of this DetectorGeometry with per-layer tuning overrides (3-zone boxes,
  // ref_mesh_hv_v, mpv_charge_fc, drift_gap_mm, mcs_sigma_mm) applied cleanly without mutating
  // this base geometry.
  [[nodiscard]] DetectorGeometry WithLayerTuning(const LayerTuningProfilePayload& profile) const;

  // Returns the 2D detector-frame normal angle alpha (radians) of a 1D strip measurement along
  // `axis` ('X' or 'Y') in `layer`, orthogonal to the unmeasured strip extension vector.
  [[nodiscard]] double PlaneMeasurementAngleRad(std::int8_t layer, char axis) const noexcept;
  [[nodiscard]] std::uint64_t geometry_epoch_id() const noexcept { return geometry_epoch_id_; }
  void set_geometry_epoch_id(std::uint64_t epoch_id) noexcept { geometry_epoch_id_ = epoch_id; }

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
  std::uint64_t geometry_epoch_id_{1U};
};

}  // namespace muon::conditions
