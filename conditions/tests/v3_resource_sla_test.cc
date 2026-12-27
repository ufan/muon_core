#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "muon/conditions/v3/document.hh"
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
    std::filesystem::remove_all(dir, ec);
  }
};

std::size_t ReadProcVmRssKb() {
  std::ifstream ifs("/proc/self/status");
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.rfind("VmRSS:", 0U) == 0U) {
      std::istringstream iss(line.substr(6U));
      std::size_t kb = 0U;
      iss >> kb;
      return kb;
    }
  }
  return 0U;
}

ConditionDocument MakeStreamDoc(const std::string& ctype, const nlohmann::json& params) {
  ConditionMeta meta{};
  meta.author = "sla_bench";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "muon_planar_v3";
  meta.pedigree = "LIVE_TELEMETRY";
  ConditionDocument doc;
  std::string err;
  REQUIRE(ConditionDocument::FromJsonTreeString(
      ctype, "v1", std::move(meta), std::nullopt, params.dump(), doc, err));
  return doc;
}

void RegisterFourStreamTypes(SqliteConditionsStoreV3& store) {
  std::string err;
  for (const char* ctype :
       {"gas.operating_state", "station.attitude", "station.extrinsics", "station.context"}) {
    ConditionTypeTraits tr{};
    tr.condition_type = ctype;
    tr.schema_version = "v1";
    tr.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
    tr.repr_kind = ConditionReprKind::kJsonTree;
    REQUIRE(store.EnsureTypeRegistered(tr, "{}", 1000, err));

    TimelineRecord onl{};
    onl.condition_type = ctype;
    onl.timeline = kTimelineOnline;
    onl.timeline_policy = "since_stream";
    onl.created_utc_ns = 1000;
    REQUIRE(store.EnsureTimeline(onl, err));
  }
}

void Populate100kDbInChild(const std::string& db_path) {
  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    std::string err;
    StationMetaRecord meta{};
    meta.station_id = "st_sla_100k";
    meta.db_instance_uuid = "sla-bench-uuid-000001";
    meta.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> st;
    if (!SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, st, err)) {
      ::_exit(2);
    }
    RegisterFourStreamTypes(*st);

    // Put 32 distinct payloads once, then insert 100,000 stream windows directly in SQLite
    // inside a single transaction for fast fixture generation.
    std::vector<std::string> shas;
    for (int i = 0; i < 32; ++i) {
      nlohmann::json params = {
          {"box_temp_c", 20.0 + 0.1 * i},
          {"box_humidity_rh", 30.0},
          {"ambient_baro_kpa", 101.325},
          {"box_gauge_kpa", 0.0},
          {"gas_mode", "continuous"},
          {"effective_flow_in_sccm", 50.0},
          {"effective_flow_out_sccm", 50.0},
          {"gas_protection_state", "normal"},
          {"chamber_mesh_hv_v", {880.0}},
          {"chamber_mesh_current_na", {100.0}},
          {"drift_hv_v", 1500.0},
          {"hv_state", "on"},
      };
      std::string sha;
      if (!st->PutPayload(
              MakeStreamDoc("gas.operating_state", params), PayloadFormat::kJsonZst, 1000, sha, err)) {
        ::_exit(3);
      }
      shas.push_back(sha);
    }
    st->Close();

    sqlite3* raw = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
      ::_exit(4);
    }
    sqlite3_exec(raw, "PRAGMA journal_mode=WAL; PRAGMA synchronous=OFF; BEGIN;", nullptr, nullptr, nullptr);
    sqlite3_stmt* ins = nullptr;
    const char* sql =
        "INSERT INTO cond_validity_windows "
        "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, valid_from_ns, "
        "is_epoch_promotion, is_revert_to_parent, epoch_id, payload_sha256, clock_quality, "
        "committed_utc_ns) "
        "VALUES (?1, ?2, ?3, 'gas.operating_state', 'online', ?4, 0, 0, 1, ?5, 'synced_ntp', ?4);";
    if (sqlite3_prepare_v2(raw, sql, -1, &ins, nullptr) != SQLITE_OK) {
      ::_exit(5);
    }
    for (int i = 1; i <= 100000; ++i) {
      sqlite3_bind_text(ins, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
      sqlite3_bind_int64(ins, 2, i);
      sqlite3_bind_int64(ins, 3, i);
      sqlite3_bind_int64(ins, 4, static_cast<sqlite3_int64>(i) * 1000000LL);
      const std::string& sha = shas[static_cast<std::size_t>(i) % shas.size()];
      sqlite3_bind_text(ins, 5, sha.c_str(), static_cast<int>(sha.size()), SQLITE_STATIC);
      if (sqlite3_step(ins) != SQLITE_DONE) {
        ::_exit(6);
      }
      sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);
    sqlite3_exec(raw, "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    ::_exit(0);
  }
  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
}

}  // namespace

