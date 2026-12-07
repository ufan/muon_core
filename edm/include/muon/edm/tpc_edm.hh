#pragma once

#include <cstdint>

#include "muon/edm/reflection.hh"

namespace muon::edm {

// 3D reconstructed drift hit on a TPC readout pad plane.
struct TpcHit3D {
  static constexpr const char* kTypeName = "muon.edm.TpcHit3D";

  std::uint64_t event_key{0};
  std::uint64_t timestamp_ns{0};
  std::uint32_t det_id{0};
  std::uint16_t sector{0};
  std::uint16_t pad_row{0};
  std::uint16_t pad_col{0};
  double x_mm{0.0};
  double y_mm{0.0};
  float drift_time_ns{0.0f};
  double z_mm{0.0};
  float charge_fc{0.0f};
  float sigma_xy_mm{0.0f};
  float sigma_z_mm{0.0f};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &TpcHit3D::event_key),
        MakeField("timestamp_ns", &TpcHit3D::timestamp_ns),
        MakeField("det_id", &TpcHit3D::det_id),
        MakeField("sector", &TpcHit3D::sector),
        MakeField("pad_row", &TpcHit3D::pad_row),
        MakeField("pad_col", &TpcHit3D::pad_col),
        MakeField("x_mm", &TpcHit3D::x_mm),
        MakeField("y_mm", &TpcHit3D::y_mm),
        MakeField("drift_time_ns", &TpcHit3D::drift_time_ns),
        MakeField("z_mm", &TpcHit3D::z_mm),
        MakeField("charge_fc", &TpcHit3D::charge_fc),
        MakeField("sigma_xy_mm", &TpcHit3D::sigma_xy_mm),
        MakeField("sigma_z_mm", &TpcHit3D::sigma_z_mm));
  }
};

}  // namespace muon::edm
