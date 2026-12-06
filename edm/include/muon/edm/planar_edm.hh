#pragma once

#include <cstdint>

#include "muon/edm/reflection.hh"

namespace muon::edm {

// Raw byte chunk view referencing FlatTable<RawBytesSlice>::byte_pool().
struct RawBytesSlice {
  static constexpr const char* kTypeName = "muon.edm.RawBytesSlice";

  std::uint32_t byte_offset{0};
  std::uint32_t byte_length{0};
  std::uint32_t source_index{0};
  std::uint32_t flags{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t host_mono_ns{0};
  std::uint64_t recorded_mono_ns{0};
  std::uint32_t first_frame_index{0};
  std::uint32_t frame_count{0};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("byte_offset", &RawBytesSlice::byte_offset),
        MakeField("byte_length", &RawBytesSlice::byte_length),
        MakeField("source_index", &RawBytesSlice::source_index),
        MakeField("flags", &RawBytesSlice::flags),
        MakeField("stream_offset_bytes", &RawBytesSlice::stream_offset_bytes),
        MakeField("host_mono_ns", &RawBytesSlice::host_mono_ns),
        MakeField("recorded_mono_ns", &RawBytesSlice::recorded_mono_ns),
        MakeField("first_frame_index", &RawBytesSlice::first_frame_index),
        MakeField("frame_count", &RawBytesSlice::frame_count));
  }
};

// Demuxed FX3 USB acquisition frame referencing FlatTable<Fx3FrameRef>::byte_pool().
struct Fx3FrameRef {
  static constexpr const char* kTypeName = "muon.edm.Fx3FrameRef";

  std::uint32_t byte_offset{0};
  std::uint32_t byte_length{0};
  std::uint64_t stream_offset_bytes{0};
  std::uint64_t host_mono_ns{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t device_timestamp_ticks{0};
  std::uint16_t frame_index{0};
  std::uint8_t source_index{0};
  std::uint8_t trigger_mode{0};
  bool crc_ok{false};
  bool index_gap{false};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("byte_offset", &Fx3FrameRef::byte_offset),
        MakeField("byte_length", &Fx3FrameRef::byte_length),
        MakeField("stream_offset_bytes", &Fx3FrameRef::stream_offset_bytes),
        MakeField("host_mono_ns", &Fx3FrameRef::host_mono_ns),
        MakeField("unwrapped_ticks", &Fx3FrameRef::unwrapped_ticks),
        MakeField("device_timestamp_ticks", &Fx3FrameRef::device_timestamp_ticks),
        MakeField("frame_index", &Fx3FrameRef::frame_index),
        MakeField("source_index", &Fx3FrameRef::source_index),
        MakeField("trigger_mode", &Fx3FrameRef::trigger_mode),
        MakeField("crc_ok", &Fx3FrameRef::crc_ok),
        MakeField("index_gap", &Fx3FrameRef::index_gap));
  }
};

// Decoded front-end channel sample from Adas1128Decoder.
struct RawDigi {
  static constexpr const char* kTypeName = "muon.edm.RawDigi";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t adc_raw{0};
  std::int32_t adc_signed{0};
  std::uint16_t frame_index{0};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ch{0};          // 0-based channel [0..127]
  std::uint8_t ram_id{0};
  std::uint8_t trigger_mode{0};
  bool underflow_wrapped{false};
  bool crc_ok{true};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &RawDigi::event_key),
        MakeField("unwrapped_ticks", &RawDigi::unwrapped_ticks),
        MakeField("trigger_id", &RawDigi::trigger_id),
        MakeField("adc_raw", &RawDigi::adc_raw),
        MakeField("adc_signed", &RawDigi::adc_signed),
        MakeField("frame_index", &RawDigi::frame_index),
        MakeField("adm", &RawDigi::adm),
        MakeField("chip", &RawDigi::chip),
        MakeField("ch", &RawDigi::ch),
        MakeField("ram_id", &RawDigi::ram_id),
        MakeField("trigger_mode", &RawDigi::trigger_mode),
        MakeField("underflow_wrapped", &RawDigi::underflow_wrapped),
        MakeField("crc_ok", &RawDigi::crc_ok));
  }
};

// Decoded ADAS1128 chip diagnostics per frame.
struct ChipDiag {
  static constexpr const char* kTypeName = "muon.edm.ChipDiag";

