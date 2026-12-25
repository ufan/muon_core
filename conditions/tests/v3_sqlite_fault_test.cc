#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"
#include "muon/conditions/v3/types.hh"

namespace {

using namespace muon::conditions::v3;

struct TempDirGuard {
  std::filesystem::path dir;
  explicit TempDirGuard(std::string prefix) {
    dir = std::filesystem::temp_directory_path() /
          (prefix + "_" + std::to_string(static_cast<long>(::getpid())));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    // Restore writable permissions if a test left 0555 subdirs.
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
      std::filesystem::permissions(it->path(),
                                   std::filesystem::perms::owner_all,
                                   std::filesystem::perm_options::add,
                                   ec);
    }
    std::filesystem::permissions(dir,
                                 std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add,
                                 ec);
    std::filesystem::remove_all(dir, ec);
  }
};

ConditionDocument MakeGasDoc(double temp_c, std::string_view label = "nominal") {
  ConditionMeta meta{};
  meta.author = "fault_test";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "muon_planar_v3";
  meta.pedigree = "LIVE_TELEMETRY";
  meta.label = std::string(label);

  nlohmann::json params = {
      {"box_temp_c", temp_c},
      {"box_humidity_rh", 30.0},
      {"ambient_baro_kpa", 101.325},
      {"box_gauge_kpa", 0.05},
      {"gas_mode", "continuous"},
      {"effective_flow_in_sccm", 50.0},
      {"effective_flow_out_sccm", 49.5},
      {"gas_protection_state", "normal"},
      {"chamber_mesh_hv_v", {880.0, 880.0, 880.0}},
      {"chamber_mesh_current_na", {120.0, 115.0, 110.0}},
      {"drift_hv_v", 1500.0},
      {"hv_state", "on"},
  };
  ConditionDocument doc;
  std::string err;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      "gas.operating_state", "v1", std::move(meta), std::nullopt, params.dump(), doc, err));
  return doc;
}

ConditionDocument MakeAttitudeDoc(double roll_rad, bool tilt_shifted) {
  ConditionMeta meta{};
  meta.author = "fault_test";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "muon_planar_v3";
  meta.pedigree = "LIVE_TELEMETRY";
  const double h = 0.5 * roll_rad;
  nlohmann::json params = {
      {"parent_frame_id", "local_level"},
      {"child_frame_id", "inclinometer_body"},
      {"q_xyzw", {std::sin(h), 0.0, 0.0, std::cos(h)}},
      {"cov_rp_rad2", {1e-6, 1e-6}},
      {"sensor_temp_c", 21.0},
      {"tilt_shifted", tilt_shifted},
  };
  ConditionDocument doc;
  std::string err;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      "station.attitude", "v1", std::move(meta), std::nullopt, params.dump(), doc, err));
  return doc;
}

void RegisterCoreTypes(SqliteConditionsStoreV3& store) {
  std::string err;
  for (const auto& [ctype, cls] : {
           std::pair<const char*, ConditionLifecycleClass>{
               "gas.operating_state", ConditionLifecycleClass::kContinuousStream},
           std::pair<const char*, ConditionLifecycleClass>{
               "station.attitude", ConditionLifecycleClass::kContinuousStream},
           std::pair<const char*, ConditionLifecycleClass>{
               "station.extrinsics", ConditionLifecycleClass::kContinuousStream},
       }) {
    ConditionTypeTraits tr{};
    tr.condition_type = ctype;
    tr.schema_version = "v1";
    tr.lifecycle_class = cls;
    tr.repr_kind = ConditionReprKind::kJsonTree;
    REQUIRE(store.EnsureTypeRegistered(tr, "{}", 1000, err));

    TimelineRecord onl{};
    onl.condition_type = ctype;
    onl.timeline = kTimelineOnline;
    onl.timeline_policy = "since_stream";
    onl.created_utc_ns = 1000;
    REQUIRE(store.EnsureTimeline(onl, err));

    TimelineRecord rec{};
    rec.condition_type = ctype;
    rec.timeline = kTimelineReconciled;
    rec.parent_timeline = kTimelineOnline;
    rec.timeline_policy = "overlay_bounded";
    rec.created_utc_ns = 1000;
    REQUIRE(store.EnsureTimeline(rec, err));
  }
}

std::set<int> SnapshotMatchingFds(const std::string& path_prefix) {
  std::set<int> out;
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return out;
  }
  struct dirent* ent = nullptr;
  while ((ent = ::readdir(dir)) != nullptr) {
    if (ent->d_name[0] == '.') {
      continue;
    }
    const int fd = std::atoi(ent->d_name);
    if (fd < 3) {
      continue;
    }
    char link_buf[4096];
    const std::string fd_path = std::string("/proc/self/fd/") + ent->d_name;
    const ssize_t n = ::readlink(fd_path.c_str(), link_buf, sizeof(link_buf) - 1);
    if (n <= 0) {
      continue;
    }
    link_buf[n] = '\0';
    const std::string target(link_buf);
    if (target.rfind(path_prefix, 0U) == 0U) {
      out.insert(fd);
    }
  }
  ::closedir(dir);
  return out;
}

void AssertOnlyReadOnlyFdsForPrefix(const std::string& path_prefix,
                                    const std::set<int>* exclude_fds = nullptr) {
  DIR* dir = ::opendir("/proc/self/fd");
  REQUIRE(dir != nullptr);
  struct dirent* ent = nullptr;
  int matched = 0;
  while ((ent = ::readdir(dir)) != nullptr) {
    if (ent->d_name[0] == '.') {
      continue;
    }
    const int fd = std::atoi(ent->d_name);
    if (fd < 3) {
      continue;
    }
    if (exclude_fds != nullptr && exclude_fds->count(fd) > 0U) {
      continue;
    }
    char link_buf[4096];
    const std::string fd_path = std::string("/proc/self/fd/") + ent->d_name;
    const ssize_t n = ::readlink(fd_path.c_str(), link_buf, sizeof(link_buf) - 1);
    if (n <= 0) {
      continue;
    }
    link_buf[n] = '\0';
    const std::string target(link_buf);
    if (target.rfind(path_prefix, 0U) == 0U) {
      const int flags = ::fcntl(fd, F_GETFL);
      REQUIRE(flags >= 0);
      REQUIRE((flags & O_ACCMODE) == O_RDONLY);
      ++matched;
    }
  }
  ::closedir(dir);
  REQUIRE(matched >= 1);
}

}  // namespace