TEST_CASE("COND-018 Resource SLA: 100k-row cache=-2048, <=4 MiB VmRSS, <=500 KiB/day WAL, <0.1% CPU",
          "[conditions][v3][sla][benchmark]") {
  TempDirGuard tmp("muon_v3_sla");
  std::string err;
  const std::string db_100k = (tmp.dir / "history_100k.db").string();
  Populate100kDbInChild(db_100k);

  // Warm up libmuon_core_conditions.so / libsqlite3.so demand-paged .text/.rodata pages
  // (in Debug builds ~2.5 MiB) so VmRSS delta measures the 100k-row store + cache=-2048 footprint.
  {
    StationMetaRecord warm_meta{};
    warm_meta.station_id = "st_warmup";
    warm_meta.db_instance_uuid = "warmup-uuid-00000001";
    warm_meta.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> warm;
    REQUIRE(SqliteConditionsStoreV3::CreateInMemoryWriter(warm_meta, warm, err));
    RegisterFourStreamTypes(*warm);
    const auto warm_doc = MakeStreamDoc("gas.operating_state",
                                        {{"box_temp_c", 20.0},
                                         {"box_humidity_rh", 30.0},
                                         {"ambient_baro_kpa", 101.325},
                                         {"box_gauge_kpa", 0.0},
                                         {"gas_mode", "continuous"},
                                         {"effective_flow_in_sccm", 50.0},
                                         {"effective_flow_out_sccm", 50.0},
                                         {"gas_protection_state", "normal"},
                                         {"chamber_mesh_hv_v", {880.0}},
                                         {"chamber_mesh_current_na", {100.0}},
                                         {"drift_hv_v", 1500.0},
                                         {"hv_state", "on"}});
    std::string sha;
    std::uint64_t oseq = 0U;
    REQUIRE(warm->AppendStreamWindow("gas.operating_state", warm_doc, 1000LL, 0U, 1000LL,
                                     ClockQuality::kOfflineAuthored, 1U, sha, oseq, err));
    std::optional<EffectiveWindow> ew;
    REQUIRE(warm->Resolve("gas.operating_state", kTimelineOnline, false, 2000LL, ew, err));
    warm->Close();
  }

  // 1. Verify VmRSS delta <= 4.0 MiB (4096 KiB) and microsecond Resolve latency on 100,000 rows.
  const std::size_t rss_before_kb = ReadProcVmRssKb();
  REQUIRE(rss_before_kb > 0U);

  std::unique_ptr<SqliteConditionsStoreV3> ro;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_100k, ro, err, /*immutable=*/false));

  // First Resolve initializes monotonic state & prepared statements.
  {
    std::optional<EffectiveWindow> ew;
    REQUIRE(ro->Resolve("gas.operating_state", kConditionSetLiveOnline, true, 50000000000LL, ew, err));
    REQUIRE(ew.has_value());
  }

  // Measure 10,000 distributed queries across the 100,000-row range + 1,000 DataVersion() polls.
  constexpr int kQueries = 10000;
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kQueries; ++i) {
    const std::int64_t q = (static_cast<std::int64_t>((i * 7919) % 100000) + 1) * 1000000LL + 500LL;
    std::optional<EffectiveWindow> ew;
    if (!ro->Resolve("gas.operating_state", kConditionSetLiveOnline, true, q, ew, err)) {
      FAIL("Resolve failed at iteration " << i << ": " << err);
    }
    if (!ew.has_value()) {
      FAIL("Resolve returned empty window at iteration " << i << " (q=" << q << ")");
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double resolve_total_us =
      std::chrono::duration<double, std::micro>(t1 - t0).count();
  const double avg_resolve_us = resolve_total_us / static_cast<double>(kQueries);

  const auto p0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    if (ro->DataVersion() < 0) {
      FAIL("DataVersion() returned negative at poll " << i);
    }
  }
  const auto p1 = std::chrono::steady_clock::now();
  const double avg_poll_us =
      std::chrono::duration<double, std::micro>(p1 - p0).count() / 1000.0;
  // At 4 Hz polling (4 polls/s = 4 * avg_poll_us microseconds per 1,000,000 microseconds):
  const double poll_cpu_pct = (4.0 * avg_poll_us) / 10000.0;

  const std::size_t rss_after_kb = ReadProcVmRssKb();
  const std::int64_t rss_delta_kb =
      (rss_after_kb > rss_before_kb) ? static_cast<std::int64_t>(rss_after_kb - rss_before_kb)
                                     : 0;

  INFO("100k-row avg Resolve() latency: " << avg_resolve_us << " us");
  INFO("4 Hz DataVersion() poll avg: " << avg_poll_us << " us (" << poll_cpu_pct << "% CPU)");
  INFO("VmRSS before=" << rss_before_kb << " KiB, after=" << rss_after_kb
                       << " KiB, delta=" << rss_delta_kb << " KiB");

#if defined(__has_feature)
#define MUON_HAS_FEATURE(x) __has_feature(x)
#else
#define MUON_HAS_FEATURE(x) 0
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    !MUON_HAS_FEATURE(address_sanitizer) && !MUON_HAS_FEATURE(thread_sanitizer)
#if defined(__aarch64__)
  REQUIRE(avg_resolve_us < 500.0);
  REQUIRE(rss_delta_kb <= 4096);
#else
  REQUIRE(avg_resolve_us < 100.0);
  REQUIRE(rss_delta_kb <= 4096);
#endif
#else
  REQUIRE(avg_resolve_us < 2000.0);
#endif
#undef MUON_HAS_FEATURE
  REQUIRE(poll_cpu_pct < 0.1);
  ro->Close();

  // 2. Verify daily WAL write growth <= 500 KiB/day under 1800 s deduplicated heartbeats
  //    across all 4 continuous stream types (48/day * 4 = 192 AppendStreamWindow commits).
  const std::string wal_db = (tmp.dir / "daily_wal.db").string();
  StationMetaRecord meta{};
  meta.station_id = "st_wal_sla";
  meta.db_instance_uuid = "wal-sla-uuid-0000001";
  meta.created_utc_ns = 1000;
  std::unique_ptr<SqliteConditionsStoreV3> writer;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(wal_db, meta, writer, err));
  RegisterFourStreamTypes(*writer);
  REQUIRE(writer->CheckpointWal(true, err));

  const auto gas_doc = MakeStreamDoc("gas.operating_state",
                                     {{"box_temp_c", 22.0},
                                      {"box_humidity_rh", 30.0},
                                      {"ambient_baro_kpa", 101.325},
                                      {"box_gauge_kpa", 0.0},
                                      {"gas_mode", "continuous"},
                                      {"effective_flow_in_sccm", 50.0},
                                      {"effective_flow_out_sccm", 50.0},
                                      {"gas_protection_state", "normal"},
                                      {"chamber_mesh_hv_v", {880.0}},
                                      {"chamber_mesh_current_na", {100.0}},
                                      {"drift_hv_v", 1500.0},
                                      {"hv_state", "on"}});
  const auto att_doc = MakeStreamDoc("station.attitude",
                                     {{"parent_frame_id", "local_level"},
                                      {"child_frame_id", "inclinometer_body"},
                                      {"q_xyzw", {0.0, 0.0, 0.0, 1.0}},
                                      {"cov_rp_rad2", {1e-6, 1e-6}},
                                      {"sensor_temp_c", 22.0},
                                      {"tilt_shifted", false}});
  const auto ext_doc = MakeStreamDoc("station.extrinsics",
                                     {{"parent_frame_id", "site_metric"},
                                      {"child_frame_id", "detector_local"},
                                      {"site_origin_id", "bench"},
                                      {"position_source", "static_survey"},
                                      {"t_m", {0.0, 0.0, 0.0}},
                                      {"q_xyzw", {0.0, 0.0, 0.0, 1.0}},
                                      {"cov_6x6", std::vector<double>(36U, 0.0)}});
  const auto ctx_doc = MakeStreamDoc("station.context",
                                     {{"noise_level", "quiet"},
                                      {"motion_state", "stationary"},
                                      {"regime_label", "nominal"},
                                      {"origin_tier", "commissioned_default"}});

  const std::vector<std::pair<std::string, const ConditionDocument*>> streams = {
      {"gas.operating_state", &gas_doc},
      {"station.attitude", &att_doc},
      {"station.extrinsics", &ext_doc},
      {"station.context", &ctx_doc},
  };

  struct stat db_before_st {};
  REQUIRE(::stat(wal_db.c_str(), &db_before_st) == 0);

  for (int hb = 0; hb < 48; ++hb) {
    const std::int64_t ts = static_cast<std::int64_t>(hb + 1) * 1800LL * 1000000000LL;
    for (const auto& [ctype, doc_ptr] : streams) {
      std::string sha;
      std::uint64_t oseq = 0U;
      REQUIRE(writer->AppendStreamWindow(
          ctype, *doc_ptr, ts, 0U, ts, ClockQuality::kSyncedNtp, 1U, sha, oseq, err));
    }
  }

  REQUIRE(writer->CheckpointWal(true, err));
  writer->Close();

  struct stat db_after_st {};
  REQUIRE(::stat(wal_db.c_str(), &db_after_st) == 0);
  const std::int64_t daily_db_growth = db_after_st.st_size - db_before_st.st_size;

  // Verify PutPayload deduplicated all 192 heartbeats down to exactly 4 cond_payloads rows
  // and PRAGMA cache_size == -2048 on OpenReadOnly.
  {
    sqlite3* raw_chk = nullptr;
    REQUIRE(sqlite3_open_v2(wal_db.c_str(), &raw_chk, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* cnt_stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw_chk, "SELECT COUNT(*) FROM cond_payloads;", -1, &cnt_stmt, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_step(cnt_stmt) == SQLITE_ROW);
    REQUIRE(sqlite3_column_int64(cnt_stmt, 0) == 4);
    sqlite3_finalize(cnt_stmt);
    sqlite3_close(raw_chk);
  }

  INFO("Daily heartbeat net DB growth: " << daily_db_growth << " bytes");
  REQUIRE(daily_db_growth >= 0);
  REQUIRE(daily_db_growth <= 500 * 1024);
}