  std::uint64_t event_key{0};
  std::uint64_t unwrapped_ticks{0};
  std::uint32_t trigger_id{0};
  std::uint32_t cr0_raw{0};
  std::uint32_t cr1_raw{0};
  std::uint32_t error_flags{0};
  std::uint16_t frame_index{0};
  std::uint16_t temp_raw{0};
  std::uint16_t vt_raw{0};
  std::uint16_t hit_count{0};
  std::uint8_t adm{0};
  std::uint8_t chip{0};
  std::uint8_t ram_id{0};
  std::uint8_t sr_raw{0};
  std::uint8_t trigger_mode{0};
  bool has_temp{false};
  bool has_vt{false};
  bool has_cr0{false};
  bool has_cr1{false};
  bool crc_ok{true};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &ChipDiag::event_key),
        MakeField("unwrapped_ticks", &ChipDiag::unwrapped_ticks),
        MakeField("trigger_id", &ChipDiag::trigger_id),
        MakeField("cr0_raw", &ChipDiag::cr0_raw),
        MakeField("cr1_raw", &ChipDiag::cr1_raw),
        MakeField("error_flags", &ChipDiag::error_flags),
        MakeField("frame_index", &ChipDiag::frame_index),
        MakeField("temp_raw", &ChipDiag::temp_raw),
        MakeField("vt_raw", &ChipDiag::vt_raw),
        MakeField("hit_count", &ChipDiag::hit_count),
        MakeField("adm", &ChipDiag::adm),
        MakeField("chip", &ChipDiag::chip),
        MakeField("ram_id", &ChipDiag::ram_id),
        MakeField("sr_raw", &ChipDiag::sr_raw),
        MakeField("trigger_mode", &ChipDiag::trigger_mode),
        MakeField("has_temp", &ChipDiag::has_temp),
        MakeField("has_vt", &ChipDiag::has_vt),
        MakeField("has_cr0", &ChipDiag::has_cr0),
        MakeField("has_cr1", &ChipDiag::has_cr1),
        MakeField("crc_ok", &ChipDiag::crc_ok));
  }
};

enum CalibDigiFlags : std::uint8_t {
  kCalibFlagNone = 0U,
  kCalibFlagSeed = 1U << 0U,
  kCalibFlagMasked = 1U << 1U,
  kCalibFlagGainApplied = 1U << 2U,
  kCalibFlagPedFallback = 1U << 3U,
  kCalibFlagCmSubtracted = 1U << 4U,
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
        MakeField("is_mux_resolved", &StripHit::is_mux_resolved));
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
  float total_charge_fc{0.0f};
  float total_signal_adc{0.0f};
  float max_sn{0.0f};
  std::int16_t seed_strip{-1};
  std::uint16_t strip_count{0};
  std::uint16_t gap_count{0};
  std::int8_t layer{-1};
  char axis{'-'};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &Cluster1D::event_key),
        MakeField("unwrapped_ticks", &Cluster1D::unwrapped_ticks),
        MakeField("trigger_id", &Cluster1D::trigger_id),
        MakeField("first_hit_idx", &Cluster1D::first_hit_idx),
        MakeField("hit_count", &Cluster1D::hit_count),
        MakeField("centroid_strip", &Cluster1D::centroid_strip),
        MakeField("pos_local_mm", &Cluster1D::pos_local_mm),
        MakeField("total_charge_fc", &Cluster1D::total_charge_fc),
        MakeField("total_signal_adc", &Cluster1D::total_signal_adc),
        MakeField("max_sn", &Cluster1D::max_sn),
        MakeField("seed_strip", &Cluster1D::seed_strip),
        MakeField("strip_count", &Cluster1D::strip_count),
        MakeField("gap_count", &Cluster1D::gap_count),
        MakeField("layer", &Cluster1D::layer),
        MakeField("axis", &Cluster1D::axis));
  }
};

struct SpacePointTag {};

// Paired 3D detector spacepoint (X cluster + Y cluster at layer Z).
struct SpacePoint {
  static constexpr const char* kTypeName = "muon.edm.SpacePoint";

  std::uint64_t event_key{0};
  std::uint32_t trigger_id{0};
  OneToOne<Cluster1D> x_cluster{};
  OneToOne<Cluster1D> y_cluster{};
  double x_mm{0.0};
  double y_mm{0.0};
  double z_mm{0.0};
  float x_charge_fc{0.0f};
  float y_charge_fc{0.0f};
  std::uint16_t x_cluster_size{0};
  std::uint16_t y_cluster_size{0};
  std::int8_t layer{-1};

  static constexpr auto reflect() {
    return std::make_tuple(
        MakeField("event_key", &SpacePoint::event_key),
        MakeField("trigger_id", &SpacePoint::trigger_id),
        MakeRelField("x_cluster", &SpacePoint::x_cluster),
        MakeRelField("y_cluster", &SpacePoint::y_cluster),
        MakeField("x_mm", &SpacePoint::x_mm),
        MakeField("y_mm", &SpacePoint::y_mm),
        MakeField("z_mm", &SpacePoint::z_mm),
        MakeField("x_charge_fc", &SpacePoint::x_charge_fc),
        MakeField("y_charge_fc", &SpacePoint::y_charge_fc),
        MakeField("x_cluster_size", &SpacePoint::x_cluster_size),
        MakeField("y_cluster_size", &SpacePoint::y_cluster_size),
        MakeField("layer", &SpacePoint::layer));
  }
};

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