TEST_CASE("Magic application_id, O_RDONLY FD check, and wal_checkpoint(TRUNCATE)",
          "[conditions][v3][sqlite][fd]") {
  TempDirGuard tmp("muon_v3_fd_chk");
  std::string err;

  // Reject legacy/wrong application_id and corrupt DBs.
  const std::string legacy_db = (tmp.dir / "legacy_v2.db").string();
  {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2(legacy_db.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "CREATE TABLE foo(x INT); INSERT INTO foo VALUES (1);", nullptr, nullptr, nullptr) ==
            SQLITE_OK);
    sqlite3_close(raw);
  }
  {
    std::unique_ptr<SqliteConditionsStoreV3> ro;
    REQUIRE(!SqliteConditionsStoreV3::OpenReadOnly(legacy_db, ro, err));
    REQUIRE(!err.empty());
    std::unique_ptr<SqliteConditionsStoreV3> wr;
    REQUIRE(!SqliteConditionsStoreV3::OpenWriter(legacy_db, wr, err));
    REQUIRE(!err.empty());
  }

  // Corrupt non-SQLite file must fail fast.
  const std::string corrupt_db = (tmp.dir / "corrupt.db").string();
  {
    std::ofstream ofs(corrupt_db, std::ios::binary);
    ofs << "not a sqlite file at all!";
  }
  {
    std::unique_ptr<SqliteConditionsStoreV3> ro;
    REQUIRE(!SqliteConditionsStoreV3::OpenReadOnly(corrupt_db, ro, err));
  }

  // Create valid v3 store, write rows, verify CheckpointWal(true) truncates WAL cleanly.
  const std::string db_path = (tmp.dir / "station.db").string();
  StationMetaRecord meta{};
  meta.station_id = "st_fd";
  meta.db_instance_uuid = "fd-check-uuid-000001";
  meta.created_utc_ns = 1000;
  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, writer, err));
  RegisterCoreTypes(*writer);

  for (int i = 0; i < 50; ++i) {
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(writer->AppendStreamWindow("gas.operating_state",
                                       MakeGasDoc(20.0 + 0.1 * i),
                                       1000000LL * (i + 1),
                                       0U,
                                       1000000LL * (i + 1),
                                       ClockQuality::kSyncedNtp,
                                       1U,
                                       sha,
                                       oseq,
                                       err));
    // Exercise Resolve and LoadDocument before checkpoint to confirm ScopedStmtReset leaves 0
    // active statements.
    std::optional<EffectiveWindow> ew;
    REQUIRE(writer->Resolve(
        "gas.operating_state", kConditionSetLiveOnline, true, 1000000LL * (i + 1), ew, err));
    REQUIRE(ew.has_value());
    ConditionDocument loaded;
    REQUIRE(writer->LoadDocument(ew->payload_sha256, ew->calibration_json, loaded, err));
  }

  REQUIRE(writer->CheckpointWal(/*truncate=*/true, err));
  struct stat wal_st {};
  if (::stat((db_path + "-wal").c_str(), &wal_st) == 0) {
    REQUIRE(wal_st.st_size == 0);
  }

  // Immutable read-only open on checkpointed DB must open ONLY O_RDONLY FDs.
  {
    const auto writer_fds = SnapshotMatchingFds(db_path);
    std::unique_ptr<SqliteConditionsStoreV3> ro_imm;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_path, ro_imm, err, /*immutable=*/true));
    AssertOnlyReadOnlyFdsForPrefix(db_path, &writer_fds);
    std::optional<EffectiveWindow> ew;
    REQUIRE(ro_imm->Resolve(
        "gas.operating_state", kConditionSetLiveOnline, true, 50000000LL, ew, err));
    REQUIRE(ew.has_value());
  }

  // BackupToFile produces journal_mode=DELETE, opening strictly O_RDONLY even with immutable=false.
  const std::string bak_path = (tmp.dir / "backup_delete.db").string();
  REQUIRE(writer->BackupToFile(bak_path, err));
  writer->Close();
  {
    std::unique_ptr<SqliteConditionsStoreV3> ro_bak;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(bak_path, ro_bak, err, /*immutable=*/false));
    AssertOnlyReadOnlyFdsForPrefix(bak_path);
    std::string ic;
    REQUIRE(ro_bak->VerifyIntegrity(ic));
    REQUIRE(ic == "ok");
  }
}

TEST_CASE("chmod 0555 32-thread BackupToFile + immutable=1 concurrent readers",
          "[conditions][v3][sqlite][threads]") {
  TempDirGuard tmp("muon_v3_0555_threads");
  std::string err;

  const std::string src_db = (tmp.dir / "writer.db").string();
  StationMetaRecord meta{};
  meta.station_id = "st_0555";
  meta.db_instance_uuid = "ro-mount-uuid-000001";
  meta.created_utc_ns = 1000;
  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(src_db, meta, writer, err));
  RegisterCoreTypes(*writer);

  for (int i = 0; i < 20; ++i) {
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(writer->AppendStreamWindow("gas.operating_state",
                                       MakeGasDoc(25.0 + i),
                                       1000000LL * (i + 1),
                                       0U,
                                       1000000LL * (i + 1),
                                       ClockQuality::kSyncedNtp,
                                       1U,
                                       sha,
                                       oseq,
                                       err));
  }

  const std::filesystem::path ro_dir = tmp.dir / "ro_mount";
  std::filesystem::create_directories(ro_dir);
  const std::string bak_db = (ro_dir / "conditions.db").string();
  REQUIRE(writer->BackupToFile(bak_db, err));
  writer->Close();

  // Lock down permissions to 0444 file inside 0555 directory!
  REQUIRE(::chmod(bak_db.c_str(), 0444) == 0);
  REQUIRE(::chmod(ro_dir.c_str(), 0555) == 0);

  constexpr int kThreads = 32;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      const bool use_immutable = (t % 2 == 0);
      std::unique_ptr<SqliteConditionsStoreV3> ro;
      std::string local_err;
      if (!SqliteConditionsStoreV3::OpenReadOnly(bak_db, ro, local_err, use_immutable)) {
        failures.fetch_add(1);
        return;
      }
      for (int q = 1; q <= 20; ++q) {
        std::optional<EffectiveWindow> ew;
        if (!ro->Resolve("gas.operating_state",
                         kConditionSetLiveOnline,
                         true,
                         1000000LL * q,
                         ew,
                         local_err) ||
            !ew.has_value()) {
          failures.fetch_add(1);
          return;
        }
        ConditionDocument doc;
        if (!ro->LoadDocument(ew->payload_sha256, ew->calibration_json, doc, local_err) ||
            !doc.IsValid()) {
          failures.fetch_add(1);
          return;
        }
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }

  ::chmod(ro_dir.c_str(), 0755);
  ::chmod(bak_db.c_str(), 0644);
  REQUIRE(failures.load() == 0);
}

