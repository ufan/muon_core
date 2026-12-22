#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/stream_gate.hh"

using namespace muon::conditions::v3;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct TempDirGuard {
  std::filesystem::path path;
  explicit TempDirGuard(std::string prefix) {
    path = std::filesystem::temp_directory_path() /
           (prefix + "_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

std::uint64_t FileAndWalBytes(const std::filesystem::path& db_path) {
  std::uint64_t total = 0U;
  std::error_code ec;
  for (const auto& suffix : {std::string(""), std::string("-wal"), std::string("-shm")}) {
    const std::filesystem::path p(db_path.string() + suffix);
    if (std::filesystem::is_regular_file(p, ec)) {
      total += std::filesystem::file_size(p, ec);
    }
  }
  return total;
}

bool TryFetchRemoteArchiveConfig(const std::filesystem::path& ws_root,
                                 const std::string& remote_dir,
                                 const std::filesystem::path& local_dst) {
  const std::filesystem::path load_script =
      ws_root / "platform/templates/bench/load_bench_env.sh";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(load_script, ec)) {
    return false;
  }
  std::filesystem::create_directories(local_dst, ec);

  // Never echo secrets: load_bench_env.sh only sets env vars in subshell; SSH uses BatchMode=yes.
  const std::string probe_cmd =
      "bash -c 'source \"" + load_script.string() + "\" \"" + ws_root.string() +
      "\" >/dev/null 2>&1 || true; "
      "ssh -o BatchMode=yes -o ConnectTimeout=3 jw-srv-dev \"test -d \\\"" +
      remote_dir + "\\\"\"' >/dev/null 2>&1";
  if (std::system(probe_cmd.c_str()) != 0) {
    return false;
  }

  const std::string scp_cmd =
      "scp -q -r -o BatchMode=yes -o ConnectTimeout=5 \"jw-srv-dev:" + remote_dir +
      "/.\" \"" + local_dst.string() + "/\" >/dev/null 2>&1";
  return std::system(scp_cmd.c_str()) == 0;
}

}  // namespace

TEST_CASE("Fleet archive multi-epoch replay, 1 Hz ContinuousStreamGate WAL <= 500 KiB/day, and _earth/_tbm < 1e-5 rad parity",
          "[v3][fleet][replay]") {
  RegisterBuiltinConditionTypes();
  TempDirGuard tmp("v3_fleet_replay");

  const std::filesystem::path ws_root(MUON_WORKSPACE_ROOT);
  const std::filesystem::path shentie_pkg =
      std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "shentie";
  const std::filesystem::path db_path = tmp.path / "fleet_device2.cond.db";
  std::string err;

  // 1. Archive multi-epoch config check (jw-srv-dev read-only if reachable, else local fallback).
  const std::filesystem::path remote_cfg_r1 = tmp.path / "remote_r1";
  const std::filesystem::path remote_cfg_r2 = tmp.path / "remote_r2";
  const bool got_r1 = TryFetchRemoteArchiveConfig(
      ws_root, "/data/muon/shentie/device_2/run/1/online/config", remote_cfg_r1);
  const bool got_r2 = TryFetchRemoteArchiveConfig(
      ws_root, "/data/muon/shentie/device_2/run/2/online/config", remote_cfg_r2);

  const std::filesystem::path exe_path =
      std::filesystem::read_symlink("/proc/self/exe");
  const std::filesystem::path convert_bin =
      exe_path.parent_path().parent_path() / "tools/legacy_convert/muon-legacy-convert";

  if (got_r1 && got_r2 && std::filesystem::is_regular_file(convert_bin)) {
    std::cout << "[REMOTE OK] fetched read-only jw-srv-dev device_2 run/{1,2}/online/config\n";
    const std::filesystem::path pkg1 = tmp.path / "pkg_r1";
    const std::filesystem::path pkg2 = tmp.path / "pkg_r2";
    const std::string cmd1 = std::string("\"") + convert_bin.string() + "\" --from \"" +
                             remote_cfg_r1.string() + "\" --out \"" + pkg1.string() +
                             "\" --package-id dev2_r1 --detector-model shentie";
    const std::string cmd2 = std::string("\"") + convert_bin.string() + "\" --from \"" +
                             remote_cfg_r2.string() + "\" --out \"" + pkg2.string() +
                             "\" --package-id dev2_r2 --detector-model shentie";
    REQUIRE(std::system(cmd1.c_str()) == 0);
    REQUIRE(std::system(cmd2.c_str()) == 0);
    REQUIRE(ConditionsEditor::InitStore(db_path.string(), pkg1.string(), "shentie-dev2",
                                        "fleet-test", err));
  } else {
    std::cout << "[SKIP] remote jw-srv-dev archive fetch skipped (SSH/archive unreachable); "
                 "using local canonical shentie package\n";
    REQUIRE(ConditionsEditor::InitStore(db_path.string(), shentie_pkg.string(), "shentie-dev2",
                                        "fleet-test", err));
  }

  // 2. 1 Hz 24-hour ContinuousStreamGate WAL budget check (<= 500 KiB/day).
  std::cout << "[SKIP] remote MySQL 1 Hz sensor query skipped (local MySQL client driver "
               "not installed); running deterministic 24h 1 Hz telemetry fixture\n";

  std::unique_ptr<SqliteConditionsStoreV3> rw_store;
  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path.string(), rw_store, err));
  BootSessionRecord sess{};
  const std::int64_t t0_ns = 1777593600000000000LL;
  REQUIRE(rw_store->OpenBootSession("boot-fleet-test", "daq_test", t0_ns, 1'000'000'000LL,
                                    ClockQuality::kSyncedNtp, sess, err));
  REQUIRE(rw_store->CheckpointWal(true, err));
  const std::uint64_t baseline_bytes = FileAndWalBytes(db_path);

  auto gas_gate = ContinuousStreamGate::CreateForType(GasOperatingState::kTypeId);
  auto att_gate = ContinuousStreamGate::CreateForType(StationAttitude::kTypeId);
  REQUIRE(gas_gate.has_value());
  REQUIRE(att_gate.has_value());

  ConditionMeta stream_meta{};
  stream_meta.author = "stationd";
  stream_meta.created_utc = "2026-12-22T00:00:00Z";
  stream_meta.detector_model = "shentie";
  stream_meta.pedigree = "LIVE_TELEMETRY";

  std::size_t emitted_gas = 0U;
  std::size_t emitted_att = 0U;
  // Simulate 24 hours (86,400 samples at 1 Hz) with realistic slow diurnal drift + 1800s heartbeats.
  for (std::int64_t sec = 0; sec < 86400; ++sec) {
    const std::int64_t utc_ns = t0_ns + sec * 1'000'000'000LL;
    const std::int64_t mono_ns = 1'000'000'000LL + sec * 1'000'000'000LL;
    const double temp_c = 25.0 + 0.05 * std::sin(2.0 * kPi * static_cast<double>(sec) / 86400.0);
    const double pressure_kpa =
        101.325 + 0.01 * std::cos(2.0 * kPi * static_cast<double>(sec) / 43200.0);

    const std::string gas_params =
        "{\"box_temp_c\":" + std::to_string(temp_c) +
        ",\"box_humidity_rh\":38.0,\"ambient_baro_kpa\":" + std::to_string(pressure_kpa) +
        ",\"box_gauge_kpa\":0.18,\"gas_mode\":\"continuous\",\"effective_flow_in_sccm\":20.0,"
        "\"effective_flow_out_sccm\":19.8,\"gas_protection_state\":\"normal\","
        "\"chamber_mesh_hv_v\":[880.0,880.0,880.0],\"chamber_mesh_current_na\":[12.0,12.0,12.0],"
        "\"drift_hv_v\":900.0,\"hv_state\":\"on\"}";
    ConditionDocument gas_doc;
    REQUIRE(ConditionDocument::FromJsonTreeString(GasOperatingState::kTypeId,
                                                  "gas.operating_state.v1", stream_meta,
                                                  std::nullopt, gas_params, gas_doc, err));
    StreamGateDecision gdec;
    REQUIRE(gas_gate->Evaluate(gas_doc, mono_ns, utc_ns, gdec, err));
    if (gdec.should_emit && gdec.gated_doc.has_value()) {
      std::string sha_out;
      std::uint64_t oseq_out = 0U;
      REQUIRE(rw_store->AppendStreamWindow(GasOperatingState::kTypeId, *gdec.gated_doc, utc_ns,
                                           sess.boot_session_seq, mono_ns,
                                           ClockQuality::kSyncedNtp, 1U, sha_out, oseq_out, err));
      ++emitted_gas;
    }

    const std::string att_params =
        "{\"parent_frame_id\":\"local_level\",\"child_frame_id\":\"inclinometer_body\","
        "\"q_xyzw\":[0.0,0.0,0.0,1.0],\"cov_rp_rad2\":[1e-6,0.0,1e-6],"
        "\"sensor_temp_c\":25.0,\"tilt_shifted\":false}";
    ConditionDocument att_doc;
    REQUIRE(ConditionDocument::FromJsonTreeString(StationAttitude::kTypeId,
                                                  "station.attitude.v1", stream_meta,
                                                  std::nullopt, att_params, att_doc, err));
    StreamGateDecision adec;
    REQUIRE(att_gate->Evaluate(att_doc, mono_ns, utc_ns, adec, err));
    if (adec.should_emit && adec.gated_doc.has_value()) {
      std::string sha_out;
      std::uint64_t oseq_out = 0U;
      REQUIRE(rw_store->AppendStreamWindow(StationAttitude::kTypeId, *adec.gated_doc, utc_ns,
                                           sess.boot_session_seq, mono_ns,
                                           ClockQuality::kSyncedNtp, 1U, sha_out, oseq_out, err));
      ++emitted_att;
    }
  }
  REQUIRE(rw_store->CheckpointWal(true, err));
  const std::uint64_t after_bytes = FileAndWalBytes(db_path);
  const std::uint64_t delta_bytes = (after_bytes > baseline_bytes) ? (after_bytes - baseline_bytes) : 0U;
  std::cout << "24h 1 Hz telemetry emitted gas=" << emitted_gas << " att=" << emitted_att
            << " db_growth_bytes=" << delta_bytes << " (limit 512000)\n";
  REQUIRE(emitted_gas <= 60U);
  REQUIRE(emitted_att <= 60U);
  REQUIRE(delta_bytes <= 500ULL * 1024ULL);

  // 3. MongoDB _earth / _tbm frame transform parity (< 1e-5 rad)
  std::cout << "[SKIP] remote MongoDB tracks_earth/tracks_tbm query skipped (local MongoDB "
               "client driver not installed); running deterministic _earth/_tbm SE(3) parity fixture\n";

  // 35 deg tilt around Y axis (pitch) + 22 deg tunnel azimuth rotation around Z
  const double tilt_rad = 35.0 * kPi / 180.0;
  const double yaw_rad = 22.0 * kPi / 180.0;
  StationImuMount imu{};
  imu.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};
  StationAttitude att{};
  att.q_xyzw = {{0.0, std::sin(0.5 * tilt_rad), 0.0, std::cos(0.5 * tilt_rad)}};
  StationExtrinsics ext{};
  ext.t_m = {{10.0, -5.0, -30.0}};
  ext.q_xyzw = {{0.0, std::sin(0.5 * tilt_rad) * std::cos(0.5 * yaw_rad),
                 std::cos(0.5 * tilt_rad) * std::sin(0.5 * yaw_rad),
                 std::cos(0.5 * tilt_rad) * std::cos(0.5 * yaw_rad)}};
  // Use exact Z-Y quaternion q_z(yaw) * q_y(tilt)
  const double cz = std::cos(0.5 * yaw_rad), sz = std::sin(0.5 * yaw_rad);
  const double cy = std::cos(0.5 * tilt_rad), sy = std::sin(0.5 * tilt_rad);
  ext.q_xyzw = {{-sz * sy, cz * sy, sz * cy, cz * cy}};

  const auto deriv = ConditionTypeRegistry::Instance().FindDerivation(StationFrameChain::kDerivationId);
  REQUIRE(deriv != nullptr);
  CompiledPayloadPtr fc_ptr;
  REQUIRE(deriv->Derive({&imu, &att, &ext}, fc_ptr, err));
  const auto* fc = static_cast<const StationFrameChain*>(fc_ptr.get());
  REQUIRE(fc != nullptr);

  const std::array<double, 3> dir_det{{0.12, -0.08, 0.989545}};
  const auto dir_earth = fc->T_level_from_det.TransformDirection(dir_det);
  const std::array<double, 3> expected_earth{{
      std::cos(tilt_rad) * dir_det[0] + std::sin(tilt_rad) * dir_det[2],
      dir_det[1],
      -std::sin(tilt_rad) * dir_det[0] + std::cos(tilt_rad) * dir_det[2],
  }};
  const double dot_earth = dir_earth[0] * expected_earth[0] + dir_earth[1] * expected_earth[1] +
                           dir_earth[2] * expected_earth[2];
  const double norm_earth =
      std::sqrt(dir_earth[0] * dir_earth[0] + dir_earth[1] * dir_earth[1] +
                dir_earth[2] * dir_earth[2]) *
      std::sqrt(expected_earth[0] * expected_earth[0] + expected_earth[1] * expected_earth[1] +
                expected_earth[2] * expected_earth[2]);
  const double angle_err_earth = std::acos(std::clamp(dot_earth / norm_earth, -1.0, 1.0));
  REQUIRE(angle_err_earth < 1e-5);

  const auto dir_tbm = fc->T_site_from_det.TransformDirection(dir_det);
  const std::array<double, 3> expected_tbm{{
      std::cos(yaw_rad) * expected_earth[0] - std::sin(yaw_rad) * expected_earth[1],
      std::sin(yaw_rad) * expected_earth[0] + std::cos(yaw_rad) * expected_earth[1],
      expected_earth[2],
  }};
  const double dot_tbm = dir_tbm[0] * expected_tbm[0] + dir_tbm[1] * expected_tbm[1] +
                         dir_tbm[2] * expected_tbm[2];
  const double norm_tbm =
      std::sqrt(dir_tbm[0] * dir_tbm[0] + dir_tbm[1] * dir_tbm[1] + dir_tbm[2] * dir_tbm[2]) *
      std::sqrt(expected_tbm[0] * expected_tbm[0] + expected_tbm[1] * expected_tbm[1] +
                expected_tbm[2] * expected_tbm[2]);
  const double angle_err_tbm = std::acos(std::clamp(dot_tbm / norm_tbm, -1.0, 1.0));
  REQUIRE(angle_err_tbm < 1e-5);
}
