#pragma once

#include <cstdint>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/reflection.hh"
#include "muon/edm/tpc_edm.hh"

namespace muon::edm {

enum CalibDigiFlags : std::uint8_t {
  kCalibFlagNone = 0U,
  kCalibFlagSeed = 1U << 0U,
  kCalibFlagMasked = 1U << 1U,
  kCalibFlagGainApplied = 1U << 2U,
  kCalibFlagPedFallback = 1U << 3U,
  kCalibFlagCmSubtracted = 1U << 4U,
  // Purely observational diagnostic bit indicating raw ADC hit a rail (e.g. ADAS1128 0x0000 bottom
  // rail on high-charge Micromegas pulses). NEVER rejects or blocks hits/clusters in tracking or
  // flux counting; used solely for dE/dx spectroscopy stratification and saturation telemetry.
  kCalibFlagAdcSaturated = 1U << 5U,
};

// Calibrated channel sample flowing through PedestalSubtractor -> CommonModeFilter ->
// GasGainNormalizer -> ZeroSuppressor.
struct CalibDigi {
  static constexpr const char* kTypeName = "muon.edm.CalibDigi";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t elec_id32{0};
  std::int32_t adc_signed{0};
  float pedestal_mean{16384.0f};
  float pedestal_sigma{32.0f};
  float common_mode_offset{0.0f};
  float signal_adc{0.0f};
  float gain_scale{1.0f};
  float charge_fc{0.0f};
  float sn_ratio{0.0f};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  std::uint8_t flags{kCalibFlagNone};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &CalibDigi::event_key),
        MakeField("unwrapped_ticks", &CalibDigi::unwrapped_ticks),
        MakeField("trigger_id", &CalibDigi::trigger_id),
        MakeField("elec_id32", &CalibDigi::elec_id32),
        MakeField("adc_signed", &CalibDigi::adc_signed),
        MakeField("pedestal_mean", &CalibDigi::pedestal_mean),
        MakeField("pedestal_sigma", &CalibDigi::pedestal_sigma),
        MakeField("common_mode_offset", &CalibDigi::common_mode_offset),
        MakeField("signal_adc", &CalibDigi::signal_adc),
        MakeField("gain_scale", &CalibDigi::gain_scale),
        MakeField("charge_fc", &CalibDigi::charge_fc),
        MakeField("sn_ratio", &CalibDigi::sn_ratio),
        MakeField("adm", &CalibDigi::adm),
        MakeField("chip", &CalibDigi::chip),
        MakeField("ch", &CalibDigi::ch),
        MakeField("flags", &CalibDigi::flags));
  }
};

// Mapped detector strip hit (DirectChannelMapper / MuxStripResolver).
struct StripHit {
  static constexpr const char* kTypeName = "muon.edm.StripHit";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t det_id32{0};
  std::uint32_t elec_id32{0};
  float charge_fc{0.0f};
  float signal_adc{0.0f};
  float sn_ratio{0.0f};
  float strip_pos_mm{0.0f};
  std::int16_t strip{-1};
  std::int8_t layer{-1};
  char axis{'-'};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};
  bool is_seed{false};
  bool is_mux_resolved{false};
  std::uint8_t calib_flags{kCalibFlagNone};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &StripHit::event_key),
        MakeField("unwrapped_ticks", &StripHit::unwrapped_ticks),
        MakeField("trigger_id", &StripHit::trigger_id),
        MakeField("det_id32", &StripHit::det_id32),
        MakeField("elec_id32", &StripHit::elec_id32),
        MakeField("charge_fc", &StripHit::charge_fc),
        MakeField("signal_adc", &StripHit::signal_adc),
        MakeField("sn_ratio", &StripHit::sn_ratio),
        MakeField("strip_pos_mm", &StripHit::strip_pos_mm),
        MakeField("strip", &StripHit::strip),
        MakeField("layer", &StripHit::layer),
        MakeField("axis", &StripHit::axis),
        MakeField("adm", &StripHit::adm),
        MakeField("chip", &StripHit::chip),
        MakeField("ch", &StripHit::ch),
        MakeField("is_seed", &StripHit::is_seed),
        MakeField("is_mux_resolved", &StripHit::is_mux_resolved),
        MakeField("calib_flags", &StripHit::calib_flags));
  }
};