TEST_CASE("fork + SIGKILL WAL crash recovery preserves integrity_check == ok",
          "[conditions][v3][sqlite][sigkill]") {
  TempDirGuard tmp("muon_v3_sigkill");
  std::string err;

  const std::string db_path = (tmp.dir / "crash.db").string();
  {
    StationMetaRecord meta{};
    meta.station_id = "st_sigkill";
    meta.db_instance_uuid = "sigkill-uuid-0000001";
    meta.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> init_st;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, init_st, err));
    RegisterCoreTypes(*init_st);
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(init_st->AppendStreamWindow("gas.operating_state",
                                        MakeGasDoc(19.0),
                                        1000,
                                        0U,
                                        1000,
                                        ClockQuality::kSyncedNtp,
                                        1U,
                                        sha,
                                        oseq,
                                        err));
    REQUIRE(init_st->CheckpointWal(true, err));
  }

  int ready_pipe[2]{-1, -1};
  REQUIRE(::pipe(ready_pipe) == 0);

  const pid_t writer_pid = ::fork();
  REQUIRE(writer_pid >= 0);
  if (writer_pid == 0) {
    ::close(ready_pipe[0]);
    std::unique_ptr<SqliteConditionsStoreV3> wstore;
    std::string cerr;
    if (!SqliteConditionsStoreV3::OpenWriter(db_path, wstore, cerr)) {
      ::_exit(2);
    }
    int iter = 1;
    bool signaled = false;
    while (true) {
      std::string sha;
      std::uint64_t oseq = 0U;
      (void)wstore->AppendStreamWindow("gas.operating_state",
                                       MakeGasDoc(20.0 + 0.01 * iter),
                                       1000 + static_cast<std::int64_t>(iter) * 1000000LL,
                                       0U,
                                       static_cast<std::int64_t>(iter) * 1000000LL,
                                       ClockQuality::kSyncedNtp,
                                       1U,
                                       sha,
                                       oseq,
                                       cerr);
      if (!signaled && iter >= 5) {
        const char b = 1;
        const ssize_t ignored = ::write(ready_pipe[1], &b, 1);
        (void)ignored;
        signaled = true;
      }
      ++iter;
    }
  }
  ::close(ready_pipe[1]);

  const pid_t reader_pid = ::fork();
  REQUIRE(reader_pid >= 0);
  if (reader_pid == 0) {
    ::close(ready_pipe[0]);
    std::unique_ptr<SqliteConditionsStoreV3> rstore;
    std::string cerr;
    if (!SqliteConditionsStoreV3::OpenReadOnly(db_path, rstore, cerr, false)) {
      ::_exit(3);
    }
    while (true) {
      std::optional<EffectiveWindow> ew;
      if (rstore->Resolve("gas.operating_state",
                          kConditionSetLiveOnline,
                          true,
                          999999999999LL,
                          ew,
                          cerr) &&
          ew.has_value()) {
        ConditionDocument doc;
        if (!rstore->LoadDocument(ew->payload_sha256, ew->calibration_json, doc, cerr)) {
          ::_exit(4);
        }
      }
    }
  }

  char ready_b = 0;
  REQUIRE(::read(ready_pipe[0], &ready_b, 1) == 1);
  ::close(ready_pipe[0]);
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  ::kill(writer_pid, SIGKILL);
  ::kill(reader_pid, SIGKILL);

  int w_status = 0;
  int r_status = 0;
  REQUIRE(::waitpid(writer_pid, &w_status, 0) == writer_pid);
  REQUIRE(::waitpid(reader_pid, &r_status, 0) == reader_pid);
  if (WIFEXITED(r_status)) {
    REQUIRE(WEXITSTATUS(r_status) != 4);
  }

  std::unique_ptr<SqliteConditionsStoreV3> recovered;
  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_path, recovered, err));
  std::string ic_detail;
  REQUIRE(recovered->VerifyIntegrity(ic_detail));
  REQUIRE(ic_detail == "ok");

  std::optional<EffectiveWindow> latest;
  REQUIRE(recovered->Resolve(
      "gas.operating_state", kConditionSetLiveOnline, true, 999999999999LL, latest, err));
  REQUIRE(latest.has_value());
  ConditionDocument latest_doc;
  REQUIRE(recovered->LoadDocument(latest->payload_sha256, latest->calibration_json, latest_doc, err));
  REQUIRE(latest_doc.IsValid());
}

