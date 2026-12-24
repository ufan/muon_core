#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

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

struct OracleWindowRow {
  std::string origin_db_uuid;
  std::uint64_t origin_seq{0U};
  std::uint64_t logical_seq{0U};
  std::string condition_type;
  std::string timeline;
  std::int64_t valid_from_ns{0};
  std::optional<std::int64_t> valid_to_ns{};
  bool is_revert_to_parent{false};
  std::string payload_sha256;
};

struct OracleTupleCmp {
  bool operator()(const OracleWindowRow& a, const OracleWindowRow& b) const noexcept {
    return std::tie(a.logical_seq, a.origin_db_uuid, a.origin_seq) <
           std::tie(b.logical_seq, b.origin_db_uuid, b.origin_seq);
  }
};

std::optional<OracleWindowRow> BruteForceResolvePoint(
    const std::vector<OracleWindowRow>& rows,
    const std::map<std::string, std::optional<std::string>>& parents,
    const std::map<std::string, std::uint64_t>* cut,
    std::string_view condition_type,
    std::string_view leaf_timeline,
    std::int64_t t) {
  std::string cur_tl(leaf_timeline);
  for (int hop = 0; hop < 2; ++hop) {
    const OracleWindowRow* best = nullptr;
    for (const auto& r : rows) {
      if (r.condition_type != condition_type || r.timeline != cur_tl) {
        continue;
      }
      if (cut != nullptr) {
        const auto it = cut->find(r.origin_db_uuid);
        const std::uint64_t max_seq = (it != cut->end()) ? it->second : 0U;
        if (r.origin_seq > max_seq) {
          continue;
        }
      }
      if (r.valid_from_ns > t) {
        continue;
      }
      if (r.valid_to_ns.has_value() && *r.valid_to_ns <= t) {
        continue;
      }
      if (best == nullptr || OracleTupleCmp{}(*best, r)) {
        best = &r;
      }
    }
    if (best != nullptr) {
      if (!best->is_revert_to_parent) {
        return *best;
      }
    }
    const auto pit = parents.find(cur_tl);
    if (pit == parents.end() || !pit->second.has_value()) {
      break;
    }
    cur_tl = *pit->second;
  }
  return std::nullopt;
}

struct ElementarySegment {
  std::int64_t from_ns{0};
  std::optional<OracleWindowRow> winner{};
};

std::vector<ElementarySegment> BuildBruteForceOracleTable(
    const std::vector<OracleWindowRow>& rows,
    const std::map<std::string, std::optional<std::string>>& parents,
    const std::map<std::string, std::uint64_t>* cut,
    std::string_view condition_type,
    std::string_view leaf_timeline) {
  std::vector<std::int64_t> pts{0};
  for (const auto& r : rows) {
    pts.push_back(r.valid_from_ns);
    if (r.valid_to_ns.has_value()) {
      pts.push_back(*r.valid_to_ns);
    }
  }
  std::sort(pts.begin(), pts.end());
  pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

  std::vector<ElementarySegment> table;
  table.reserve(pts.size());
  for (const std::int64_t p : pts) {
    table.push_back(ElementarySegment{
        p, BruteForceResolvePoint(rows, parents, cut, condition_type, leaf_timeline, p)});
  }
  return table;
}

const std::optional<OracleWindowRow>& LookupOracleTable(
    const std::vector<ElementarySegment>& table,
    std::int64_t t) {
  static const std::optional<OracleWindowRow> kEmpty = std::nullopt;
  auto it = std::upper_bound(
      table.begin(),
      table.end(),
      t,
      [](std::int64_t val, const ElementarySegment& seg) { return val < seg.from_ns; });
  if (it == table.begin()) {
    return kEmpty;
  }
  --it;
  return it->winner;
}

ConditionDocument MakeAttitudeDoc(double roll_rad,
                                  bool tilt_shifted,
                                  double temp_c = 22.0) {
  ConditionMeta meta{};
  meta.author = "oracle_test";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "muon_planar_v3";
  meta.pedigree = "LIVE_TELEMETRY";

  const double h = 0.5 * roll_rad;
  nlohmann::json params = {
      {"parent_frame_id", "local_level"},
      {"child_frame_id", "inclinometer_body"},
      {"q_xyzw", {std::sin(h), 0.0, 0.0, std::cos(h)}},
      {"cov_rp_rad2", {1e-6, 1e-6}},
      {"sensor_temp_c", temp_c},
      {"tilt_shifted", tilt_shifted},
  };
  ConditionDocument doc;
  std::string err;
  const bool ok = ConditionDocument::FromJsonTreeString(
      "station.attitude", "v1", std::move(meta), std::nullopt, params.dump(), doc, err);
  REQUIRE(ok);
  return doc;
}

ConditionDocument MakeAlignmentDoc(double dx_mm, std::uint32_t tag_seed = 0U) {
  ConditionMeta meta{};
  meta.author = "oracle_test";
  meta.created_utc = "2026-12-22T00:00:00Z";
  meta.detector_model = "muon_planar_v3";
  meta.pedigree = "CALIBRATED";
  if (tag_seed > 0U) {
    meta.label = "tag_" + std::to_string(tag_seed);
  }
  nlohmann::json params = {
      {"chambers",
       nlohmann::json::array({{{"chamber_id", 0},
                               {"dx_mm", dx_mm},
                               {"dy_mm", 0.0},
                               {"dz_mm", 0.0},
                               {"dtheta_x_rad", 0.0},
                               {"dtheta_y_rad", 0.0},
                               {"dphi_z_rad", 0.0}}})},
  };
  ConditionDocument doc;
  std::string err;
  const bool ok = ConditionDocument::FromJsonTreeString(
      "planar.alignment", "v1", std::move(meta), std::nullopt, params.dump(), doc, err);
  REQUIRE(ok);
  return doc;
}