// 1D contiguous strip cluster on a detector plane (layer, axis).
struct Cluster1D {
  static constexpr const char* kTypeName = "muon.edm.Cluster1D";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t first_hit_idx{0};
  std::uint32_t hit_count{0};
  float centroid_strip{0.0f};
  float pos_local_mm{0.0f};
  float pos_sigma_mm{0.0f};
  float total_charge_fc{0.0f};
  float total_signal_adc{0.0f};
  float max_sn{0.0f};
  std::int16_t seed_strip{-1};
  std::uint16_t strip_count{0};
  std::uint16_t gap_count{0};
  std::int8_t layer{-1};
  char axis{'-'};
  std::uint8_t calib_flags{kCalibFlagNone};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &Cluster1D::event_key),
        MakeField("unwrapped_ticks", &Cluster1D::unwrapped_ticks),
        MakeField("trigger_id", &Cluster1D::trigger_id),
        MakeField("first_hit_idx", &Cluster1D::first_hit_idx),
        MakeField("hit_count", &Cluster1D::hit_count),
        MakeField("centroid_strip", &Cluster1D::centroid_strip),
        MakeField("pos_local_mm", &Cluster1D::pos_local_mm),
        MakeField("pos_sigma_mm", &Cluster1D::pos_sigma_mm),
        MakeField("total_charge_fc", &Cluster1D::total_charge_fc),
        MakeField("total_signal_adc", &Cluster1D::total_signal_adc),
        MakeField("max_sn", &Cluster1D::max_sn),
        MakeField("seed_strip", &Cluster1D::seed_strip),
        MakeField("strip_count", &Cluster1D::strip_count),
        MakeField("gap_count", &Cluster1D::gap_count),
        MakeField("layer", &Cluster1D::layer),
        MakeField("axis", &Cluster1D::axis),
        MakeField("calib_flags", &Cluster1D::calib_flags));
  }
};

struct SpacePointTag {};

// Auxiliary sensor record for multi-source fusion (T5_multi_source_fusion.toml).
struct AuxSensorSample {
  static constexpr const char* kTypeName = "muon.edm.AuxSensorSample";

  std::uint64_t sync_key{0};
  std::uint64_t timestamp_ns{0};
  std::uint32_t sensor_id{0};
  double pos_x_mm{0.0};
  double pos_y_mm{0.0};
  double pos_z_mm{0.0};
  double pitch_deg{0.0};
  double roll_deg{0.0};
  double yaw_deg{0.0};
  double temp_c{25.0};
  double pressure_kpa{101.325};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("sync_key", &AuxSensorSample::sync_key),
        MakeField("timestamp_ns", &AuxSensorSample::timestamp_ns),
        MakeField("sensor_id", &AuxSensorSample::sensor_id),
        MakeField("pos_x_mm", &AuxSensorSample::pos_x_mm),
        MakeField("pos_y_mm", &AuxSensorSample::pos_y_mm),
        MakeField("pos_z_mm", &AuxSensorSample::pos_z_mm),
        MakeField("pitch_deg", &AuxSensorSample::pitch_deg),
        MakeField("roll_deg", &AuxSensorSample::roll_deg),
        MakeField("yaw_deg", &AuxSensorSample::yaw_deg),
        MakeField("temp_c", &AuxSensorSample::temp_c),
        MakeField("pressure_kpa", &AuxSensorSample::pressure_kpa));
  }
};

// Synchronized multi-source track + pose/sensor record.
struct FusedEvent {
  static constexpr const char* kTypeName = "muon.edm.FusedEvent";

  std::uint64_t event_key{0};
  std::uint32_t trigger_id{0};
  std::uint64_t t0_ns{0};
  double world_x0_mm{0.0};
  double world_y0_mm{0.0};
  double world_z0_mm{0.0};
  double dir_x{0.0};
  double dir_y{0.0};
  double dir_z{1.0};
  double rmse_mm{0.0};
  double sensor_temp_c{25.0};
  double sensor_pressure_kpa{101.325};
  std::uint8_t n_layers{0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &FusedEvent::event_key),
        MakeField("trigger_id", &FusedEvent::trigger_id),
        MakeField("t0_ns", &FusedEvent::t0_ns),
        MakeField("world_x0_mm", &FusedEvent::world_x0_mm),
        MakeField("world_y0_mm", &FusedEvent::world_y0_mm),
        MakeField("world_z0_mm", &FusedEvent::world_z0_mm),
        MakeField("dir_x", &FusedEvent::dir_x),
        MakeField("dir_y", &FusedEvent::dir_y),
        MakeField("dir_z", &FusedEvent::dir_z),
        MakeField("rmse_mm", &FusedEvent::rmse_mm),
        MakeField("sensor_temp_c", &FusedEvent::sensor_temp_c),
        MakeField("sensor_pressure_kpa", &FusedEvent::sensor_pressure_kpa),
        MakeField("n_layers", &FusedEvent::n_layers));
  }
};

// 3D voxel accumulator row produced by demo voxel plugin.
struct VoxelCell {
  static constexpr const char* kTypeName = "muon.edm.VoxelCell";

  std::int32_t vx{0};
  std::int32_t vy{0};
  std::int32_t vz{0};
  std::uint32_t track_count{0};
  double total_path_mm{0.0};
  double density_score{0.0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("vx", &VoxelCell::vx),
        MakeField("vy", &VoxelCell::vy),
        MakeField("vz", &VoxelCell::vz),
        MakeField("track_count", &VoxelCell::track_count),
        MakeField("total_path_mm", &VoxelCell::total_path_mm),
        MakeField("density_score", &VoxelCell::density_score));
  }
};

}  // namespace muon::edm