TEST_CASE("1970-RTC cold boot 1-hour slope preservation and HistoricalAttitude join",
          "[conditions][v3][rtc][synthesizer]") {
  TempDirGuard tmp("muon_v3_rtc_and_synth");
  std::string err;

  const std::string db_path = (tmp.dir / "rtc.db").string();
  StationMetaRecord meta{};
  meta.station_id = "st_rtc";
  meta.db_instance_uuid = "rtc-boot-uuid-000001";
  meta.created_utc_ns = 1766361600LL * 1000000000LL;
  std::unique_ptr<SqliteConditionsStoreV3> store;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, store, err));
  RegisterCoreTypes(*store);

  // Prior synced boot wrote at 2026-12-22T00:00:00Z.
  constexpr std::int64_t kSecNs = 1'000'000'000LL;
  const std::int64_t t_2026 = 1766361600LL * kSecNs;
  {
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(store->AppendStreamWindow("station.attitude",
                                      MakeAttitudeDoc(0.02, false),
                                      t_2026,
                                      0U,
                                      100LL * kSecNs,
                                      ClockQuality::kSyncedGnss,
                                      1U,
                                      sha,
                                      oseq,
                                      err));
  }

  // Reboot with dead RTC battery (opened_utc_ns = 5s after 1970-01-01!).
  const std::int64_t opened_1970_ns = 5LL * kSecNs;
  const std::int64_t opened_mono_ns = 2LL * kSecNs;
  BootSessionRecord boot2{};
  REQUIRE(store->OpenBootSession("kernel-boot-rtc-dead-02",
                                 "stationd",
                                 opened_1970_ns,
                                 opened_mono_ns,
                                 ClockQuality::kUnsyncedHoldover,
                                 boot2,
                                 err));
  REQUIRE(boot2.boot_session_seq == 1U);
  REQUIRE(boot2.session_base_utc_ns == t_2026 + kSecNs);

  // Emit 120 samples over 1 full hour (every 30s) and verify exact 1:1 slope.
  std::vector<std::int64_t> emitted_utcs;
  std::vector<std::int64_t> emitted_monos;
  for (int s = 0; s <= 120; ++s) {
    const std::int64_t mono_ns = opened_mono_ns + static_cast<std::int64_t>(s) * 30LL * kSecNs;
    const std::int64_t mapped_utc = boot2.MapMonoToUtcNs(mono_ns);
    const double roll = (s >= 60) ? 0.10 : 0.02;
    const bool shifted = (s >= 60);
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(store->AppendStreamWindow("station.attitude",
                                      MakeAttitudeDoc(roll, shifted),
                                      mapped_utc,
                                      boot2.boot_session_seq,
                                      mono_ns,
                                      ClockQuality::kUnsyncedHoldover,
                                      1U,
                                      sha,
                                      oseq,
                                      err));
    emitted_utcs.push_back(mapped_utc);
    emitted_monos.push_back(mono_ns);
    if (s > 0) {
      REQUIRE((emitted_utcs.back() - emitted_utcs.front()) ==
              (emitted_monos.back() - emitted_monos.front()));
    }
  }
  REQUIRE((emitted_utcs.back() - emitted_utcs.front()) == 3600LL * kSecNs);

  // Record late chrony/GNSS lock anchor.
  ClockAnchorRecord anchor{};
  REQUIRE(store->RecordClockAnchor(boot2.boot_session_seq,
                                   opened_mono_ns + 3600LL * kSecNs,
                                   t_2026 + 7200LL * kSecNs,
                                   ClockQuality::kSyncedGnss,
                                   opened_mono_ns + 3600LL * kSecNs,
                                   anchor,
                                   err));
  std::vector<ClockAnchorRecord> anchors;
  REQUIRE(store->ReadClockAnchors(meta.db_instance_uuid, boot2.boot_session_seq, anchors, err));
  REQUIRE(anchors.size() == 1U);
  REQUIRE(anchors[0].true_utc_ns == t_2026 + 7200LL * kSecNs);

  // SynthesizeExtrinsicsWithHistoricalAttitude across the tilt shift at s=60 (1800s)!
  const std::int64_t t_a = emitted_utcs[30];  // 900s
  const std::int64_t t_b = emitted_utcs[90];  // 2700s (spans tilt shift at 1800s)
  StationExtrinsics raw_ext{};
  raw_ext.site_origin_id = "ring_portal_01";
  raw_ext.position_source = "tbm_ring_log";
  raw_ext.t_m = {{10.0, 20.0, -5.0}};
  raw_ext.q_xyzw = {{0.0, 0.0, 0.0, 1.0}};
  raw_ext.ring_no = 42;
  std::string promo_id;
  REQUIRE(store->SynthesizeExtrinsicsWithHistoricalAttitude(
      t_a, t_b, raw_ext, kTimelineReconciled, "survey_bot", "TBM ring 42 join", promo_id, err));
  REQUIRE(!promo_id.empty());

  std::optional<EffectiveWindow> ext_pre;
  std::optional<EffectiveWindow> ext_post;
  REQUIRE(store->Resolve(
      "station.extrinsics", kConditionSetLatestReconciled, true, emitted_utcs[45], ext_pre, err));
  REQUIRE(store->Resolve(
      "station.extrinsics", kConditionSetLatestReconciled, true, emitted_utcs[75], ext_post, err));
  REQUIRE(ext_pre.has_value());
  REQUIRE(ext_post.has_value());
  REQUIRE(ext_pre->payload_sha256 != ext_post->payload_sha256);
  REQUIRE(ext_pre->raw_valid_to_ns.has_value());
  REQUIRE(ext_post->raw_valid_to_ns.has_value());
  REQUIRE(ext_pre->to_ns == emitted_utcs[60]);
  REQUIRE(ext_post->from_ns == emitted_utcs[60]);
  REQUIRE(ext_post->to_ns == t_b);

  // R22-P1-1 regression: synthesized `station.extrinsics` must carry canonical schema_id
  // `"station.extrinsics.v1"`, validate via codec + envelope schema, and roundtrip through
  // `FormatCondToml` -> `ParseCondToml` and `ConditionsEditor::Checkout` -> `PlanPatch`.
  {
    RegisterBuiltinConditionTypes();
    const auto ext_codec = ConditionTypeRegistry::Instance().FindCodec(StationExtrinsics::kTypeId);
    REQUIRE(ext_codec != nullptr);

    for (const auto& ew : {*ext_pre, *ext_post}) {
      StoredPayloadInfo pinfo{};
      REQUIRE(store->GetPayloadInfo(ew.payload_sha256, pinfo, err));
      REQUIRE(pinfo.schema_id == "station.extrinsics.v1");

      ConditionDocument ext_doc;
      REQUIRE(store->LoadDocument(ew.payload_sha256, ew.calibration_json, ext_doc, err));
      REQUIRE(ext_doc.schema_id() == "station.extrinsics.v1");
      REQUIRE(ext_codec->Validate(ext_doc, err));
      REQUIRE(ValidateDocumentAgainstEmbeddedSchema(ext_doc, err));

      std::string ext_toml;
      REQUIRE(FormatCondToml(ext_doc, ext_toml, err));
      ConditionDocument reparsed_doc;
      REQUIRE(ParseCondToml(ext_toml, reparsed_doc, err));
      REQUIRE(reparsed_doc.schema_id() == "station.extrinsics.v1");
      REQUIRE(ext_codec->Validate(reparsed_doc, err));
    }

    const std::filesystem::path co_dir = tmp.dir / "r22_ext_checkout";
    REQUIRE(ConditionsEditor::Checkout(
        *store, kConditionSetLatestReconciled, emitted_utcs[45], co_dir.string(), err));
    const std::filesystem::path co_ext_path =
        co_dir / "payloads" / "station.extrinsics.cond.toml";
    REQUIRE(std::filesystem::exists(co_ext_path));
    ConditionDocument co_doc;
    REQUIRE(ParseConditionFile(co_ext_path.string(), co_doc, err));
    REQUIRE(co_doc.schema_id() == "station.extrinsics.v1");
    REQUIRE(ext_codec->Validate(co_doc, err));

    auto to_rfc3339_z = [](std::int64_t utc_ns) -> std::string {
      const std::time_t sec = static_cast<std::time_t>(utc_ns / 1000000000LL);
      std::tm tm_utc{};
      ::gmtime_r(&sec, &tm_utc);
      char buf[64]{};
      std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm_utc.tm_year + 1900,
                    tm_utc.tm_mon + 1, tm_utc.tm_mday, tm_utc.tm_hour, tm_utc.tm_min,
                    tm_utc.tm_sec);
      return std::string(buf);
    };

    const std::string patch_toml =
        "[patch]\n"
        "station_id = \"st_rtc\"\n"
        "author = \"r22_tester\"\n"
        "reason = \"R22 schema check\"\n\n"
        "[[edits]]\n"
        "op = \"put_window\"\n"
        "condition_type = \"station.extrinsics\"\n"
        "timeline = \"reconciled\"\n"
        "valid_from = \"" +
        to_rfc3339_z(emitted_utcs[45]) + "\"\nvalid_to = \"" +
        to_rfc3339_z(emitted_utcs[60]) +
        "\"\npayload_path = \"payloads/station.extrinsics.cond.toml\"\n";
    ConditionsPatchSpec patch_spec;
    REQUIRE(ParseConditionsPatchToml(patch_toml, patch_spec, err));
    PatchPlanReport plan_rep{};
    REQUIRE(ConditionsEditor::PlanPatch(
        *store, patch_spec, co_dir.string(), plan_rep, err, false));
    REQUIRE(plan_rep.valid);
  }

  // Also verify ExportZstdBundle -> OpenInMemoryFromZstd & AttachAndMergeBundleZstd.
  BundleMetaRecord bmeta{};
  bmeta.bundle_seq = 7U;
  bmeta.target_station_id = "st_rtc";
  bmeta.activation_policy = "hot_immediate";
  bmeta.created_utc_ns = t_2026 + 8000LL * kSecNs;
  std::vector<std::uint8_t> zst;
  REQUIRE(store->ExportZstdBundle(zst, err, bmeta));

  std::unique_ptr<SqliteConditionsStoreV3> mem_ro;
  REQUIRE(SqliteConditionsStoreV3::OpenInMemoryFromZstd(
      std::string_view(reinterpret_cast<const char*>(zst.data()), zst.size()), mem_ro, err));
  StationMetaRecord mem_meta{};
  REQUIRE(mem_ro->ReadStationMeta(mem_meta, err));
  REQUIRE(mem_meta.deployment_tier == "portable_bundle");
  std::optional<BundleMetaRecord> mem_bmeta;
  REQUIRE(mem_ro->ReadBundleMeta(mem_bmeta, err));
  REQUIRE(mem_bmeta.has_value());
  REQUIRE(mem_bmeta->bundle_seq == 7U);

  // Reject oversized/corrupt zstd frames safely.
  std::unique_ptr<SqliteConditionsStoreV3> bad_mem;
  REQUIRE(!SqliteConditionsStoreV3::OpenInMemoryFromZstd("not-zstd", bad_mem, err));
}