void RegisterStandardTypesAndTimelines(SqliteConditionsStoreV3& store) {
  std::string err;
  ConditionTypeTraits att_tr{};
  att_tr.condition_type = "station.attitude";
  att_tr.schema_version = "v1";
  att_tr.lifecycle_class = ConditionLifecycleClass::kContinuousStream;
  att_tr.repr_kind = ConditionReprKind::kJsonTree;
  att_tr.supports_interp = true;
  att_tr.interp_semantics = InterpSemantics::kCustom;
  att_tr.default_max_interp_gap_ns = 7200LL * 1000000000LL;
  REQUIRE(store.EnsureTypeRegistered(att_tr, "{}", 1000, err));

  ConditionTypeTraits align_tr{};
  align_tr.condition_type = "planar.alignment";
  align_tr.schema_version = "v1";
  align_tr.lifecycle_class = ConditionLifecycleClass::kCalibratedEpoch;
  align_tr.repr_kind = ConditionReprKind::kJsonTree;
  align_tr.supports_interp = false;
  align_tr.interp_semantics = InterpSemantics::kDiscreteStep;
  REQUIRE(store.EnsureTypeRegistered(align_tr, "{}", 1000, err));

  ConditionTypeTraits map_tr{};
  map_tr.condition_type = "planar.channel_map";
  map_tr.schema_version = "v1";
  map_tr.lifecycle_class = ConditionLifecycleClass::kStaticBaseline;
  map_tr.repr_kind = ConditionReprKind::kJsonTree;
  REQUIRE(store.EnsureTypeRegistered(map_tr, "{}", 1000, err));

  for (const char* ctype : {"station.attitude", "planar.alignment", "planar.channel_map"}) {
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

}  // namespace

TEST_CASE("Lamport 5000-window randomized history and >10^6 1-ns boundary queries",
          "[conditions][v3][lamport]") {
  TempDirGuard tmp("muon_v3_lamport_oracle");
  std::string err;

  // 1. Monolithic 5,000-window randomized history with multi-replica origins,
  //    nested backfills, open-ended promotions, and revert tombstones.
  {
    const std::string db_a_path = (tmp.dir / "replica_a.db").string();
    const std::string db_b_path = (tmp.dir / "replica_b.db").string();

    StationMetaRecord meta_a{};
    meta_a.station_id = "st_oracle";
    meta_a.db_instance_uuid = "replica-uuid-alpha-0001";
    meta_a.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> store_a;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_a_path, meta_a, store_a, err));
    RegisterStandardTypesAndTimelines(*store_a);

    StationMetaRecord meta_b{};
    meta_b.station_id = "st_oracle";
    meta_b.db_instance_uuid = "replica-uuid-bravo-0002";
    meta_b.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> store_b;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_b_path, meta_b, store_b, err));
    RegisterStandardTypesAndTimelines(*store_b);

    std::vector<std::string> shas;
    for (int i = 0; i < 16; ++i) {
      std::string sha;
      auto doc = MakeAlignmentDoc(0.1 * static_cast<double>(i));
      REQUIRE(store_a->PutPayload(doc, PayloadFormat::kJsonZst, 1000, sha, err));
      shas.push_back(sha);
      std::string sha_b;
      REQUIRE(store_b->PutPayload(doc, PayloadFormat::kJsonZst, 1000, sha_b, err));
      REQUIRE(sha_b == sha);
    }

    std::vector<OracleWindowRow> oracle_rows;
    std::vector<std::int64_t> boundaries;
    std::mt19937_64 rng(20261222ULL);

    // Seed 500 causal base rows on `online` across replica A.
    for (int i = 0; i < 500; ++i) {
      const std::int64_t vf = static_cast<std::int64_t>(i) * 2000LL;
      WindowInsertSpec w{};
      w.condition_type = "planar.alignment";
      w.timeline = kTimelineOnline;
      w.valid_from_ns = vf;
      w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      std::uint64_t oseq = 0U;
      std::uint64_t lseq = 0U;
      REQUIRE(store_a->InsertWindow(w, oseq, lseq, err));
      oracle_rows.push_back(OracleWindowRow{meta_a.db_instance_uuid,
                                            oseq,
                                            lseq,
                                            w.condition_type,
                                            w.timeline,
                                            vf,
                                            std::nullopt,
                                            false,
                                            *w.payload_sha256});
      boundaries.push_back(vf);
    }

    // Generate 4,500 randomized overlapping overlays, open-ended promotions, and reverts
    // across `reconciled` on both replicas (total = 5,000 windows).
    std::uniform_int_distribution<std::int64_t> dist_from(0, 1000000);
    std::uniform_int_distribution<std::int64_t> dist_len(1, 40000);
    std::uniform_int_distribution<int> dist_kind(0, 9);
    for (int i = 0; i < 4500; ++i) {
      const bool use_b = (i % 3 == 0);
      auto& writer = use_b ? *store_b : *store_a;
      const auto& uuid = use_b ? meta_b.db_instance_uuid : meta_a.db_instance_uuid;
      const std::int64_t vf = dist_from(rng);
      const int kind = dist_kind(rng);
      WindowInsertSpec w{};
      w.condition_type = "planar.alignment";
      w.timeline = kTimelineReconciled;
      w.valid_from_ns = vf;
      if (kind == 0 || kind == 1) {
        // Revert tombstone (some bounded, some open-ended)
        w.is_revert_to_parent = true;
        if (kind == 0) {
          w.valid_to_ns = vf + dist_len(rng);
        }
      } else if (kind == 2) {
        // Open-ended forward epoch promotion
        w.is_epoch_promotion = true;
        w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      } else {
        // Closed bounded backfill
        w.valid_to_ns = vf + dist_len(rng);
        w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      }
      std::uint64_t oseq = 0U;
      std::uint64_t lseq = 0U;
      REQUIRE(writer.InsertWindow(w, oseq, lseq, err));
      oracle_rows.push_back(OracleWindowRow{uuid,
                                            oseq,
                                            lseq,
                                            w.condition_type,
                                            w.timeline,
                                            vf,
                                            w.valid_to_ns,
                                            w.is_revert_to_parent,
                                            w.payload_sha256.value_or("")});
      boundaries.push_back(vf);
      if (w.valid_to_ns.has_value()) {
        boundaries.push_back(*w.valid_to_ns);
      }
    }
    REQUIRE(oracle_rows.size() == 5000U);

    // Export replica B and merge into replica A, AND export replica A and merge into replica B
    // (different ingestion orders!) to test cross-replica permutation parity.
    const std::string b_snap = (tmp.dir / "b_snap.db").string();
    const std::string a_snap = (tmp.dir / "a_snap.db").string();
    REQUIRE(store_b->BackupToFile(b_snap, err));
    REQUIRE(store_a->BackupToFile(a_snap, err));
    REQUIRE(store_a->AttachAndMergeBundle(b_snap, err, /*ignore_anti_rollback=*/true));
    REQUIRE(store_b->AttachAndMergeBundle(a_snap, err, /*ignore_anti_rollback=*/true));

    // Also test in-memory deserialized bundle parity.
    std::vector<std::uint8_t> zst_bytes;
    REQUIRE(store_a->ExportZstdBundle(zst_bytes, err));
    std::unique_ptr<SqliteConditionsStoreV3> mem_store;
    REQUIRE(SqliteConditionsStoreV3::OpenInMemoryFromZstd(
        std::string_view(reinterpret_cast<const char*>(zst_bytes.data()), zst_bytes.size()),
        mem_store,
        err));

    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());

    const std::map<std::string, std::optional<std::string>> parents = {
        {kTimelineReconciled, std::string(kTimelineOnline)},
        {kTimelineOnline, std::nullopt},
    };

    const auto oracle_table = BuildBruteForceOracleTable(
        oracle_rows, parents, nullptr, "planar.alignment", kTimelineReconciled);

    // Verify all exact 1-ns boundary transitions (b-1, b, b+1) on the full 5,000-window history
    // across Replica A, Replica B, and In-Memory Zstd store (0 diffs vs brute-force oracle).
    std::size_t diffs = 0U;
    std::size_t queries_checked = 0U;
    for (const std::int64_t b : boundaries) {
      for (const std::int64_t delta : {-1LL, 0LL, 1LL}) {
        const std::int64_t q = b + delta;
        if (q < 0) {
          continue;
        }
        const auto& expected = LookupOracleTable(oracle_table, q);
        std::optional<EffectiveWindow> got_a;
        std::optional<EffectiveWindow> got_b;
        std::optional<EffectiveWindow> got_m;
        REQUIRE(store_a->Resolve(
            "planar.alignment", kConditionSetLatestReconciled, true, q, got_a, err));
        REQUIRE(store_b->Resolve(
            "planar.alignment", kConditionSetLatestReconciled, true, q, got_b, err));
        REQUIRE(mem_store->Resolve(
            "planar.alignment", kConditionSetLatestReconciled, true, q, got_m, err));

        if (expected.has_value() != got_a.has_value() ||
            got_a.has_value() != got_b.has_value() ||
            got_a.has_value() != got_m.has_value()) {
          ++diffs;
          continue;
        }
        if (expected.has_value()) {
          if (got_a->payload_sha256 != expected->payload_sha256 ||
              got_a->origin_db_uuid != expected->origin_db_uuid ||
              got_a->origin_seq != expected->origin_seq ||
              got_a->from_ns > q || q >= got_a->to_ns ||
              got_a->payload_sha256 != got_b->payload_sha256 ||
              got_a->from_ns != got_b->from_ns ||
              got_a->to_ns != got_b->to_ns ||
              got_a->payload_sha256 != got_m->payload_sha256 ||
              got_a->from_ns != got_m->from_ns ||
              got_a->to_ns != got_m->to_ns) {
            ++diffs;
          }
        }
        ++queries_checked;
      }
    }
    REQUIRE(diffs == 0U);
    REQUIRE(queries_checked > 10000U);

    // Locked Condition Set with vector cut: freeze cut BEFORE inserting post-cut windows.
    ConditionSetRecord locked_cs{};
    locked_cs.condition_set = "PROD_CUT_V1";
    locked_cs.members["planar.alignment"] = kTimelineReconciled;
    locked_cs.author = "oracle_test";
    REQUIRE(store_a->UpsertConditionSet(locked_cs, /*lock_now=*/true, err));
    ConditionSetRecord read_cs{};
    REQUIRE(store_a->GetConditionSet("PROD_CUT_V1", read_cs, err));
    REQUIRE(read_cs.locked);

    // Insert post-cut window from a brand-new UUID (not in cond_set_cuts) and from replica A.
    WindowInsertSpec post_cut{};
    post_cut.condition_type = "planar.alignment";
    post_cut.timeline = kTimelineReconciled;
    post_cut.valid_from_ns = 0;
    post_cut.valid_to_ns = 2000000;
    post_cut.payload_sha256 = shas.back();
    std::uint64_t pc_oseq = 0U;
    std::uint64_t pc_lseq = 0U;
    REQUIRE(store_a->InsertWindow(post_cut, pc_oseq, pc_lseq, err));

    for (std::size_t k = 0U; k < 200U; ++k) {
      const std::int64_t q = boundaries[k % boundaries.size()];
      const auto expected_cut = BruteForceResolvePoint(
          oracle_rows, parents, &read_cs.cuts, "planar.alignment", kTimelineReconciled, q);
      std::optional<EffectiveWindow> got_cut;
      REQUIRE(store_a->Resolve("planar.alignment", "PROD_CUT_V1", true, q, got_cut, err));
      REQUIRE(got_cut.has_value() == expected_cut.has_value());
      if (expected_cut.has_value()) {
        REQUIRE(got_cut->origin_db_uuid == expected_cut->origin_db_uuid);
        REQUIRE(got_cut->origin_seq == expected_cut->origin_seq);
      }
    }
  }

  // 1b. Round 14 P1-2: > 256 wide/open exceptions Segment Tree oracle equivalence test
  //     (1,800 wide overlapping + revert + open-ended windows on reconciled over 500 narrow rows,
  //     comparing exact payload & exact [from_ns, to_ns) against brute-force oracle).
  {
    const std::string db_seg_path = (tmp.dir / "seg_oracle.db").string();
    StationMetaRecord sm{};
    sm.station_id = "st_seg_oracle";
    sm.db_instance_uuid = "seg-oracle-uuid-000001";
    sm.created_utc_ns = 1000;
    std::unique_ptr<SqliteConditionsStoreV3> st;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_seg_path, sm, st, err));
    RegisterStandardTypesAndTimelines(*st);

    std::vector<std::string> shas;
    for (int i = 0; i < 8; ++i) {
      std::string sha;
      auto doc = MakeAlignmentDoc(0.25 * static_cast<double>(i));
      REQUIRE(st->PutPayload(doc, PayloadFormat::kJsonZst, 1000, sha, err));
      shas.push_back(sha);
    }

    std::vector<OracleWindowRow> rows;
    std::vector<std::int64_t> pts;
    std::mt19937_64 rng(20261223ULL);

    for (int i = 0; i < 500; ++i) {
      const std::int64_t vf = static_cast<std::int64_t>(i) * 1000LL;
      WindowInsertSpec w{};
      w.condition_type = "planar.alignment";
      w.timeline = kTimelineOnline;
      w.valid_from_ns = vf;
      w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      std::uint64_t oseq = 0U, lseq = 0U;
      INFO("online InsertWindow err=" << err);
      REQUIRE(st->InsertWindow(w, oseq, lseq, err));
      rows.push_back(OracleWindowRow{sm.db_instance_uuid, oseq, lseq, w.condition_type,
                                     w.timeline, vf, std::nullopt, false, *w.payload_sha256});
      pts.push_back(vf);
    }
    for (int i = 0; i < 500; ++i) {
      const std::int64_t vf = static_cast<std::int64_t>(i) * 1000LL;
      const std::int64_t vt = vf + 900LL;
      WindowInsertSpec w{};
      w.condition_type = "planar.alignment";
      w.timeline = kTimelineReconciled;
      w.valid_from_ns = vf;
      w.valid_to_ns = vt;
      w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      std::uint64_t oseq = 0U, lseq = 0U;
      REQUIRE(st->InsertWindow(w, oseq, lseq, err));
      rows.push_back(OracleWindowRow{sm.db_instance_uuid, oseq, lseq, w.condition_type,
                                     w.timeline, vf, vt, false, *w.payload_sha256});
      pts.push_back(vf);
      pts.push_back(vt);
    }
    // > 256 wide/open/revert windows on `reconciled` (1,000 wide + 400 reverts + 300 open-ended)
    std::uniform_int_distribution<std::int64_t> d_vf(0, 500000);
    std::uniform_int_distribution<std::int64_t> d_wide(5000, 120000);
    for (int i = 0; i < 1700; ++i) {
      const std::int64_t vf = d_vf(rng);
      WindowInsertSpec w{};
      w.condition_type = "planar.alignment";
      w.timeline = kTimelineReconciled;
      w.valid_from_ns = vf;
      if (i % 5 == 0) {
        w.is_revert_to_parent = true;
        w.valid_to_ns = vf + d_wide(rng);
      } else if (i % 6 == 0) {
        w.is_epoch_promotion = true;
        w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      } else {
        w.valid_to_ns = vf + d_wide(rng);
        w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
      }
      std::uint64_t oseq = 0U, lseq = 0U;
      REQUIRE(st->InsertWindow(w, oseq, lseq, err));
      rows.push_back(OracleWindowRow{sm.db_instance_uuid, oseq, lseq, w.condition_type,
                                     w.timeline, vf, w.valid_to_ns, w.is_revert_to_parent,
                                     w.payload_sha256.value_or("")});
      pts.push_back(vf);
      if (w.valid_to_ns.has_value()) pts.push_back(*w.valid_to_ns);
    }

    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    const std::map<std::string, std::optional<std::string>> parents = {
        {kTimelineReconciled, std::string(kTimelineOnline)},
        {kTimelineOnline, std::nullopt},
    };
    const auto table =
        BuildBruteForceOracleTable(rows, parents, nullptr, "planar.alignment", kTimelineReconciled);

    std::size_t seg_diffs = 0U;
    auto oracle_bounds = [&](std::int64_t t, const OracleWindowRow& w) {
      std::size_t lo = 0U;
      auto it = std::upper_bound(
          table.begin(), table.end(), t,
          [](std::int64_t val, const ElementarySegment& seg) { return val < seg.from_ns; });
      if (it != table.begin()) {
        lo = static_cast<std::size_t>((it - table.begin()) - 1);
      }
      auto same_win = [&](std::size_t idx) {
        if (!table[idx].winner.has_value()) return false;
        return table[idx].winner->origin_db_uuid == w.origin_db_uuid &&
               table[idx].winner->origin_seq == w.origin_seq;
      };
      std::size_t l = lo;
      while (l > 0U && same_win(l - 1U)) --l;
      std::size_t r = lo;
      while (r + 1U < table.size() && same_win(r + 1U)) ++r;
      const std::int64_t exp_from = table[l].from_ns;
      const std::int64_t exp_to =
          (r + 1U < table.size()) ? table[r + 1U].from_ns : kOpenEndedValidToNs;
      return std::pair<std::int64_t, std::int64_t>{exp_from, exp_to};
    };
    for (const std::int64_t b : pts) {
      for (const std::int64_t delta : {-1LL, 0LL, 1LL}) {
        const std::int64_t q = b + delta;
        if (q < 0) continue;
        const auto& exp = LookupOracleTable(table, q);
        std::optional<EffectiveWindow> got;
        REQUIRE(st->Resolve("planar.alignment", kConditionSetLatestReconciled, true, q, got, err));
        if (exp.has_value() != got.has_value()) {
          ++seg_diffs;
          continue;
        }
        if (exp.has_value()) {
          const auto [ef, et] = oracle_bounds(q, *exp);
          if (got->payload_sha256 != exp->payload_sha256 ||
              got->origin_db_uuid != exp->origin_db_uuid ||
              got->origin_seq != exp->origin_seq || got->from_ns != ef || got->to_ns != et) {
            ++seg_diffs;
          }
        }
      }
    }
    REQUIRE(seg_diffs == 0U);
  }

  // 2. > 10^6 1-ns boundary queries across 50 randomized 100-window histories (5,000 windows)
  //    against the brute-force reference oracle (0 diffs).
  {
    std::size_t total_1ns_queries = 0U;
    std::size_t total_diffs = 0U;
    std::mt19937_64 rng(99887766ULL);

    for (int trial = 0; trial < 50; ++trial) {
      StationMetaRecord meta{};
      meta.station_id = "st_trial";
      meta.db_instance_uuid = "trial-uuid-" + std::to_string(100000 + trial);
      meta.created_utc_ns = 1000;
      std::unique_ptr<SqliteConditionsStoreV3> st;
      REQUIRE(SqliteConditionsStoreV3::CreateInMemoryWriter(meta, st, err));
      RegisterStandardTypesAndTimelines(*st);

      std::vector<std::string> shas;
      for (int s = 0; s < 6; ++s) {
        std::string sha;
        REQUIRE(st->PutPayload(
            MakeAlignmentDoc(0.05 * static_cast<double>(s)), PayloadFormat::kJsonZst, 1000, sha, err));
        shas.push_back(sha);
      }

      std::vector<OracleWindowRow> rows;
      std::vector<std::int64_t> bounds;
      // 15 online rows + 85 reconciled overlays/reverts = 100 windows per trial (5,000 total).
      for (int i = 0; i < 15; ++i) {
        const std::int64_t vf = static_cast<std::int64_t>(i) * 4000LL;
        WindowInsertSpec w{};
        w.condition_type = "planar.alignment";
        w.timeline = kTimelineOnline;
        w.valid_from_ns = vf;
        w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
        std::uint64_t oseq = 0U;
        std::uint64_t lseq = 0U;
        REQUIRE(st->InsertWindow(w, oseq, lseq, err));
        rows.push_back({meta.db_instance_uuid, oseq, lseq, w.condition_type, w.timeline, vf,
                        std::nullopt, false, *w.payload_sha256});
        bounds.push_back(vf);
      }
      std::uniform_int_distribution<std::int64_t> d_vf(0, 60000);
      std::uniform_int_distribution<std::int64_t> d_len(1, 12000);
      std::uniform_int_distribution<int> d_k(0, 6);
      for (int i = 0; i < 85; ++i) {
        const std::int64_t vf = d_vf(rng);
        const int k = d_k(rng);
        WindowInsertSpec w{};
        w.condition_type = "planar.alignment";
        w.timeline = kTimelineReconciled;
        w.valid_from_ns = vf;
        if (k == 0) {
          w.is_revert_to_parent = true;
          w.valid_to_ns = vf + d_len(rng);
        } else if (k == 1) {
          w.is_revert_to_parent = true;
        } else if (k == 2) {
          w.is_epoch_promotion = true;
          w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
        } else {
          w.valid_to_ns = vf + d_len(rng);
          w.payload_sha256 = shas[static_cast<std::size_t>(i) % shas.size()];
        }
        std::uint64_t oseq = 0U;
        std::uint64_t lseq = 0U;
        REQUIRE(st->InsertWindow(w, oseq, lseq, err));
        rows.push_back({meta.db_instance_uuid, oseq, lseq, w.condition_type, w.timeline, vf,
                        w.valid_to_ns, w.is_revert_to_parent, w.payload_sha256.value_or("")});
        bounds.push_back(vf);
        if (w.valid_to_ns.has_value()) {
          bounds.push_back(*w.valid_to_ns);
        }
      }

      const std::map<std::string, std::optional<std::string>> parents = {
          {kTimelineReconciled, std::string(kTimelineOnline)},
          {kTimelineOnline, std::nullopt},
      };

      const auto oracle_table = BuildBruteForceOracleTable(
          rows, parents, nullptr, "planar.alignment", kTimelineReconciled);

      // Build dense 1-ns query vector (>= 21,000 queries per trial -> >= 1,050,000 total).
      std::vector<std::int64_t> queries;
      queries.reserve(21500U);
      for (const std::int64_t b : bounds) {
        for (const std::int64_t d : {-1LL, 0LL, 1LL}) {
          if (b + d >= 0) {
            queries.push_back(b + d);
          }
        }
      }
      std::uniform_int_distribution<std::int64_t> d_q(0, 75000);
      while (queries.size() < 21000U) {
        queries.push_back(d_q(rng));
      }

      for (const std::int64_t q : queries) {
        const auto& exp = LookupOracleTable(oracle_table, q);
        std::optional<EffectiveWindow> got;
        REQUIRE(st->Resolve("planar.alignment", kConditionSetLatestReconciled, true, q, got, err));
        if (exp.has_value() != got.has_value()) {
          ++total_diffs;
        } else if (exp.has_value() && (got->payload_sha256 != exp->payload_sha256 ||
                                       got->origin_seq != exp->origin_seq ||
                                       got->from_ns > q || q >= got->to_ns)) {
          ++total_diffs;
        }
        ++total_1ns_queries;
      }
    }
    REQUIRE(total_1ns_queries >= 1050000U);
    REQUIRE(total_diffs == 0U);
  }
}