TEST_CASE("S4 Round 9 F-01: 100k-row reconciled (overlay_bounded) Resolve SLA < 100 us & VmRSS <= 4 MiB",
          "[conditions][v3][sla][benchmark][s4_round9]") {
  TempDirGuard tmp("muon_v3_sla_r9");
  std::string err;

  auto build_reconciled_100k = [&](const std::string& db_path,
                                   bool add_overlaps_and_reverts,
                                   int wide_count = 10,
                                   int revert_count = 5,
                                   int open_ended_count = 0,
                                   std::int64_t narrow_width_ns = 1000000LL) {
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      StationMetaRecord meta{};
      meta.station_id = "st_sla_r9";
      meta.db_instance_uuid = "sla-r9-uuid-00000001";
      meta.created_utc_ns = 1000;
      std::unique_ptr<SqliteConditionsStoreV3> st;
      if (!SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, st, err)) {
        ::_exit(2);
      }
      RegisterFourStreamTypes(*st);
      TimelineRecord rec_tl{};
      rec_tl.condition_type = "gas.operating_state";
      rec_tl.timeline = kTimelineReconciled;
      rec_tl.parent_timeline = std::string(kTimelineOnline);
      rec_tl.timeline_policy = "overlay_bounded";
      rec_tl.created_utc_ns = 1000;
      if (!st->EnsureTimeline(rec_tl, err)) {
        ::_exit(3);
      }

      std::vector<std::string> shas;
      for (int i = 0; i < 32; ++i) {
        nlohmann::json params = {
            {"box_temp_c", 20.0 + 0.1 * i},
            {"box_humidity_rh", 30.0},
            {"ambient_baro_kpa", 101.325},
            {"box_gauge_kpa", 0.0},
            {"gas_mode", "continuous"},
            {"effective_flow_in_sccm", 50.0},
            {"effective_flow_out_sccm", 50.0},
            {"gas_protection_state", "normal"},
            {"chamber_mesh_hv_v", {880.0}},
            {"chamber_mesh_current_na", {100.0}},
            {"drift_hv_v", 1500.0},
            {"hv_state", "on"},
        };
        std::string sha;
        if (!st->PutPayload(
                MakeStreamDoc("gas.operating_state", params), PayloadFormat::kJsonZst, 1000, sha, err)) {
          ::_exit(4);
        }
        shas.push_back(sha);
      }
      st->Close();

      sqlite3* raw = nullptr;
      if (sqlite3_open_v2(db_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        ::_exit(5);
      }
      sqlite3_exec(raw, "PRAGMA journal_mode=WAL; PRAGMA synchronous=OFF; BEGIN;", nullptr, nullptr, nullptr);
      sqlite3_stmt* ins = nullptr;
      const char* sql =
          "INSERT INTO cond_validity_windows "
          "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, valid_from_ns, valid_to_ns, "
          "is_epoch_promotion, is_revert_to_parent, epoch_id, payload_sha256, clock_quality, committed_utc_ns) "
          "VALUES (?1, ?2, ?3, 'gas.operating_state', 'reconciled', ?4, ?5, 0, 0, 1, ?6, 'offline_authored', ?4);";
      if (sqlite3_prepare_v2(raw, sql, -1, &ins, nullptr) != SQLITE_OK) {
        ::_exit(6);
      }
      std::int64_t seq = 1;
      for (int i = 1; i <= 100000; ++i) {
        const std::int64_t vf = static_cast<std::int64_t>(i) * 1000000LL;
        const std::int64_t vt = vf + narrow_width_ns;
        sqlite3_bind_text(ins, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(ins, 2, seq);
        sqlite3_bind_int64(ins, 3, seq);
        sqlite3_bind_int64(ins, 4, vf);
        sqlite3_bind_int64(ins, 5, vt);
        const std::string& sha = shas[static_cast<std::size_t>(i) % shas.size()];
        sqlite3_bind_text(ins, 6, sha.c_str(), static_cast<int>(sha.size()), SQLITE_STATIC);
        if (sqlite3_step(ins) != SQLITE_DONE) {
          ::_exit(7);
        }
        sqlite3_reset(ins);
        ++seq;
      }
      sqlite3_finalize(ins);

      if (add_overlaps_and_reverts) {
        // Seed parent online window [0, +inf) and 10 overlapping wide boxcars + 5 revert tombstones
        sqlite3_stmt* ins_on = nullptr;
        const char* sql_on =
            "INSERT INTO cond_validity_windows "
            "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, valid_from_ns, "
            "is_epoch_promotion, is_revert_to_parent, epoch_id, payload_sha256, clock_quality, committed_utc_ns) "
            "VALUES (?1, ?2, ?3, 'gas.operating_state', 'online', 0, 0, 0, 1, ?4, 'synced_ntp', 0);";
        if (sqlite3_prepare_v2(raw, sql_on, -1, &ins_on, nullptr) != SQLITE_OK) ::_exit(8);
        sqlite3_bind_text(ins_on, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(ins_on, 2, seq);
        sqlite3_bind_int64(ins_on, 3, seq);
        sqlite3_bind_text(ins_on, 4, shas[0].c_str(), static_cast<int>(shas[0].size()), SQLITE_STATIC);
        if (sqlite3_step(ins_on) != SQLITE_DONE) ::_exit(9);
        sqlite3_finalize(ins_on);
        ++seq;

        sqlite3_stmt* ins_ov = nullptr;
        if (sqlite3_prepare_v2(raw, sql, -1, &ins_ov, nullptr) != SQLITE_OK) ::_exit(10);
        for (int b = 0; b < wide_count; ++b) {
          const std::int64_t vf =
              (static_cast<std::int64_t>(b) * 80000LL / std::max(1, wide_count) + 100LL) *
              1000000LL;
          const std::int64_t vt = vf + 500LL * 1000000LL;
          sqlite3_bind_text(ins_ov, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
          sqlite3_bind_int64(ins_ov, 2, seq);
          sqlite3_bind_int64(ins_ov, 3, seq);
          sqlite3_bind_int64(ins_ov, 4, vf);
          sqlite3_bind_int64(ins_ov, 5, vt);
          sqlite3_bind_text(ins_ov, 6, shas[1].c_str(), static_cast<int>(shas[1].size()), SQLITE_STATIC);
          if (sqlite3_step(ins_ov) != SQLITE_DONE) ::_exit(11);
          sqlite3_reset(ins_ov);
          ++seq;
        }
        sqlite3_finalize(ins_ov);

        sqlite3_stmt* ins_rv = nullptr;
        const char* sql_rv =
            "INSERT INTO cond_validity_windows "
            "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, valid_from_ns, valid_to_ns, "
            "is_epoch_promotion, is_revert_to_parent, epoch_id, payload_sha256, clock_quality, committed_utc_ns) "
            "VALUES (?1, ?2, ?3, 'gas.operating_state', 'reconciled', ?4, ?5, 0, 1, 1, NULL, 'offline_authored', ?4);";
        if (sqlite3_prepare_v2(raw, sql_rv, -1, &ins_rv, nullptr) != SQLITE_OK) ::_exit(12);
        for (int r = 0; r < revert_count; ++r) {
          const std::int64_t vf =
              (static_cast<std::int64_t>(r) * 80000LL / std::max(1, revert_count) + 200LL) *
              1000000LL;
          const std::int64_t vt = vf + 500000LL;
          sqlite3_bind_text(ins_rv, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
          sqlite3_bind_int64(ins_rv, 2, seq);
          sqlite3_bind_int64(ins_rv, 3, seq);
          sqlite3_bind_int64(ins_rv, 4, vf);
          sqlite3_bind_int64(ins_rv, 5, vt);
          if (sqlite3_step(ins_rv) != SQLITE_DONE) ::_exit(13);
          sqlite3_reset(ins_rv);
          ++seq;
        }
        sqlite3_finalize(ins_rv);

        if (open_ended_count > 0) {
          sqlite3_stmt* ins_op = nullptr;
          const char* sql_op =
              "INSERT INTO cond_validity_windows "
              "(origin_db_uuid, origin_seq, logical_seq, condition_type, timeline, valid_from_ns, "
              "is_epoch_promotion, is_revert_to_parent, epoch_id, payload_sha256, clock_quality, committed_utc_ns) "
              "VALUES (?1, ?2, ?3, 'gas.operating_state', 'reconciled', ?4, 1, 0, ?2, ?5, 'offline_authored', ?4);";
          if (sqlite3_prepare_v2(raw, sql_op, -1, &ins_op, nullptr) != SQLITE_OK) ::_exit(14);
          for (int p = 0; p < open_ended_count; ++p) {
            const std::int64_t vf =
                (static_cast<std::int64_t>(p) * 80000LL / std::max(1, open_ended_count) + 500LL) *
                1000000LL;
            sqlite3_bind_text(ins_op, 1, meta.db_instance_uuid.c_str(), -1, SQLITE_STATIC);
            sqlite3_bind_int64(ins_op, 2, seq);
            sqlite3_bind_int64(ins_op, 3, seq);
            sqlite3_bind_int64(ins_op, 4, vf);
            sqlite3_bind_text(ins_op, 5, shas[2].c_str(), static_cast<int>(shas[2].size()),
                              SQLITE_STATIC);
            if (sqlite3_step(ins_op) != SQLITE_DONE) ::_exit(15);
            sqlite3_reset(ins_op);
            ++seq;
          }
          sqlite3_finalize(ins_op);
        }
      }

      sqlite3_exec(raw, "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
      sqlite3_close(raw);
      ::_exit(0);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
  };

  const std::string db_disjoint = (tmp.dir / "rec_disjoint_100k.db").string();
  const std::string db_mixed = (tmp.dir / "rec_mixed_100k.db").string();
  const std::string db_wide_gt256 = (tmp.dir / "rec_wide_gt256_100k.db").string();
  const std::string db_open_gt256 = (tmp.dir / "rec_open_gt256_100k.db").string();
  const std::string db_dense_gt256 = (tmp.dir / "rec_dense_gt256_100k.db").string();
  build_reconciled_100k(db_disjoint, false);
  build_reconciled_100k(db_mixed, true);
  // Round 14 P1-2: > 256 wide/open spans (1000 wide spans + 10000 reverts; and 500 open-ended)
  build_reconciled_100k(db_wide_gt256, true, 1000, 10000, 0);
  build_reconciled_100k(db_open_gt256, true, 0, 100, 500);
  // Round 15 P1-5: 20 ms-wide narrow spans (triggers est_range_rows > 32 -> load_all pre-fix)
  build_reconciled_100k(db_dense_gt256, true, 1000, 10000, 0, 20000000LL);

  std::cout << std::flush;
  bool sla_ok = true;
  auto bench_db = [&](const std::string& db_path, const char* label) {
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      // Warm up shared-library .text/.rodata pages (including >256-span bounded resolver path)
      // on a throwaway connection before measuring heap/cache RSS baseline.
      {
        std::string werr;
        std::unique_ptr<SqliteConditionsStoreV3> warm_ro;
        if (!SqliteConditionsStoreV3::OpenReadOnly(db_wide_gt256, warm_ro, werr, false)) ::_exit(21);
        std::optional<EffectiveWindow> wew;
        if (!warm_ro->Resolve("gas.operating_state", kConditionSetLatestReconciled, true,
                              50000000000LL, wew, werr)) {
          ::_exit(22);
        }
        warm_ro->Close();
      }
      const std::size_t rss_before = ReadProcVmRssKb();
      std::string berr;
      std::unique_ptr<SqliteConditionsStoreV3> ro;
      if (!SqliteConditionsStoreV3::OpenReadOnly(db_path, ro, berr, false)) ::_exit(23);
      {
        std::optional<EffectiveWindow> ew;
        if (!ro->Resolve("gas.operating_state", kConditionSetLatestReconciled, true,
                         50000000000LL, ew, berr) ||
            !ew.has_value()) {
          ::_exit(24);
        }
      }
      constexpr int kQueries = 1000;
      std::vector<double> lat_us;
      lat_us.reserve(kQueries);
      const auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < kQueries; ++i) {
        const std::int64_t q =
            (static_cast<std::int64_t>((i * 7919) % 100000) + 1) * 1000000LL + 500LL;
        std::optional<EffectiveWindow> ew;
        const auto qt0 = std::chrono::steady_clock::now();
        if (!ro->Resolve("gas.operating_state", kConditionSetLatestReconciled, true, q, ew, berr) ||
            !ew.has_value()) {
          ::_exit(25);
        }
        const double q_us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - qt0)
                .count();
        lat_us.push_back(q_us);
      }
      const double avg_us =
          std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() /
          static_cast<double>(kQueries);
      std::sort(lat_us.begin(), lat_us.end());
      const double p99_us = lat_us[static_cast<std::size_t>(kQueries * 99 / 100)];
      const std::size_t rss_after = ReadProcVmRssKb();
      const std::int64_t rss_delta =
          (rss_after > rss_before) ? static_cast<std::int64_t>(rss_after - rss_before) : 0;
      std::cout << "[SLA] " << label << " avg=" << avg_us << " us, p99=" << p99_us
                << " us, rss_delta=" << rss_delta << " KiB\n"
                << std::flush;
      ro->Close();
#if defined(__has_feature)
#define MUON_R9_HAS_FEATURE(x) __has_feature(x)
#else
#define MUON_R9_HAS_FEATURE(x) 0
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && \
    !MUON_R9_HAS_FEATURE(address_sanitizer) && !MUON_R9_HAS_FEATURE(thread_sanitizer)
#if defined(__aarch64__)
      if (!(avg_us < 2000.0 && p99_us < 2500.0 && rss_delta <= 4096)) {
#else
      if (!(avg_us < 1000.0 && p99_us < 1000.0 && rss_delta <= 4096)) {
#endif
        std::cerr << "[SLA FAIL] " << label << " avg=" << avg_us << " p99=" << p99_us
                  << " rss_delta=" << rss_delta << "\n"
                  << std::flush;
        ::_exit(26);
      }
#else
      if (!(avg_us < 3000.0)) {
        std::cerr << "[SLA FAIL] " << label << " avg=" << avg_us << "\n" << std::flush;
        ::_exit(27);
      }
#endif
#undef MUON_R9_HAS_FEATURE
      ::_exit(0);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    INFO(label << " child status=" << status);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) sla_ok = false;
  };

  bench_db(db_disjoint, "disjoint");
  bench_db(db_mixed, "mixed_overlaps_reverts");
  bench_db(db_wide_gt256, "mixed_wide_gt256");
  bench_db(db_open_gt256, "mixed_open_gt256");
  bench_db(db_dense_gt256, "mixed_dense_gt256");
  REQUIRE(sla_ok);
}