TEST_CASE("CS-05 & CS-08: OpenReadOnly on chmod 0555 WAL DB without -shm & arrow_table<=>arrow.zst DDL/bundle check",
          "[conditions][v3][fault][cs_audit]") {
  namespace fs = std::filesystem;
  TempDirGuard tmp("muon_v3_cs05_cs08");
  std::string err;

  // CS-05: Checkpointed WAL DB inside a chmod 0555 directory with no -shm/-wal opens cleanly!
  {
    const fs::path ro_dir = tmp.dir / "ro_dir";
    fs::create_directories(ro_dir);
    const std::string db_p = (ro_dir / "wal_readonly.cond.db").string();
    StationMetaRecord meta{};
    meta.station_id = "st_cs05";
    meta.db_instance_uuid = "cs05-uuid-00000001";
    meta.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_p, meta, w, err));
    RegisterCoreTypes(*w);
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(w->AppendStreamWindow(
        "gas.operating_state", MakeGasDoc(21.5), 1000LL, 0U, 1000LL, ClockQuality::kSyncedNtp, 1U,
        sha, oseq, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();
    std::error_code ec;
    fs::remove(db_p + "-shm", ec);
    fs::remove(db_p + "-wal", ec);

    REQUIRE(::chmod(ro_dir.c_str(), 0555) == 0);
    std::unique_ptr<SqliteConditionsStoreV3> ro;
    const bool opened = SqliteConditionsStoreV3::OpenReadOnly(db_p, ro, err, /*immutable=*/false);
    // Restore permissions before ASSERT so TempDirGuard cleans up cleanly even on failure.
    ::chmod(ro_dir.c_str(), 0755);
    INFO("CS-05 OpenReadOnly err=" << err);
    REQUIRE(opened);
    REQUIRE(ro != nullptr);
    std::optional<EffectiveWindow> ew;
    REQUIRE(ro->Resolve("gas.operating_state", kConditionSetLiveOnline, true, 1500LL, ew, err));
    REQUIRE(ew.has_value());
  }

  // CS-08: Enforce arrow_table <=> arrow.zst and json_tree <=> json|json.zst in DDL & AttachAndMergeBundle.
  {
    const std::string db_p = (tmp.dir / "cs08_main.cond.db").string();
    const std::string bdl_p = (tmp.dir / "cs08_bad_bundle.cond.db").string();
    StationMetaRecord meta{};
    meta.station_id = "st_cs08";
    meta.db_instance_uuid = "cs08-uuid-00000001";
    meta.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_p, meta, w, err));

    ConditionTypeTraits arrow_tr{};
    arrow_tr.condition_type = "planar.pedestal";
    arrow_tr.schema_version = "v1";
    arrow_tr.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
    arrow_tr.repr_kind = ConditionReprKind::kArrowTable;
    REQUIRE(w->EnsureTypeRegistered(arrow_tr, "{}", 1000, err));

    ConditionTypeTraits json_tr{};
    json_tr.condition_type = "gas.operating_state";
    json_tr.schema_version = "v1";
    json_tr.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    json_tr.repr_kind = ConditionReprKind::kJsonTree;
    REQUIRE(w->EnsureTypeRegistered(json_tr, "{}", 1000, err));
    w->Close();

    // Direct SQLite INSERT violating arrow_table <=> arrow.zst must abort at DDL trigger!
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2(db_p.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char* zerr = nullptr;
    const int rc1 = sqlite3_exec(
        raw,
        "INSERT INTO cond_payloads VALUES ("
        "'0000000000000000000000000000000000000000000000000000000000000001',"
        "'planar.pedestal','json.zst','v1','CALIBRATED',2,2,'{}',1000,X'7B7D');",
        nullptr, nullptr, &zerr);
    if (zerr) sqlite3_free(zerr);
    REQUIRE(rc1 != SQLITE_OK);

    const int rc2 = sqlite3_exec(
        raw,
        "INSERT INTO cond_payloads VALUES ("
        "'0000000000000000000000000000000000000000000000000000000000000002',"
        "'gas.operating_state','arrow.zst','v1','CALIBRATED',2,2,'{}',1000,X'7B7D');",
        nullptr, nullptr, &zerr);
    if (zerr) sqlite3_free(zerr);
    REQUIRE(rc2 != SQLITE_OK);
    sqlite3_close(raw);

    // AttachAndMergeBundle must ALSO reject a bundle DB whose cond_payloads violate format!
    StationMetaRecord bmeta = meta;
    bmeta.db_instance_uuid = "cs08-bad-bdl-0000001";
    std::unique_ptr<SqliteConditionsStoreV3> bw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(bdl_p, bmeta, bw, err));
    REQUIRE(bw->EnsureTypeRegistered(arrow_tr, "{}", 1000, err));
    bw->Close();
    sqlite3* braw = nullptr;
    REQUIRE(sqlite3_open_v2(bdl_p.c_str(), &braw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_exec(braw, "DROP TRIGGER IF EXISTS trg_cond_payloads_format_check_insert;",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_exec(
                braw,
                "INSERT INTO cond_payloads VALUES ("
                "'0000000000000000000000000000000000000000000000000000000000000003',"
                "'planar.pedestal','json.zst','v1','CALIBRATED',2,2,'{}',1000,X'7B7D');",
                nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(braw);

    REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_p, w, err));
    REQUIRE_FALSE(w->AttachAndMergeBundle(bdl_p, err));
  }
}