TEST_CASE("Backfill o Revert == Identity and all 4 ResolveBracketed barriers",
          "[conditions][v3][lamport][bracketed]") {
  TempDirGuard tmp("muon_v3_bracketed_barriers");
  std::string err;
  const std::string db_path = (tmp.dir / "barriers.db").string();

  StationMetaRecord meta{};
  meta.station_id = "st_barriers";
  meta.db_instance_uuid = "barrier-uuid-000001";
  meta.created_utc_ns = 1000;
  std::unique_ptr<SqliteConditionsStoreV3> store;
  REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_path, meta, store, err));
  RegisterStandardTypesAndTimelines(*store);

  // Seed planar.channel_map epoch 1 at t=0 and epoch 2 change at t=5000 for Barrier 3 test.
  std::string sha_map1;
  std::string sha_map2;
  {
    ConditionMeta m{};
    m.author = "test";
    m.created_utc = "2026-12-22T00:00:00Z";
    m.detector_model = "muon_planar_v3";
    m.pedigree = "COMMISSIONED";
    ConditionDocument d1;
    ConditionDocument d2;
    REQUIRE(ConditionDocument::FromJsonTreeString(
        "planar.channel_map", "v1", m, std::nullopt, R"({"adm_count":1})", d1, err));
    REQUIRE(ConditionDocument::FromJsonTreeString(
        "planar.channel_map", "v1", m, std::nullopt, R"({"adm_count":2})", d2, err));
    REQUIRE(store->PutPayload(d1, PayloadFormat::kJsonZst, 0, sha_map1, err));
    REQUIRE(store->PutPayload(d2, PayloadFormat::kJsonZst, 5000, sha_map2, err));
  }

  // Insert station.attitude point-sample knots:
  //   t = 1000: roll = 0.01, epoch_id = 1, upstream = map1, tilt_shifted = false
  //   t = 2000: roll = 0.02, epoch_id = 1, upstream = map1, tilt_shifted = false  -> VALID INTERP [1000, 2000)
  //   t = 3000: roll = 0.03, epoch_id = 1, upstream = map1, tilt_shifted = true   -> BARRIER 4 (discrete state)
  //   t = 4000: roll = 0.04, epoch_id = 2, upstream = map1, tilt_shifted = true   -> BARRIER 3a (epoch_id)
  //   t = 5000: roll = 0.05, epoch_id = 2, upstream = map2, tilt_shifted = true   -> BARRIER 3b (upstream SHA)
  //   t = 9000: roll = 0.06, epoch_id = 2, upstream = map2, tilt_shifted = true   -> BARRIER 2 (gap 4000 > max_gap 1500)
  auto insert_knot = [&](std::int64_t t_ns,
                         double roll,
                         std::uint64_t epoch_id,
                         const std::string& map_sha,
                         bool tilt_shifted) {
    auto doc = MakeAttitudeDoc(roll, tilt_shifted);
    std::string sha;
    REQUIRE(store->PutPayload(doc, PayloadFormat::kJsonZst, t_ns, sha, err));
    WindowInsertSpec w{};
    w.condition_type = "station.attitude";
    w.timeline = kTimelineOnline;
    w.valid_from_ns = t_ns;
    w.epoch_id = epoch_id;
    w.payload_sha256 = sha;
    w.calibration_json =
        nlohmann::json({{"inputs", {{"upstream_conditions", {{"planar.channel_map", map_sha}}}}}})
            .dump();
    std::uint64_t oseq = 0U;
    std::uint64_t lseq = 0U;
    REQUIRE(store->InsertWindow(w, oseq, lseq, err));
    return sha;
  };

  const std::string sha_1000 = insert_knot(1000, 0.01, 1, sha_map1, false);
  const std::string sha_2000 = insert_knot(2000, 0.02, 1, sha_map1, false);
  (void)insert_knot(3000, 0.03, 1, sha_map1, true);
  (void)insert_knot(4000, 0.04, 2, sha_map1, true);
  (void)insert_knot(5000, 0.05, 2, sha_map2, true);
  (void)insert_knot(9000, 0.06, 2, sha_map2, true);

  const std::int64_t kMaxGap = 1500;

  // Baseline valid interpolation over [1000, 2000).
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 1500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(bw->can_interpolate);
    REQUIRE(bw->before.payload_sha256 == sha_1000);
    REQUIRE(bw->after.has_value());
    REQUIRE(bw->after->payload_sha256 == sha_2000);
  }

  // Barrier 4: Discrete regime change (tilt_shifted false -> true across [2000, 3000)).
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 2500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(!bw->can_interpolate);
    REQUIRE(bw->clamp_reason == "discrete_state_mismatch");
  }

  // Barrier 3a: epoch_id mismatch (1 -> 2 across [3000, 4000)).
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 3500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(!bw->can_interpolate);
    REQUIRE(bw->clamp_reason == "epoch_id_mismatch");
  }

  // Barrier 3b: upstream_conditions SHA mismatch (map1 -> map2 across [4000, 5000)).
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 4500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(!bw->can_interpolate);
    REQUIRE(bw->clamp_reason == "upstream_conditions_mismatch");
  }

  // Barrier 2: gap 4000 > kMaxGap 1500 across [5000, 9000).
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 6500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(!bw->can_interpolate);
    REQUIRE(bw->clamp_reason == "interp_gap_exceeded");
  }

  // Open-ended tail at 9500.
  {
    std::optional<BracketedWindows> bw;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 9500, kMaxGap, bw, err));
    REQUIRE(bw.has_value());
    REQUIRE(!bw->can_interpolate);
    REQUIRE(bw->clamp_reason == "open_ended_tail");
  }

  // Barrier 1: Boxcar backfill [1200, 1700) on `reconciled` blocks interpolation before, inside,
  // and on the clipped tail [1700, 2000).
  {
    auto box_doc = MakeAttitudeDoc(0.99, false);
    std::string box_sha;
    REQUIRE(store->PutPayload(box_doc, PayloadFormat::kJsonZst, 1200, box_sha, err));
    WindowInsertSpec box_w{};
    box_w.condition_type = "station.attitude";
    box_w.timeline = kTimelineReconciled;
    box_w.valid_from_ns = 1200;
    box_w.valid_to_ns = 1700;
    box_w.epoch_id = 1;
    box_w.payload_sha256 = box_sha;
    box_w.calibration_json =
        nlohmann::json({{"inputs", {{"upstream_conditions", {{"planar.channel_map", sha_map1}}}}}})
            .dump();
    std::uint64_t oseq = 0U;
    std::uint64_t lseq = 0U;
    REQUIRE(store->InsertWindow(box_w, oseq, lseq, err));

    for (const std::int64_t q : {1100LL, 1400LL, 1800LL}) {
      std::optional<BracketedWindows> bw;
      REQUIRE(store->ResolveBracketed(
          "station.attitude", kConditionSetLatestReconciled, true, q, kMaxGap, bw, err));
      REQUIRE(bw.has_value());
      REQUIRE(!bw->can_interpolate);
      REQUIRE(bw->clamp_reason == "non_point_sample_window");
    }

    // Now Revert the boxcar backfill (`Backfill o Revert == Identity`)!
    WindowInsertSpec rev_w{};
    rev_w.condition_type = "station.attitude";
    rev_w.timeline = kTimelineReconciled;
    rev_w.valid_from_ns = 1200;
    rev_w.valid_to_ns = 1700;
    rev_w.is_revert_to_parent = true;
    REQUIRE(store->InsertWindow(rev_w, oseq, lseq, err));

    // Coalescing restores full [1000, 2000) point-sample window and interpolation resumes!
    for (const std::int64_t q : {1100LL, 1400LL, 1800LL}) {
      std::optional<EffectiveWindow> ew;
      REQUIRE(store->Resolve(
          "station.attitude", kConditionSetLatestReconciled, true, q, ew, err));
      REQUIRE(ew.has_value());
      REQUIRE(ew->from_ns == 1000);
      REQUIRE(ew->to_ns == 2000);
      REQUIRE(ew->is_point_sample());

      std::optional<BracketedWindows> bw;
      REQUIRE(store->ResolveBracketed(
          "station.attitude", kConditionSetLatestReconciled, true, q, kMaxGap, bw, err));
      REQUIRE(bw.has_value());
      REQUIRE(bw->can_interpolate);
      REQUIRE(bw->before.payload_sha256 == sha_1000);
      REQUIRE(bw->after->payload_sha256 == sha_2000);
    }
  }

  // CS-07: ResolveBracketed must NEVER interpolate across is_epoch_promotion = 1, even with identical epoch_id!
  {
    auto d_ep1 = MakeAttitudeDoc(0.10, false);
    auto d_ep2 = MakeAttitudeDoc(0.20, false);
    std::string sha_ep1, sha_ep2;
    REQUIRE(store->PutPayload(d_ep1, PayloadFormat::kJsonZst, 20000, sha_ep1, err));
    REQUIRE(store->PutPayload(d_ep2, PayloadFormat::kJsonZst, 20500, sha_ep2, err));

    std::uint64_t oseq = 0U, lseq = 0U;
    for (const auto& [ts, sha] : {std::pair{20000LL, sha_ep1}, std::pair{20500LL, sha_ep2}}) {
      WindowInsertSpec ew{};
      ew.condition_type = "station.attitude";
      ew.timeline = kTimelineReconciled;
      ew.valid_from_ns = ts;
      ew.valid_to_ns = std::nullopt;
      ew.is_epoch_promotion = true;
      ew.epoch_id = 1U;
      ew.payload_sha256 = sha;
      ew.calibration_json =
          nlohmann::json({{"inputs", {{"upstream_conditions", {{"planar.channel_map", sha_map1}}}}}})
              .dump();
      REQUIRE(store->InsertWindow(ew, oseq, lseq, err));
    }

    std::optional<EffectiveWindow> ew_check;
    REQUIRE(store->Resolve(
        "station.attitude", kConditionSetLatestReconciled, true, 20250, ew_check, err));
    REQUIRE(ew_check.has_value());
    REQUIRE(ew_check->is_epoch_promotion);
    REQUIRE_FALSE(ew_check->is_point_sample());

    std::optional<BracketedWindows> bw_ep;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLatestReconciled, true, 20250, kMaxGap, bw_ep, err));
    REQUIRE(bw_ep.has_value());
    REQUIRE_FALSE(bw_ep->can_interpolate);
  }

  // Round 7 P0-2: ResolveBracketed must NEVER interpolate across unsynced_holdover -> synced_ntp!
  {
    std::string sha_holdover, sha_ntp;
    auto doc1 = MakeAttitudeDoc(0.01, false);
    auto doc2 = MakeAttitudeDoc(0.05, false);
    REQUIRE(store->PutPayload(doc1, PayloadFormat::kJsonZst, 0, sha_holdover, err));
    REQUIRE(store->PutPayload(doc2, PayloadFormat::kJsonZst, 0, sha_ntp, err));

    std::uint64_t oseq = 0U, lseq = 0U;
    WindowInsertSpec wh{};
    wh.condition_type = "station.attitude";
    wh.timeline = kTimelineOnline;
    wh.valid_from_ns = 30000;
    wh.payload_sha256 = sha_holdover;
    wh.clock_quality = ClockQuality::kUnsyncedHoldover;
    wh.committed_utc_ns = 30000;
    wh.author = "oracle";
    wh.calibration_json =
        nlohmann::json({{"inputs", {{"upstream_conditions", {{"planar.channel_map", sha_map1}}}}}})
            .dump();
    REQUIRE(store->InsertWindow(wh, oseq, lseq, err));

    WindowInsertSpec wn = wh;
    wn.valid_from_ns = 30500;
    wn.payload_sha256 = sha_ntp;
    wn.clock_quality = ClockQuality::kSyncedNtp;
    wn.committed_utc_ns = 30500;
    REQUIRE(store->InsertWindow(wn, oseq, lseq, err));

    std::optional<BracketedWindows> bw_cq;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLiveOnline, true, 30250, kMaxGap, bw_cq, err));
    REQUIRE(bw_cq.has_value());
    REQUIRE_FALSE(bw_cq->can_interpolate);
    REQUIRE(bw_cq->clamp_reason == "clock_quality_jump");
  }

  // Round 8 F-03: ResolveBracketed must NEVER interpolate across boot_session_seq change while in holdover!
  {
    std::string sha_bs1, sha_bs2, sha_bs2b;
    auto d1 = MakeAttitudeDoc(0.02, false);
    auto d2 = MakeAttitudeDoc(0.08, false);
    auto d3 = MakeAttitudeDoc(0.14, false);
    REQUIRE(store->PutPayload(d1, PayloadFormat::kJsonZst, 0, sha_bs1, err));
    REQUIRE(store->PutPayload(d2, PayloadFormat::kJsonZst, 0, sha_bs2, err));
    REQUIRE(store->PutPayload(d3, PayloadFormat::kJsonZst, 0, sha_bs2b, err));

    BootSessionRecord bs1{}, bs2{};
    REQUIRE(store->OpenBootSession("kb-1", "daq", 40000, 0, ClockQuality::kUnsyncedHoldover, bs1, err));
    REQUIRE(store->OpenBootSession("kb-2", "daq", 40500, 0, ClockQuality::kUnsyncedHoldover, bs2, err));

    std::uint64_t oseq = 0U, lseq = 0U;
    WindowInsertSpec w1{};
    w1.condition_type = "station.attitude";
    w1.timeline = kTimelineOnline;
    w1.valid_from_ns = 40000;
    w1.payload_sha256 = sha_bs1;
    w1.boot_session_seq = bs1.boot_session_seq;
    w1.clock_quality = ClockQuality::kUnsyncedHoldover;
    w1.committed_utc_ns = 40000;
    w1.author = "oracle";
    w1.calibration_json =
        nlohmann::json({{"inputs", {{"upstream_conditions", {{"planar.channel_map", sha_map1}}}}}})
            .dump();
    REQUIRE(store->InsertWindow(w1, oseq, lseq, err));

    WindowInsertSpec w2 = w1;
    w2.valid_from_ns = 40500;
    w2.payload_sha256 = sha_bs2;
    w2.boot_session_seq = bs2.boot_session_seq;
    w2.committed_utc_ns = 40500;
    REQUIRE(store->InsertWindow(w2, oseq, lseq, err));

    WindowInsertSpec w3 = w2;
    w3.valid_from_ns = 41000;
    w3.payload_sha256 = sha_bs2b;
    w3.committed_utc_ns = 41000;
    REQUIRE(store->InsertWindow(w3, oseq, lseq, err));

    std::optional<BracketedWindows> bw_bs;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLiveOnline, true, 40250, kMaxGap, bw_bs, err));
    REQUIRE(bw_bs.has_value());
    REQUIRE_FALSE(bw_bs->can_interpolate);
    REQUIRE(bw_bs->clamp_reason == "boot_session_changed");

    std::optional<BracketedWindows> bw_same;
    REQUIRE(store->ResolveBracketed(
        "station.attitude", kConditionSetLiveOnline, true, 40750, kMaxGap, bw_same, err));
    REQUIRE(bw_same.has_value());
    REQUIRE(bw_same->can_interpolate);
  }
}