TEST_CASE("Round 7 P1-1: AttachAndMergeBundle rejects corrupt arrow.zst bytes and forged sha256",
          "[v3][sqlite][bundle_preflight][s4_round7]") {
  TempDirGuard tmp("v3_bundle_preflight_r7");
  const std::string db_p = (tmp.dir / "main.db").string();
  const std::string bdl_p = (tmp.dir / "corrupt_bdl.db").string();
  std::string err;

  StationMetaRecord meta{};
  meta.station_id = "r7-bdl";
  meta.db_instance_uuid = "r7-bdl-main-uuid-0001";
  std::unique_ptr<SqliteConditionsStoreV3> w;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_p, meta, w, err));
  ConditionTypeTraits arrow_tr{};
  arrow_tr.condition_type = "planar.pedestal";
  arrow_tr.repr_kind = ConditionReprKind::kArrowTable;
  REQUIRE(w->EnsureTypeRegistered(arrow_tr, "{}", 1000, err));
  w->Close();

  StationMetaRecord bmeta = meta;
  bmeta.db_instance_uuid = "r7-bdl-bad-uuid-00002";
  std::unique_ptr<SqliteConditionsStoreV3> bw;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(bdl_p, bmeta, bw, err));
  REQUIRE(bw->EnsureTypeRegistered(arrow_tr, "{}", 1000, err));
  bw->Close();

  // Valid format ('arrow.zst') and matching stored_byte_size (8), but garbage blob + forged sha256.
  sqlite3* braw = nullptr;
  REQUIRE(sqlite3_open_v2(bdl_p.c_str(), &braw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const char* kForgedSha = "deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
  const std::string ins_sql = std::string(
      "INSERT INTO cond_payloads VALUES ('") +
      kForgedSha +
      "','planar.pedestal','arrow.zst','v1','CALIBRATED',8,8,'{}',1000,X'DEADBEEFCAFEBABE');";
  REQUIRE(sqlite3_exec(braw, ins_sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(braw);

  REQUIRE(SqliteConditionsStoreV3::OpenWriter(db_p, w, err));
  REQUIRE_FALSE(w->AttachAndMergeBundle(bdl_p, err));

  StoredPayloadInfo pinfo{};
  REQUIRE_FALSE(w->GetPayloadInfo(kForgedSha, pinfo, err));
}

TEST_CASE("Round 12 P1-1: AttachAndMergeBundle rejects cross-station, anti-rollback, expired, and SHA-mismatched bundles",
          "[v3][sqlite][bundle_preflight][s4_round12]") {
  TempDirGuard tmp("v3_bundle_preflight_r12");
  const std::string db_p = (tmp.dir / "main.db").string();
  std::string err;

  RegisterBuiltinConditionTypes();
  const auto cmap_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarChannelMap::kTypeId);
  const auto geom_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarGeometry::kTypeId);
  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(cmap_codec != nullptr);
  REQUIRE(geom_codec != nullptr);
  REQUIRE(gas_codec != nullptr);

  ConditionMeta cm{};
  cm.author = "r12";
  cm.created_utc = "2026-12-23T00:00:00Z";
  cm.detector_model = "shentie";
  cm.pedigree = "CALIBRATED";

  auto make_cmap = [&](std::int32_t chip_base) {
    PlanarChannelMap m{};
    m.adm_count = 1U;
    m.chips_per_adm_list = {1U};
    m.adc_fc_per_lsb = {0.05};
    PlanarChannelMapEntry e{};
    e.adm = 0;
    e.chip = static_cast<std::uint8_t>(chip_base);
    e.ch = 0;
    e.connected = true;
    e.chamber = 0;
    e.view = "X";
    e.channel_idx = 0;
    m.entries.push_back(e);
    ConditionDocument d;
    REQUIRE(cmap_codec->Decompile(&m, cm, d, err));
    return d;
  };
  auto make_geom = [&](double pitch) {
    PlanarGeometry g{};
    PlanarChamberGeom ch{};
    ch.chamber_id = 0;
    ch.z_center_mm = 0.0;
    ch.drift_gap_mm = 5.0;
    ch.apertures.readout = {-100.0, 100.0, -100.0, 100.0};
    ch.apertures.fiducial = {-95.0, 95.0, -95.0, 95.0};
    ch.apertures.calib_core = {-90.0, 90.0, -90.0, 90.0};
    PlanarViewGeom v{};
    v.view_id = "X";
    v.kind = "strip";
    v.z_offset_mm = 0.0;
    v.n_channels = 128;
    v.pitch_mm = pitch;
    v.offset_mm = -100.0;
    ch.views.push_back(v);
    g.chambers.push_back(ch);
    ConditionDocument d;
    REQUIRE(geom_codec->Decompile(&g, cm, d, err));
    return d;
  };
  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, cm, d, err));
    return d;
  };

  StationMetaRecord st1_meta{};
  st1_meta.station_id = "ST-1";
  st1_meta.db_instance_uuid = "st1-main-uuid-00000001";
  std::unique_ptr<SqliteConditionsStoreV3> w;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_p, st1_meta, w, err));
  for (const auto& c : {cmap_codec, geom_codec, gas_codec}) {
    REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 1000, err));
    REQUIRE(w->EnsureTimeline(
        {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 1000},
        err));
  }
  std::string main_cmap_sha, main_geom_sha;
  REQUIRE(w->PutPayload(make_cmap(0), PayloadFormat::kArrowZst, 1000, main_cmap_sha, err));
  REQUIRE(w->PutPayload(make_geom(1.6), PayloadFormat::kJsonZst, 1000, main_geom_sha, err));
  std::uint64_t oseq = 0, lseq = 0;
  REQUIRE(w->InsertWindow(
      {PlanarChannelMap::kTypeId, kTimelineOnline, 1000, std::nullopt, true, false, 1U,
       main_cmap_sha, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 1000, "",
       "", "r12", "{}"},
      oseq, lseq, err));
  REQUIRE(w->InsertWindow(
      {PlanarGeometry::kTypeId, kTimelineOnline, 1000, std::nullopt, true, false, 1U,
       main_geom_sha, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 1000, "",
       "", "r12", "{}"},
      oseq, lseq, err));

  // Bump main's last_applied_bundle_seq to 5 via a valid seq=5 bundle for ST-1.
  const std::string seed5_zst = (tmp.dir / "seed5.cond.db.zst").string();
  {
    const std::string bdb = (tmp.dir / "seed5_src.db").string();
    StationMetaRecord bm_st = st1_meta;
    bm_st.db_instance_uuid = "st1-seed5-uuid-0000002";
    std::unique_ptr<SqliteConditionsStoreV3> bw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(bdb, bm_st, bw, err));
    REQUIRE(bw->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 1000, err));
    REQUIRE(bw->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 1000},
        err));
    std::string gsha;
    REQUIRE(bw->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 2000, gsha, err));
    REQUIRE(bw->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 2000, std::nullopt, false, false, 1U,
         gsha, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 2000, "", "",
         "r12", "{}"},
        oseq, lseq, err));
    BundleMetaRecord bm{};
    bm.bundle_seq = 5U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    bm.created_utc_ns = 2000;
    REQUIRE(bw->ExportZstdBundleToFile(seed5_zst, err, bm));
    bw->Close();
  }
  {
    std::ifstream ifs(seed5_zst, std::ios::binary);
    const std::string zbytes((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
    REQUIRE(w->AttachAndMergeBundleZstd(zbytes, err));
  }
  StationMetaRecord after5{};
  REQUIRE(w->ReadStationMeta(after5, err));
  REQUIRE(after5.last_applied_bundle_seq == 5U);

  auto make_bundle_file = [&](const std::string& name,
                              const std::string& src_station_id,
                              const std::string& uuid,
                              double gas_temp,
                              const std::optional<BundleMetaRecord>& bmeta_opt) {
    const std::string p = (tmp.dir / name).string();
    StationMetaRecord sm{};
    sm.station_id = src_station_id;
    sm.db_instance_uuid = uuid;
    std::unique_ptr<SqliteConditionsStoreV3> bw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(p, sm, bw, err));
    REQUIRE(bw->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 1000, err));
    REQUIRE(bw->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 1000},
        err));
    std::string gsha;
    REQUIRE(bw->PutPayload(make_gas(gas_temp), PayloadFormat::kJsonZst, 3000, gsha, err));
    std::uint64_t bo = 0, bl = 0;
    REQUIRE(bw->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 3000, std::nullopt, false, false, 1U,
         gsha, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 3000, "", "",
         "r12", "{}"},
        bo, bl, err));
    bw->Close();
    if (bmeta_opt.has_value()) {
      sqlite3* raw = nullptr;
      REQUIRE(sqlite3_open_v2(p.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
      sqlite3_stmt* ins = nullptr;
      REQUIRE(sqlite3_prepare_v2(
                  raw,
                  "INSERT INTO cond_bundle_meta (singleton_id, bundle_seq, target_station_id, "
                  "expected_channel_map_sha256, expected_geometry_sha256, activation_policy, "
                  "created_utc_ns, expires_utc_ns, key_id, signature_envelope) "
                  "VALUES (1, ?1, ?2, ?3, ?4, ?5, ?6, ?7, '', '');",
                  -1, &ins, nullptr) == SQLITE_OK);
      sqlite3_bind_int64(ins, 1, static_cast<sqlite3_int64>(bmeta_opt->bundle_seq));
      sqlite3_bind_text(ins, 2, bmeta_opt->target_station_id.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins, 3, bmeta_opt->expected_channel_map_sha256.c_str(), -1,
                        SQLITE_TRANSIENT);
      sqlite3_bind_text(ins, 4, bmeta_opt->expected_geometry_sha256.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(ins, 5, bmeta_opt->activation_policy.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(ins, 6, 3000);
      if (bmeta_opt->expires_utc_ns.has_value()) {
        sqlite3_bind_int64(ins, 7, static_cast<sqlite3_int64>(*bmeta_opt->expires_utc_ns));
      } else {
        sqlite3_bind_null(ins, 7);
      }
      REQUIRE(sqlite3_step(ins) == SQLITE_DONE);
      sqlite3_finalize(ins);
      sqlite3_close(raw);
    }
    return p;
  };

  // (a) Cross-station ST-OTHER without cond_bundle_meta -> MUST reject!
  const std::string bad_no_bmeta =
      make_bundle_file("bad_no_bmeta.db", "ST-OTHER", "stother-uuid-00000001", 81.0, std::nullopt);
  REQUIRE_FALSE(w->AttachAndMergeBundle(bad_no_bmeta, err));

  // (b) Cross-station target_station_id = ST-OTHER with cond_bundle_meta (seq=6) -> MUST reject!
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 6U;
    bm.target_station_id = "ST-OTHER";
    bm.activation_policy = "auto";
    const std::string p =
        make_bundle_file("bad_target.db", "ST-OTHER", "stother-uuid-00000002", 82.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p, err));
  }

  // (c) Anti-rollback bundle_seq = 5 <= last_applied_bundle_seq = 5 -> MUST reject!
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 5U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    const std::string p =
        make_bundle_file("bad_seq5.db", "ST-1", "st1-badseq-uuid-000003", 83.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p, err));
  }

  // (d) Expired expires_utc_ns = 1000 (< now) -> MUST reject!
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 6U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    bm.expires_utc_ns = 1000LL;
    const std::string p =
        make_bundle_file("bad_expired.db", "ST-1", "st1-exp-uuid-00000004", 84.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p, err));
  }

  // (e) Mismatched expected_channel_map_sha256 / expected_geometry_sha256 -> MUST reject!
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 6U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    bm.expected_channel_map_sha256 =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string p1 =
        make_bundle_file("bad_ch_sha.db", "ST-1", "st1-chsha-uuid-000005", 85.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p1, err));

    bm.expected_channel_map_sha256 = main_cmap_sha;
    bm.expected_geometry_sha256 =
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const std::string p2 =
        make_bundle_file("bad_geo_sha.db", "ST-1", "st1-geosha-uuid-000006", 86.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p2, err));
  }

  // (f) Valid seq=6 bundle matching ST-1, matching SHAs, non-expired -> MUST succeed!
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 6U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    bm.expected_channel_map_sha256 = main_cmap_sha;
    bm.expected_geometry_sha256 = main_geom_sha;
    bm.expires_utc_ns = 4000000000000000000LL;
    const std::string p_ok =
        make_bundle_file("ok_seq6.db", "ST-1", "st1-ok-uuid-000000007", 25.0, bm);
    INFO("valid AttachAndMergeBundle err=" << err);
    REQUIRE(w->AttachAndMergeBundle(p_ok, err));
    StationMetaRecord after6{};
    REQUIRE(w->ReadStationMeta(after6, err));
    REQUIRE(after6.last_applied_bundle_seq == 6U);
  }

  // (g) Explicit ignore_anti_rollback=true allows force_downgrade / LKG rollback bundle_seq <= 6
  {
    BundleMetaRecord bm{};
    bm.bundle_seq = 5U;
    bm.target_station_id = "ST-1";
    bm.activation_policy = "auto";
    const std::string p_rb =
        make_bundle_file("ok_rb_seq5.db", "ST-1", "st1-rb-uuid-00000008", 24.0, bm);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p_rb, err, false));
    INFO("ignore_anti_rollback=true err=" << err);
    REQUIRE(w->AttachAndMergeBundle(p_rb, err, true));
  }

  // (h) Round 13 P1-1: bundle_seq == 0 and missing cond_bundle_meta MUST both be rejected
  //     against last_applied_bundle_seq > 0 when ignore_anti_rollback == false,
  //     while ignore_anti_rollback == true still permits explicit recovery/merge.
  {
    BundleMetaRecord bm0{};
    bm0.bundle_seq = 0U;
    bm0.target_station_id = "ST-1";
    bm0.activation_policy = "auto";
    const std::string p_seq0 =
        make_bundle_file("bad_seq0.db", "ST-1", "st1-seq0-uuid-000009", 26.0, bm0);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p_seq0, err, false));

    const std::string p_nobmeta_st1 =
        make_bundle_file("bad_nobmeta_st1.db", "ST-1", "st1-nobm-uuid-000010", 27.0, std::nullopt);
    REQUIRE_FALSE(w->AttachAndMergeBundle(p_nobmeta_st1, err, false));

    INFO("ignore_anti_rollback=true on seq=0 err=" << err);
    REQUIRE(w->AttachAndMergeBundle(p_seq0, err, true));
    INFO("ignore_anti_rollback=true on missing bundle_meta err=" << err);
    REQUIRE(w->AttachAndMergeBundle(p_nobmeta_st1, err, true));
  }

  // (i) Round 15 P1-3: Non-empty expected_channel_map_sha256 / expected_geometry_sha256 MUST
  //     reject an unseeded main DB that lacks planar.channel_map / planar.geometry.
  {
    const std::string unseeded_db = (tmp.dir / "unseeded_main.db").string();
    StationMetaRecord um{};
    um.station_id = "ST-1";
    um.db_instance_uuid = "st1-unseeded-uuid-0001";
    um.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> uw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(unseeded_db, um, uw, err));
    REQUIRE(uw->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));

    BundleMetaRecord bm_ch{};
    bm_ch.bundle_seq = 1U;
    bm_ch.target_station_id = "ST-1";
    bm_ch.activation_policy = "auto";
    bm_ch.expected_channel_map_sha256 =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string p_un_ch =
        make_bundle_file("unseeded_exp_ch.db", "ST-1", "st1-un-ch-uuid-0001", 28.0, bm_ch);
    REQUIRE_FALSE(uw->AttachAndMergeBundle(p_un_ch, err));

    BundleMetaRecord bm_geo{};
    bm_geo.bundle_seq = 1U;
    bm_geo.target_station_id = "ST-1";
    bm_geo.activation_policy = "auto";
    bm_geo.expected_geometry_sha256 =
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const std::string p_un_geo =
        make_bundle_file("unseeded_exp_geo.db", "ST-1", "st1-un-geo-uuid-0001", 29.0, bm_geo);
    REQUIRE_FALSE(uw->AttachAndMergeBundle(p_un_geo, err));
  }

  // (j) Gate 2 P1-3: Fresh store (last_applied_bundle_seq == 0) MUST reject bundle_seq == 0 and
  //     missing cond_bundle_meta when ignore_anti_rollback == false, while bundle_seq == 1
  //     succeeds and ignore_anti_rollback == true succeeds.
  {
    const std::string fresh_db = (tmp.dir / "fresh_main.db").string();
    StationMetaRecord fm{};
    fm.station_id = "ST-1";
    fm.db_instance_uuid = "st1-fresh-uuid-000001";
    fm.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> fw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(fresh_db, fm, fw, err));
    StationMetaRecord check_fm{};
    REQUIRE(fw->ReadStationMeta(check_fm, err));
    REQUIRE(check_fm.last_applied_bundle_seq == 0U);

    BundleMetaRecord bm0{};
    bm0.bundle_seq = 0U;
    bm0.target_station_id = "ST-1";
    bm0.activation_policy = "auto";
    const std::string p_fresh_seq0 =
        make_bundle_file("fresh_bad_seq0.db", "ST-1", "st1-fseq0-uuid-00001", 30.0, bm0);
    REQUIRE_FALSE(fw->AttachAndMergeBundle(p_fresh_seq0, err, false));

    const std::string p_fresh_nobm = make_bundle_file(
        "fresh_bad_nobm.db", "ST-1", "st1-fnobm-uuid-00001", 31.0, std::nullopt);
    REQUIRE_FALSE(fw->AttachAndMergeBundle(p_fresh_nobm, err, false));

    BundleMetaRecord bm1{};
    bm1.bundle_seq = 1U;
    bm1.target_station_id = "ST-1";
    bm1.activation_policy = "auto";
    const std::string p_fresh_seq1 =
        make_bundle_file("fresh_ok_seq1.db", "ST-1", "st1-fseq1-uuid-00001", 32.0, bm1);
    INFO("fresh AttachAndMergeBundle seq=1 err=" << err);
    REQUIRE(fw->AttachAndMergeBundle(p_fresh_seq1, err, false));
    REQUIRE(fw->ReadStationMeta(check_fm, err));
    REQUIRE(check_fm.last_applied_bundle_seq == 1U);

    const std::string fresh_ign_db = (tmp.dir / "fresh_ign_main.db").string();
    StationMetaRecord fim = fm;
    fim.db_instance_uuid = "st1-fresh-ign-uuid-001";
    std::unique_ptr<SqliteConditionsStoreV3> fiw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(fresh_ign_db, fim, fiw, err));
    INFO("fresh ignore_anti_rollback=true seq=0 err=" << err);
    REQUIRE(fiw->AttachAndMergeBundle(p_fresh_seq0, err, true));
    INFO("fresh ignore_anti_rollback=true missing bundle_meta err=" << err);
    REQUIRE(fiw->AttachAndMergeBundle(p_fresh_nobm, err, true));
  }
}

TEST_CASE("R25-P1-1: LATEST_RECONCILED resolves cond_set_members in overlays and base DBs",
          "[conditions][v3][r25]") {
  RegisterBuiltinConditionTypes();
  TempDirGuard tmp("muon_v3_r25_latest_rec");
  std::string err;

  const std::string pkg_150 =
      (std::filesystem::path(MUON_CORE_CONFIGS_DIR) / "conditions" / "150only").string();
  const std::string base_db = (tmp.dir / "base_150.cond.db").string();
  const std::string ovl_db = (tmp.dir / "ovl_gas.cond.db").string();
  const std::string gas_toml_path = (tmp.dir / "ovl_gas.cond.toml").string();

  REQUIRE(ConditionsEditor::InitStore(base_db, pkg_150, "st-r25", "r25-test", err));

  ConditionMeta gm25{};
  gm25.author = "r25-test";
  gm25.created_utc = "2026-12-24T00:00:00Z";
  gm25.detector_model = "150only";
  gm25.pedigree = "CALIBRATED";
  gm25.label = "ovl-gas-37.5";
  ConditionDocument ovl_gas_doc;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      "gas.operating_state", "gas.operating_state.v1", gm25, std::nullopt,
      R"({"box_temp_c":37.5,"box_humidity_rh":30.0,"ambient_baro_kpa":101.325,"box_gauge_kpa":0.05,"gas_mode":"continuous","effective_flow_in_sccm":50.0,"effective_flow_out_sccm":49.5,"gas_protection_state":"normal","chamber_mesh_hv_v":[880.0,880.0,880.0],"chamber_mesh_current_na":[120.0,115.0,110.0],"drift_hv_v":1500.0,"hv_state":"on"})",
      ovl_gas_doc, err));
  std::string ovl_gas_toml;
  REQUIRE(FormatCondToml(ovl_gas_doc, ovl_gas_toml, err));
  {
    std::ofstream ofs(gas_toml_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs << ovl_gas_toml;
    REQUIRE(ofs.good());
  }
  std::string ovl_gas_sha;
  REQUIRE(ComputeParamsCanonicalSha256(ovl_gas_doc, ovl_gas_sha, err));

  const std::string patch_toml = R"toml(
[patch]
station_id = "st-r25"
author = "r25-test"
reason = "Route gas.operating_state in LATEST_RECONCILED to ovl_gas"

[[timelines]]
name = "ovl_gas"
condition_type = "gas.operating_state"
parent_timeline = "online"

[[edits]]
op = "put_window"
condition_type = "gas.operating_state"
timeline = "ovl_gas"
valid_from = "2026-01-01T00:00:00Z"
valid_to = "2026-12-31T00:00:00Z"
payload_path = "ovl_gas.cond.toml"
epoch_id = 1

[condition_set]
name = "LATEST_RECONCILED"
base_set = "LATEST_RECONCILED"
description = "Overlay routing gas.operating_state to ovl_gas"

[condition_set.members]
"gas.operating_state" = "ovl_gas"
)toml";

  ConditionsPatchSpec patch_spec;
  REQUIRE(ParseConditionsPatchToml(patch_toml, patch_spec, err));

  std::unique_ptr<SqliteConditionsStoreV3> base_ro_uptr;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_ro_uptr, err));
  std::shared_ptr<const IConditionsStore> base_ro(std::move(base_ro_uptr));
  REQUIRE(ConditionsEditor::ApplyOverlay(
      *base_ro, patch_spec, tmp.dir.string(), ovl_db, err, false));

  const std::int64_t query_ns = 1780000000000000000LL;  // ~2026-05-28 UTC

  // 1. Direct overlay store Resolve & ResolveBracketed honor cond_set_members["LATEST_RECONCILED"].
  std::unique_ptr<SqliteConditionsStoreV3> ovl_ro;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl_db, ovl_ro, err));
  std::optional<EffectiveWindow> direct_win;
  REQUIRE(ovl_ro->Resolve(
      "gas.operating_state", kConditionSetLatestReconciled, true, query_ns, direct_win, err));
  REQUIRE(direct_win.has_value());
  REQUIRE(direct_win->timeline == "ovl_gas");
  REQUIRE(direct_win->payload_sha256 == ovl_gas_sha);

  std::optional<BracketedWindows> direct_bw;
  REQUIRE(ovl_ro->ResolveBracketed(
      "gas.operating_state", kConditionSetLatestReconciled, true, query_ns, 3600LL * 1000000000LL,
      direct_bw, err));
  REQUIRE(direct_bw.has_value());
  REQUIRE(direct_bw->before.timeline == "ovl_gas");
  REQUIRE(direct_bw->before.payload_sha256 == ovl_gas_sha);

  std::optional<EffectiveWindow> non_member_ovl;
  REQUIRE(ovl_ro->Resolve(
      "planar.geometry", kConditionSetLatestReconciled, true, query_ns, non_member_ovl, err));
  REQUIRE(!non_member_ovl.has_value());

  // 2. ConditionsProvider::Open + AcquireSlice + ExplainAt + QuerySwimlanes all agree.
  ConditionsBindingConfig bind{};
  bind.db_path = base_db;
  bind.candidate_overlay_paths = {ovl_db};
  bind.spec.defaults.condition_set = kConditionSetLatestReconciled;

  std::unique_ptr<ConditionsProvider> prov;
  REQUIRE(ConditionsProvider::Open(bind, prov, err));
  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(query_ns, slice, err));
  REQUIRE(!slice->receipt.reproducible_grade);
  const auto gas_slot = prov->ResolveSlot("gas.operating_state");
  const auto gas_ptr = slice->Get<GasOperatingState>(gas_slot);
  REQUIRE(gas_ptr != nullptr);
  REQUIRE(std::abs(gas_ptr->box_temp_c - 37.5) < 1e-6);

  bool saw_gas_ovl = false;
  bool saw_geom_base = false;
  for (const auto& re : slice->receipt.entries) {
    if (re.condition_type == "gas.operating_state") {
      REQUIRE(re.authority_status == AuthorityStatus::kCandidateOverlay);
      REQUIRE(!re.payload_sha256s.empty());
      REQUIRE(re.payload_sha256s[0] == ovl_gas_sha);
      saw_gas_ovl = true;
    }
    if (re.condition_type == "planar.geometry") {
      REQUIRE(re.authority_status == AuthorityStatus::kAuthoritativeStore);
      saw_geom_base = true;
    }
  }
  REQUIRE(saw_gas_ovl);
  REQUIRE(saw_geom_base);

  const ConditionsInspector insp(base_ro);
  ConditionsReceipt exp_rec{};
  std::shared_ptr<const IConditionsStore> ovl_sp(std::move(ovl_ro));
  REQUIRE(insp.ExplainAt(bind, query_ns, exp_rec, err));
  bool exp_saw_gas = false;
  for (const auto& re : exp_rec.entries) {
    if (re.condition_type == "gas.operating_state") {
      REQUIRE(re.authority_status == AuthorityStatus::kCandidateOverlay);
      REQUIRE(!re.payload_sha256s.empty());
      REQUIRE(re.payload_sha256s[0] == ovl_gas_sha);
      exp_saw_gas = true;
    }
  }
  REQUIRE(exp_saw_gas);
}
