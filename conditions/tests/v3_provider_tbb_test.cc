#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <tbb/parallel_for.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/inspector_editor.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/conditions/v3/store.hh"

#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
struct ArrowSchema {
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;
  void (*release)(struct ArrowSchema*);
  void* private_data;
};

struct ArrowArray {
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;
  void (*release)(struct ArrowArray*);
  void* private_data;
};
#endif

using namespace muon::conditions::v3;
using Catch::Matchers::WithinAbs;

namespace {

ConditionMeta MakeMeta() {
  ConditionMeta m{};
  m.author = "ProviderTester";
  m.created_utc = "2026-12-22T08:00:00Z";
  m.detector_model = "mm-planar-3c6v-400";
  m.pedigree = "CALIBRATED";
  return m;
}

class MockConditionsStore final : public IConditionsStore {
 public:
  struct Entry {
    EffectiveWindow win;
    ConditionDocument doc;
  };

  void AddWindow(std::string ctype,
                 std::string timeline,
                 std::int64_t from_ns,
                 std::int64_t to_ns,
                 std::optional<std::int64_t> raw_to_ns,
                 const ConditionDocument& doc,
                 std::uint64_t epoch_id = 1U) {
    std::lock_guard<std::mutex> lk(mu_);
    std::string sha, err;
    REQUIRE(doc.ComputeParamsCanonicalSha256(sha, err));

    EffectiveWindow w{};
    w.condition_type = ctype;
    w.timeline = timeline;
    w.payload_sha256 = sha;
    w.schema_id = doc.schema_id();
    w.origin_db_uuid = "mock-uuid-0000-0000-000000000001";
    w.origin_seq = ++seq_;
    w.logical_seq = seq_;
    w.epoch_id = epoch_id;
    w.from_ns = from_ns;
    w.to_ns = to_ns;
    w.raw_valid_from_ns = from_ns;
    w.raw_valid_to_ns = raw_to_ns;

    docs_[sha] = doc;
    windows_[ctype].push_back(Entry{std::move(w), doc});
    registered_types_.insert(ctype);
  }

  void BumpDataVersion() {
    data_version_.fetch_add(1, std::memory_order_acq_rel);
  }

  bool IsOpen() const noexcept override { return true; }
  bool IsReadOnly() const noexcept override { return true; }
  std::int64_t DataVersion() const noexcept override {
    return data_version_.load(std::memory_order_acquire);
  }

  bool ReadStationMeta(StationMetaRecord& out, std::string&) const override {
    out.station_id = "mock-station";
    return true;
  }
  bool ReadBundleMeta(std::optional<BundleMetaRecord>& out, std::string&) const override {
    out.reset();
    return true;
  }
  bool ListRegisteredTypes(std::vector<ConditionTypeTraits>& out, std::string&) const override {
    std::lock_guard<std::mutex> lk(mu_);
    out.clear();
    const auto& reg = ConditionTypeRegistry::Instance();
    for (const auto& t : registered_types_) {
      if (const auto c = reg.FindCodec(t)) out.push_back(c->Traits());
    }
    return true;
  }
  bool ListTimelines(std::string_view, std::vector<TimelineRecord>& out, std::string&) const override {
    out.clear();
    return true;
  }
  bool ListConditionSets(std::vector<ConditionSetRecord>& out, std::string&) const override {
    out.clear();
    return true;
  }
  bool GetConditionSet(std::string_view cs, ConditionSetRecord& out, std::string&) const override {
    std::lock_guard<std::mutex> lk(mu_);
    out = ConditionSetRecord{};
    out.condition_set = std::string(cs);
    for (const auto& t : registered_types_) {
      out.members[t] = (cs == kConditionSetLiveOnline) ? kTimelineOnline : kTimelineReconciled;
    }
    return true;
  }
  bool ListPromotions(std::size_t, std::vector<PromotionRecord>& out, std::string&) const override {
    out.clear();
    return true;
  }
  bool ListWindowsInRange(std::string_view condition_type,
                          std::string_view timeline,
                          std::int64_t from_ns,
                          std::int64_t to_ns,
                          const std::map<std::string, std::uint64_t>*,
                          std::vector<EffectiveWindow>& out,
                          std::string&) const override {
    std::lock_guard<std::mutex> lk(mu_);
    out.clear();
    const auto it = windows_.find(std::string(condition_type));
    if (it == windows_.end()) return true;
    for (const auto& e : it->second) {
      if (e.win.timeline == timeline && e.win.to_ns > from_ns && e.win.from_ns < to_ns) {
        out.push_back(e.win);
      }
    }
    return true;
  }

  bool Resolve(std::string_view condition_type,
               std::string_view timeline_or_set,
               bool is_condition_set,
               std::int64_t utc_ns,
               std::optional<EffectiveWindow>& out,
               std::string&) const override {
    std::lock_guard<std::mutex> lk(mu_);
    out.reset();
    const auto it = windows_.find(std::string(condition_type));
    if (it == windows_.end()) return true;

    const std::string target_tl =
        is_condition_set
            ? ((timeline_or_set == kConditionSetLiveOnline) ? kTimelineOnline
                                                            : kTimelineReconciled)
            : std::string(timeline_or_set);

    const EffectiveWindow* best = nullptr;
    for (const auto& e : it->second) {
      if (e.win.timeline != target_tl && is_condition_set) {
        // Allow fallback to any matching window if only one timeline was populated in mock
        if (e.win.timeline != kTimelineOnline && e.win.timeline != kTimelineReconciled) continue;
      } else if (!is_condition_set && e.win.timeline != target_tl) {
        continue;
      }
      if (e.win.from_ns <= utc_ns && utc_ns < e.win.to_ns) {
        if (best == nullptr || e.win.logical_seq > best->logical_seq) {
          best = &e.win;
        }
      }
    }
    if (best != nullptr) out = *best;
    return true;
  }

  bool ResolveBracketed(std::string_view condition_type,
                        std::string_view timeline_or_set,
                        bool is_condition_set,
                        std::int64_t utc_ns,
                        std::int64_t max_interp_gap_ns,
                        std::optional<BracketedWindows>& out,
                        std::string& err) const override {
    out.reset();
    std::optional<EffectiveWindow> cur;
    if (!Resolve(condition_type, timeline_or_set, is_condition_set, utc_ns, cur, err) ||
        !cur.has_value()) {
      return true;
    }
    BracketedWindows bw{};
    bw.before = *cur;
    if (cur->is_point_sample() && cur->to_ns < kOpenEndedValidToNs) {
      std::optional<EffectiveWindow> nxt;
      if (Resolve(condition_type, timeline_or_set, is_condition_set, cur->to_ns, nxt, err) &&
          nxt.has_value() && nxt->is_point_sample()) {
        const std::int64_t dt = nxt->from_ns - cur->from_ns;
        if (dt > 0 && (max_interp_gap_ns <= 0 || dt <= max_interp_gap_ns) &&
            nxt->epoch_id == cur->epoch_id) {
          bw.after = *nxt;
          bw.can_interpolate = true;
        }
      }
    }
    out = std::move(bw);
    return true;
  }

  bool LoadDocument(std::string_view payload_sha256,
                    std::string_view,
                    ConditionDocument& doc_out,
                    std::string& error_out) const override {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = docs_.find(std::string(payload_sha256));
    if (it == docs_.end()) {
      error_out = "mock doc not found: " + std::string(payload_sha256);
      return false;
    }
    doc_out = it->second;
    return true;
  }

  bool GetPayloadInfo(std::string_view, StoredPayloadInfo&, std::string&) const override {
    return false;
  }
  bool ReadBootSessions(std::vector<BootSessionRecord>&, std::string&) const override {
    return true;
  }
  bool ReadClockAnchors(std::string_view, std::uint64_t, std::vector<ClockAnchorRecord>&,
                        std::string&) const override {
    return true;
  }
  bool VerifyIntegrity(std::string& detail_out) const override {
    detail_out = "ok";
    return true;
  }

 private:
  mutable std::mutex mu_{};
  std::atomic<std::int64_t> data_version_{1};
  std::uint64_t seq_{0U};
  std::set<std::string> registered_types_{};
  std::map<std::string, std::vector<Entry>> windows_{};
  std::map<std::string, ConditionDocument> docs_{};
};

}  // namespace

TEST_CASE("ConditionsBinding TOML validation and discrete bracketed_interp fail-fast",
          "[v3][provider][binding]") {
  RegisterBuiltinConditionTypes();

  const std::string valid_toml = R"toml(
[conditions.sources.base]
db = "/tmp/conditions.db"

[conditions.defaults]
source = "base"
set = "LATEST_RECONCILED"
eval_mode = "bracketed_interp"
missing_policy = "fail_fast"

[conditions.bindings]
"gas.operating_state" = { source = "base", eval_mode = "bracketed_interp", max_interp_gap_s = 3600.0 }
"station.context" = "base"
)toml";

  ConditionsBindingConfig cfg{};
  std::string err;
  REQUIRE(ParseConditionsBindingToml(valid_toml, cfg, err));
  CHECK(cfg.spec.defaults.eval_mode == ConditionsEvalMode::kBracketedInterp);

  // Requesting bracketed_interp explicitly on a kDiscreteStep type MUST fail fast!
  const std::string bad_interp_toml = R"toml(
[conditions.sources.base]
db = "/tmp/conditions.db"

[conditions.bindings]
"station.context" = { source = "base", eval_mode = "bracketed_interp" }
)toml";

  ConditionsBindingConfig bad_cfg{};
  REQUIRE(ParseConditionsBindingToml(bad_interp_toml, bad_cfg, err));
  auto mock = std::make_shared<MockConditionsStore>();
  std::unique_ptr<ConditionsProvider> prov;
  CHECK_FALSE(ConditionsProvider::OpenFromStores(bad_cfg, mock, nullptr, prov, err));
}

TEST_CASE("Three-tier precedence P3 > P2 > P1, 4-epoch LRU, ProbeNow, and TBB concurrent swap",
          "[v3][provider][tbb]") {
  RegisterBuiltinConditionTypes();
  auto& reg = ConditionTypeRegistry::Instance();
  const auto gas_codec = reg.FindCodec(GasOperatingState::kTypeId);
  const auto ped_codec = reg.FindCodec(PlanarPedestal::kTypeId);
  const auto ctx_codec = reg.FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ped_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);

  auto base = std::make_shared<MockConditionsStore>();
  auto overlay = std::make_shared<MockConditionsStore>();

  // Populate 6 distinct gas epochs [0..600s) as point-sample knots for linear interpolation.
  for (int i = 0; i < 6; ++i) {
    GasOperatingState g{};
    g.box_temp_c = 20.0 + static_cast<double>(i) * 2.0;
    g.ambient_baro_kpa = 101.325;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument doc;
    std::string err;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    const std::int64_t t0 = static_cast<std::int64_t>(i) * 100LL * 1000000000LL;
    const std::int64_t t1 = (i < 5) ? (t0 + 100LL * 1000000000LL) : kOpenEndedValidToNs;
    base->AddWindow(GasOperatingState::kTypeId, kTimelineReconciled, t0, t1, std::nullopt, doc, 1U);
  }

  // Base pedestal in Tier P1 + candidate overlay in Tier P2 over [100s, 300s)
  {
    PlanarPedestal p_base{};
    p_base.entries.push_back(PlanarPedestalEntry{0, 0, 0, 500.0, 3.0, "ok"});
    ConditionDocument d_base;
    std::string err;
    REQUIRE(ped_codec->Decompile(&p_base, MakeMeta(), d_base, err));
    base->AddWindow(PlanarPedestal::kTypeId, kTimelineReconciled, 0, kOpenEndedValidToNs,
                    kOpenEndedValidToNs, d_base, 1U);

    PlanarPedestal p_ovl{};
    p_ovl.entries.push_back(PlanarPedestalEntry{0, 0, 0, 555.0, 2.0, "ok"});
    ConditionDocument d_ovl;
    REQUIRE(ped_codec->Decompile(&p_ovl, MakeMeta(), d_ovl, err));
    overlay->AddWindow(PlanarPedestal::kTypeId, kTimelineReconciled, 100LL * 1000000000LL,
                       300LL * 1000000000LL, 300LL * 1000000000LL, d_ovl, 1U);
  }

  // Base station.context + Tier P3 CLI override
  {
    StationContext ctx_base{};
    ctx_base.regime_label = "BASE";
    ConditionDocument d_ctx;
    std::string err;
    REQUIRE(ctx_codec->Decompile(&ctx_base, MakeMeta(), d_ctx, err));
    base->AddWindow(StationContext::kTypeId, kTimelineReconciled, 0, kOpenEndedValidToNs,
                    kOpenEndedValidToNs, d_ctx, 1U);
  }

  ConditionsBindingConfig cfg{};
  cfg.station_id = "test-station";
  cfg.run_id = "run_001";
  cfg.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
  cfg.cli_overrides.push_back(
      R"(station.context={"noise_level":"elevated","motion_state":"stationary","regime_label":"P3_OVERRIDE","origin_tier":"commissioned_default"})");

  std::unique_ptr<ConditionsProvider> prov;
  std::string err;
  REQUIRE(ConditionsProvider::OpenFromStores(cfg, base, overlay, prov, err));

  // Query at t = 150s (midpoint between gas 22.0 and 24.0 -> 23.0; pedestal from P2=555.0; ctx from P3)
  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(150LL * 1000000000LL, slice, err));
  const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);
  const auto ped_slot = prov->ResolveSlot(PlanarPedestal::kTypeId);
  const auto ctx_slot = prov->ResolveSlot(StationContext::kTypeId);

  const auto gas_r2 = slice->Get<GasOperatingState>(gas_slot);
  const auto ped_r2 = slice->Get<PlanarPedestal>(ped_slot);
  const auto ctx_r2 = slice->Get<StationContext>(ctx_slot);
  REQUIRE(gas_r2 != nullptr);
  REQUIRE(ped_r2 != nullptr);
  REQUIRE(ctx_r2 != nullptr);
  CHECK_THAT(gas_r2->box_temp_c, WithinAbs(23.0, 1e-9));
  CHECK_THAT(ped_r2->entries[0].mean_adc, WithinAbs(555.0, 1e-9));
  CHECK(ctx_r2->regime_label == "P3_OVERRIDE");

  // Verify receipt authority_status & overridden_store_window
  ConditionsReceipt receipt;
  REQUIRE(prov->ExplainReceipt(150LL * 1000000000LL, receipt, err));
  bool saw_p1 = false, saw_p2 = false, saw_p3 = false;
  for (const auto& e : receipt.entries) {
    if (e.condition_type == GasOperatingState::kTypeId) {
      saw_p1 = (e.authority_status == AuthorityStatus::kAuthoritativeStore);
    } else if (e.condition_type == PlanarPedestal::kTypeId) {
      saw_p2 = (e.authority_status == AuthorityStatus::kCandidateOverlay &&
                e.overridden_store_window.has_value());
    } else if (e.condition_type == StationContext::kTypeId) {
      saw_p3 = (e.authority_status == AuthorityStatus::kEphemeralOverride &&
                e.overridden_store_window.has_value());
    }
  }
  CHECK(saw_p1);
  CHECK(saw_p2);
  CHECK(saw_p3);

  // Verify 4-epoch R2 LRU cap across 6 distinct epoch queries
  for (int i = 0; i < 6; ++i) {
    std::shared_ptr<const ConditionsSlice> s;
    REQUIRE(prov->AcquireSlice(static_cast<std::int64_t>(i) * 100LL * 1000000000LL + 10LL, s,
                               err));
  }
  CHECK(prov->cached_epoch_count() <= 4U);

  // 4-thread TBB concurrent stress test across epoch boundaries (TSan/ASan check)
  tbb::parallel_for(0, 400, [&](int idx) {
    const std::int64_t ts =
        (static_cast<std::int64_t>(idx % 5) * 100LL + 25LL) * 1000000000LL;
    std::shared_ptr<const ConditionsSlice> s;
    std::string terr;
    REQUIRE(prov->AcquireSlice(ts, s, terr));
    const auto gr2 = s->Get<GasOperatingState>(gas_slot);
    REQUIRE(gr2 != nullptr);
    CHECK(gr2->box_temp_c >= 20.0);
  });

  // Live WAL watch cooldown <= 4 Hz + ProbeNow immediate invalidation
  ConditionsBindingConfig live_cfg{};
  live_cfg.mode = ConditionsRuntimeMode::kLiveWalWatch;
  live_cfg.live_lock_to_online = true;
  auto live_base = std::make_shared<MockConditionsStore>();
  {
    StationContext c1{};
    c1.regime_label = "ONLINE_1";
    ConditionDocument d1;
    REQUIRE(ctx_codec->Decompile(&c1, MakeMeta(), d1, err));
    live_base->AddWindow(StationContext::kTypeId, kTimelineOnline, 0, kOpenEndedValidToNs,
                         std::nullopt, d1, 1U);
  }
  std::unique_ptr<ConditionsProvider> live_prov;
  REQUIRE(ConditionsProvider::OpenFromStores(live_cfg, live_base, nullptr, live_prov, err));
  std::shared_ptr<const ConditionsSlice> s_live;
  REQUIRE(live_prov->AcquireSlice(10LL * 1000000000LL, s_live, err));
  CHECK(s_live->Get<StationContext>(ctx_slot)->regime_label == "ONLINE_1");

  // Append ONLINE_2 and bump DataVersion; within 250 ms cooldown it stays cached until ProbeNow().
  {
    StationContext c2{};
    c2.regime_label = "ONLINE_2";
    ConditionDocument d2;
    REQUIRE(ctx_codec->Decompile(&c2, MakeMeta(), d2, err));
    live_base->AddWindow(StationContext::kTypeId, kTimelineOnline, 5LL * 1000000000LL,
                         kOpenEndedValidToNs, std::nullopt, d2, 1U);
    live_base->BumpDataVersion();
  }
  REQUIRE(live_prov->AcquireSlice(10LL * 1000000000LL, s_live, err));
  CHECK(s_live->Get<StationContext>(ctx_slot)->regime_label == "ONLINE_1");

  REQUIRE(live_prov->ProbeNow(err));
  REQUIRE(live_prov->AcquireSlice(10LL * 1000000000LL, s_live, err));
  CHECK(s_live->Get<StationContext>(ctx_slot)->regime_label == "ONLINE_2");
}

TEST_CASE("Std::thread 4-thread concurrent AcquireSlice, ProbeNow, ExplainReceipt, and Arrow capsule",
          "[v3][provider][stdthread]") {
  RegisterBuiltinConditionTypes();
  auto& reg = ConditionTypeRegistry::Instance();
  const auto gas_codec = reg.FindCodec(GasOperatingState::kTypeId);
  const auto ped_codec = reg.FindCodec(PlanarPedestal::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ped_codec != nullptr);

  auto store = std::make_shared<MockConditionsStore>();
  for (int i = 0; i < 6; ++i) {
    GasOperatingState g{};
    g.box_temp_c = 20.0 + static_cast<double>(i);
    g.ambient_baro_kpa = 101.325;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument gdoc;
    std::string err;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), gdoc, err));
    const std::int64_t t0 = static_cast<std::int64_t>(i) * 100LL * 1000000000LL;
    const std::int64_t t1 = (i < 5) ? (t0 + 100LL * 1000000000LL) : kOpenEndedValidToNs;
    store->AddWindow(GasOperatingState::kTypeId, kTimelineOnline, t0, t1, std::nullopt, gdoc, 1U);
  }

  PlanarPedestal ped{};
  ped.entries.push_back(PlanarPedestalEntry{0, 0, 0, 512.25, 3.5, "ok"});
  ped.entries.push_back(PlanarPedestalEntry{0, 0, 1, 520.75, 4.0, "ok"});
  ConditionDocument ped_doc;
  std::string err;
  REQUIRE(ped_codec->Decompile(&ped, MakeMeta(), ped_doc, err));
  store->AddWindow(PlanarPedestal::kTypeId, kTimelineOnline, 0, kOpenEndedValidToNs,
                   kOpenEndedValidToNs, ped_doc, 1U);

  ConditionsBindingConfig cfg{};
  cfg.station_id = "tsan-station";
  cfg.run_id = "tsan-run";
  cfg.mode = ConditionsRuntimeMode::kLiveWalWatch;
  cfg.live_lock_to_online = true;
  cfg.spec.defaults.condition_set = kConditionSetLiveOnline;

  std::unique_ptr<ConditionsProvider> prov;
  REQUIRE(ConditionsProvider::OpenFromStores(cfg, store, nullptr, prov, err));
  const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);
  const auto ped_slot = prov->ResolveSlot(PlanarPedestal::kTypeId);

  constexpr int kThreads = 4;
  constexpr int kIters = 100;
  std::atomic<bool> all_ok{true};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (int tid = 0; tid < kThreads; ++tid) {
    threads.emplace_back([&, tid]() {
      for (int it = 0; it < kIters; ++it) {
        const std::int64_t ts =
            (static_cast<std::int64_t>((tid * 37 + it) % 6) * 100LL + 10LL) * 1000000000LL;
        std::string terr;
        std::shared_ptr<const ConditionsSlice> slice;
        if (!prov->AcquireSlice(ts, slice, terr) || !slice) {
          all_ok.store(false, std::memory_order_relaxed);
          return;
        }
        const auto g = slice->Get<GasOperatingState>(gas_slot);
        const auto p = slice->Get<PlanarPedestal>(ped_slot);
        if (!g || g->box_temp_c < 20.0 || !p || p->entries.size() != 2U) {
          all_ok.store(false, std::memory_order_relaxed);
          return;
        }

        if ((it % 10) == 0) {
          if (tid == 0) {
            store->BumpDataVersion();
          }
          if (!prov->ProbeNow(terr)) {
            all_ok.store(false, std::memory_order_relaxed);
            return;
          }
        }

        ConditionsReceipt receipt{};
        if (!prov->ExplainReceipt(ts, receipt, terr) || receipt.entries.size() < 2U) {
          all_ok.store(false, std::memory_order_relaxed);
          return;
        }

        ArrowSchema exp_schema{};
        ArrowArray exp_array{};
        {
          ConditionDocument local_copy = ped_doc;
          if (!local_copy.ExportArrowCData(&exp_schema, &exp_array, terr)) {
            all_ok.store(false, std::memory_order_relaxed);
            return;
          }
        }
        if (exp_schema.release == nullptr || exp_array.release == nullptr ||
            exp_array.length != 2 || exp_array.n_children < 4 ||
            exp_array.children[3] == nullptr || exp_array.children[3]->buffers[1] == nullptr) {
          if (exp_array.release) exp_array.release(&exp_array);
          if (exp_schema.release) exp_schema.release(&exp_schema);
          all_ok.store(false, std::memory_order_relaxed);
          return;
        }
        const auto* means = static_cast<const double*>(exp_array.children[3]->buffers[1]);
        if (means[0] != 512.25 || means[1] != 520.75) {
          all_ok.store(false, std::memory_order_relaxed);
        }
        exp_array.release(&exp_array);
        exp_schema.release(&exp_schema);
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }
  REQUIRE(all_ok.load(std::memory_order_acquire));
}

TEST_CASE("ConditionsProvider pre_iov_grace_s slice upper bound and LRU cache isolation",
          "[v3][provider][pre_iov_grace]") {
  RegisterBuiltinConditionTypes();

  const std::int64_t kT0 = 100LL * 1'000'000'000LL;
  const std::int64_t kTPre = 90LL * 1'000'000'000LL;
  const std::int64_t kTPre2 = 92LL * 1'000'000'000LL;

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);
  GasOperatingState g{};
  g.box_temp_c = 22.5;
  g.ambient_baro_kpa = 101.2;
  g.chamber_mesh_hv_v = {530.0};
  g.chamber_mesh_current_na = {10.0};
  g.hv_state = "on";
  ConditionDocument gas_doc;
  std::string err;
  REQUIRE(gas_codec->Decompile(&g, MakeMeta(), gas_doc, err));

  auto store = std::make_shared<MockConditionsStore>();
  store->AddWindow(GasOperatingState::kTypeId, kTimelineOnline, kT0, kOpenEndedValidToNs,
                   std::nullopt, gas_doc);

  ConditionsBindingConfig cfg{};
  cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
  cfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

  std::unique_ptr<ConditionsProvider> prov;
  REQUIRE(ConditionsProvider::OpenFromStores(cfg, store, nullptr, prov, err));

  // 1. Pre-IOV query at t=90s with pre_iov_grace_s=60s -> CLAMPED_FORWARD and slice_to_ns <= kT0.
  std::shared_ptr<const ConditionsSlice> s_clamped;
  REQUIRE(prov->AcquireSlice(kTPre, s_clamped, err, /*pre_iov_grace_s=*/60.0));
  REQUIRE(s_clamped != nullptr);
  REQUIRE(s_clamped->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE(s_clamped->receipt.pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE_FALSE(s_clamped->receipt.reproducible_grade);
  REQUIRE(s_clamped->slice_to_ns <= kT0);
  REQUIRE_FALSE(s_clamped->Covers(kT0));

  // 2. Subsequent in-IOV query at t=kT0 on the SAME provider MUST NOT inherit CLAMPED_FORWARD!
  std::shared_ptr<const ConditionsSlice> s_in_iov;
  REQUIRE(prov->AcquireSlice(kT0, s_in_iov, err, /*pre_iov_grace_s=*/0.0));
  REQUIRE(s_in_iov != nullptr);
  REQUIRE(s_in_iov->pre_iov_clamp_status == PreIovClampStatus::kNone);
  REQUIRE(s_in_iov->receipt.pre_iov_clamp_status == PreIovClampStatus::kNone);
  REQUIRE(s_in_iov->receipt.reproducible_grade);

  // 3. Subsequent pre-IOV query at t=90s with pre_iov_grace_s=0.0 MUST fail fast despite cached entry!
  std::shared_ptr<const ConditionsSlice> s_zero_grace;
  REQUIRE_FALSE(prov->AcquireSlice(kTPre, s_zero_grace, err, /*pre_iov_grace_s=*/0.0));

  // 4. Subsequent pre-IOV query at t=92s (gap 8s) with pre_iov_grace_s=3.0 MUST fail fast!
  std::shared_ptr<const ConditionsSlice> s_tight_grace;
  REQUIRE_FALSE(prov->AcquireSlice(kTPre2, s_tight_grace, err, /*pre_iov_grace_s=*/3.0));

  // 5. Subsequent pre-IOV query at t=92s (gap 8s) with pre_iov_grace_s=10.0 hits clamped cache!
  std::shared_ptr<const ConditionsSlice> s_ok_grace;
  REQUIRE(prov->AcquireSlice(kTPre2, s_ok_grace, err, /*pre_iov_grace_s=*/10.0));
  REQUIRE(s_ok_grace->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE_FALSE(s_ok_grace->receipt.reproducible_grade);
}

TEST_CASE("Repeatable overlays and ExplainAt pre_iov_grace_s across Provider and Inspector",
          "[v3][provider][inspector][overlay]") {
  RegisterBuiltinConditionTypes();
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_ovl_insp_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const std::string base_db = (tmp / "base.cond.db").string();
  const std::string ovl1_db = (tmp / "ovl1.cond.db").string();
  const std::string ovl2_db = (tmp / "ovl2.cond.db").string();

  const std::int64_t kT0 = 100LL * 1'000'000'000LL;
  const std::int64_t kTPre = 90LL * 1'000'000'000LL;
  std::string err;

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);
  auto make_gas_doc = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), d, err));
    return d;
  };
  auto seed_db = [&](const std::string& path, double temp_c, std::string& sha_out) {
    StationMetaRecord sm{};
    sm.station_id = "ovl-station";
    sm.db_instance_uuid = path;
    sm.created_utc_ns = kT0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(path, sm, w, err));
    const auto d = make_gas_doc(temp_c);
    const auto codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
    REQUIRE(codec != nullptr);
    REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, kT0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", kT0}, err));
    REQUIRE(w->PutPayload(d, PayloadFormat::kJsonZst, kT0, sha_out, err));
    WindowInsertSpec ws{};
    ws.condition_type = GasOperatingState::kTypeId;
    ws.timeline = kTimelineOnline;
    ws.valid_from_ns = kT0;
    ws.payload_sha256 = sha_out;
    ws.clock_quality = ClockQuality::kOfflineAuthored;
    ws.committed_utc_ns = kT0;
    ws.author = "ovl-test";
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(ws, os, ls, err));
    ConditionSetRecord cs{};
    cs.condition_set = kConditionSetLiveOnline;
    cs.members[GasOperatingState::kTypeId] = kTimelineOnline;
    cs.created_utc_ns = kT0;
    cs.author = "ovl-test";
    REQUIRE(w->UpsertConditionSet(cs, false, err));
  };

  std::string sha_base, sha_ovl1, sha_ovl2;
  seed_db(base_db, 20.0, sha_base);
  seed_db(ovl1_db, 25.0, sha_ovl1);
  seed_db(ovl2_db, 30.0, sha_ovl2);

  ConditionsBindingConfig cfg{};
  cfg.db_path = base_db;
  cfg.candidate_overlay_paths = {ovl1_db, ovl2_db};
  cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
  cfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

  // 1. ConditionsProvider resolves last overlay (ovl2_db -> 30.0 C)
  std::unique_ptr<ConditionsProvider> prov;
  REQUIRE(ConditionsProvider::Open(cfg, prov, err));
  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(kT0, slice, err));
  const auto gas = slice->Get<GasOperatingState>(prov->ResolveSlot(GasOperatingState::kTypeId));
  REQUIRE(gas != nullptr);
  REQUIRE_THAT(gas->box_temp_c, WithinAbs(30.0, 1e-9));

  // 2. ConditionsInspector::ExplainAt resolves the SAME last overlay (ovl2_db) AND honors pre_iov_grace_s
  std::unique_ptr<SqliteConditionsStoreV3> base_ro, ovl1_ro, ovl2_ro;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_ro, err));
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl1_db, ovl1_ro, err));
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl2_db, ovl2_ro, err));
  ConditionsInspector insp(std::shared_ptr<const IConditionsStore>(std::move(base_ro)));

  ConditionsReceipt rec_in{};
  REQUIRE(insp.ExplainAt(cfg, kT0, rec_in, err));
  REQUIRE(rec_in.entries.size() == 1U);
  REQUIRE(rec_in.entries[0].authority_status == AuthorityStatus::kCandidateOverlay);
  REQUIRE(rec_in.entries[0].payload_sha256s[0] == sha_ovl2);

  ConditionsReceipt rec_fail{};
  REQUIRE_FALSE(insp.ExplainAt(cfg, kTPre, rec_fail, err, /*pre_iov_grace_s=*/0.0));

  ConditionsReceipt rec_grace{};
  REQUIRE(insp.ExplainAt(cfg, kTPre, rec_grace, err, /*pre_iov_grace_s=*/30.0));
  REQUIRE(rec_grace.pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE(rec_grace.entries[0].payload_sha256s[0] == sha_ovl2);

  // 3. ConditionsInspector::QuerySwimlanes agrees with last-overlay-wins precedence
  std::vector<SwimlaneSeries> lanes;
  REQUIRE(insp.QuerySwimlanes(
      {GasOperatingState::kTypeId}, kConditionSetLiveOnline, kT0, kT0 + 1000LL, 50U, lanes, err,
      std::vector<std::shared_ptr<const IConditionsStore>>{
          std::shared_ptr<const IConditionsStore>(std::move(ovl1_ro)),
          std::shared_ptr<const IConditionsStore>(std::move(ovl2_ro)),
      }));
  REQUIRE(lanes.size() == 1U);
  REQUIRE(lanes[0].spans.size() == 1U);
  REQUIRE(lanes[0].spans[0].payload_sha256 == sha_ovl2);

  fs::remove_all(tmp, ec);
}

TEST_CASE("CS-01 CS-02 CS-03 CS-09: Overlay revert_range, overlay condition_set, locked pre_iov_grace_s, and R2 cache",
          "[v3][provider][cs_audit]") {
  RegisterBuiltinConditionTypes();
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_cs_audit_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  const auto ped_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarPedestal::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);
  REQUIRE(ped_codec != nullptr);

  std::string err;
  auto make_gas_doc = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), d, err));
    return d;
  };
  auto make_ctx_doc = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument d;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), d, err));
    return d;
  };

  // CS-01 & CS-02: Base DB has online (temp=20) & reconciled (temp=99 on [100s,200s)) + station.context on [0, inf).
  {
    const std::string base_db = (tmp / "base_cs01.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_cs01.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "cs-station";
    sm.db_instance_uuid = "cs01-base-uuid-000001";
    sm.created_utc_ns = 1000LL;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 1000LL, err));
      REQUIRE(w->EnsureTimeline(
          {ct, kTimelineOnline, std::nullopt, "since_stream", "", 1000LL}, err));
      REQUIRE(w->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 1000LL},
          err));
    }

    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT110 = 110LL * 1'000'000'000LL;
    const std::int64_t kT130 = 130LL * 1'000'000'000LL;
    const std::int64_t kT150 = 150LL * 1'000'000'000LL;
    const std::int64_t kT160 = 160LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;

    std::string sha_on, sha_rec, sha_ctx;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas_doc(20.0), PayloadFormat::kJsonZst, 0, sha_on, err));
    REQUIRE(w->PutPayload(make_gas_doc(99.0), PayloadFormat::kJsonZst, 0, sha_rec, err));
    REQUIRE(w->PutPayload(make_ctx_doc("BASE_CTX"), PayloadFormat::kJsonZst, 0, sha_ctx, err));

    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_on,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT100, kT200, false, false, 1U, sha_rec,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_ctx,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));

    ConditionSetRecord cs_rec{};
    cs_rec.condition_set = kConditionSetLatestReconciled;
    cs_rec.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_rec.members[StationContext::kTypeId] = kTimelineReconciled;
    cs_rec.created_utc_ns = 0;
    cs_rec.author = "t";
    REQUIRE(w->UpsertConditionSet(cs_rec, false, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    // Build overlay with:
    //  1) revert_range on reconciled [120s, 150s) for gas.operating_state (CS-01)
    //  2) overlay-only condition_set STUDY_SET_A (CS-02)
    std::unique_ptr<SqliteConditionsStoreV3> base_ro;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_ro, err));
    ConditionsPatchSpec patch{};
    patch.station_id = "cs-station";
    patch.author = "analyst";
    patch.reason = "cs01-cs02";
    PatchEditOp rev_op{};
    rev_op.op = "revert_range";
    rev_op.condition_type = GasOperatingState::kTypeId;
    rev_op.timeline = kTimelineReconciled;
    rev_op.valid_from_utc = "1970-01-01T00:02:00Z";  // 120s
    rev_op.valid_to_utc = "1970-01-01T00:02:30Z";    // 150s
    rev_op.reason = "revert spike";
    patch.edits.push_back(rev_op);

    PatchConditionSetSpec pset{};
    pset.name = "STUDY_SET_A";
    pset.base_set = kConditionSetLatestReconciled;
    patch.condition_set = pset;

    REQUIRE(ConditionsEditor::ApplyOverlay(*base_ro, patch, tmp.string(), ovl_db, err));

    // Verify CS-01 under LATEST_RECONCILED AND CS-02 under STUDY_SET_A!
    for (const char* set_name : {kConditionSetLatestReconciled, "STUDY_SET_A"}) {
      ConditionsBindingConfig bcfg{};
      bcfg.db_path = base_db;
      bcfg.candidate_overlay_paths = {ovl_db};
      bcfg.spec.defaults.condition_set = set_name;
      bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

      std::unique_ptr<ConditionsProvider> prov;
      INFO("Open for set=" << set_name << " err=" << err);
      REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
      const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);
      const auto ctx_slot = prov->ResolveSlot(StationContext::kTypeId);

      // t=110s -> reconciled (99.0 C)
      std::shared_ptr<const ConditionsSlice> s110;
      INFO("Acquire 110s set=" << set_name << " err=" << err);
      REQUIRE(prov->AcquireSlice(kT110, s110, err));
      REQUIRE_THAT(s110->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(99.0, 1e-9));
      REQUIRE(s110->Get<StationContext>(ctx_slot)->regime_label == "BASE_CTX");

      // t=130s -> reverted to parent online (20.0 C)!
      std::shared_ptr<const ConditionsSlice> s130;
      REQUIRE(prov->AcquireSlice(kT130, s130, err));
      REQUIRE_THAT(s130->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(20.0, 1e-9));
      REQUIRE(s130->slice_to_ns <= kT150);

      // t=160s -> back to reconciled (99.0 C)!
      std::shared_ptr<const ConditionsSlice> s160;
      REQUIRE(prov->AcquireSlice(kT160, s160, err));
      REQUIRE_THAT(s160->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(99.0, 1e-9));
    }
  }

  // CS-03: pre_iov_grace_s > 0 must NOT leak post-cut backfills on locked set & must skip tombstones!
  {
    const std::string cut_db = (tmp / "cut_cs03.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "cs03-station";
    sm.db_instance_uuid = "cs03-uuid-00000001";
    sm.created_utc_ns = 1000LL;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(cut_db, sm, w, err));
    const auto codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
    REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 1000LL, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 1000LL},
        err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 1000LL},
        err));

    const std::int64_t kT50 = 50LL * 1'000'000'000LL;
    const std::int64_t kT60 = 60LL * 1'000'000'000LL;
    const std::int64_t kT70 = 70LL * 1'000'000'000LL;
    const std::int64_t kT80 = 80LL * 1'000'000'000LL;
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;

    std::string sha_precut, sha_postcut;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas_doc(22.0), PayloadFormat::kJsonZst, 0, sha_precut, err));
    REQUIRE(w->PutPayload(make_gas_doc(88.0), PayloadFormat::kJsonZst, 0, sha_postcut, err));

    // Pre-cut window starting at 80s on reconciled
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT80, kT100, false, false, 1U, sha_precut,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    // Lock TAG_LOCKED at cut = current origin_seq!
    ConditionSetRecord cs_locked{};
    cs_locked.condition_set = "TAG_LOCKED";
    cs_locked.locked = true;
    cs_locked.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_locked.cuts[sm.db_instance_uuid] = os;
    cs_locked.created_utc_ns = 0;
    cs_locked.author = "t";
    REQUIRE(w->UpsertConditionSet(cs_locked, true, err));

    // Post-cut tombstone at 60s AND post-cut backfill at 70s!
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT60, kT70, false, true, 1U, std::nullopt,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT70, kT80, false, false, 1U, sha_postcut,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = cut_db;
    bcfg.spec.defaults.condition_set = "TAG_LOCKED";
    bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    std::shared_ptr<const ConditionsSlice> slice;
    INFO("CS-03 pre-iov grace err=" << err);
    REQUIRE(prov->AcquireSlice(kT50, slice, err, /*pre_iov_grace_s=*/60.0));
    REQUIRE(slice->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    // Must clamp forward to pre-cut 80s (22.0 C), NOT leak post-cut 70s (88.0 C) or fail on 60s tombstone!
    REQUIRE_THAT(
        slice->Get<GasOperatingState>(prov->ResolveSlot(GasOperatingState::kTypeId))->box_temp_c,
        WithinAbs(22.0, 1e-9));
    REQUIRE(slice->slice_to_ns <= kT80);
  }

  // CS-09: Per-(condition_type, payload_sha256) R2 cache reuses compiled Arrow payload across epochs.
  {
    const std::string r2_db = (tmp / "r2_cache_cs09.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "cs09-station";
    sm.db_instance_uuid = "cs09-uuid-00000001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(r2_db, sm, w, err));
    for (const char* ct : {GasOperatingState::kTypeId, PlanarPedestal::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline(
          {ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    }
    PlanarPedestal big_ped{};
    for (int ch = 0; ch < 3072; ++ch) {
      big_ped.entries.push_back(PlanarPedestalEntry{
          static_cast<std::uint8_t>(ch / 1024),
          static_cast<std::uint8_t>((ch % 1024) / 128),
          static_cast<std::uint8_t>(ch % 128),
          16384.0 + 0.01 * ch,
          3.2,
          "ok",
      });
    }
    ConditionDocument ped_doc;
    REQUIRE(ped_codec->Decompile(&big_ped, MakeMeta(), ped_doc, err));
    std::string ped_sha;
    REQUIRE(w->PutPayload(ped_doc, PayloadFormat::kArrowZst, 0, ped_sha, err));
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {PlanarPedestal::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, ped_sha,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    for (int i = 0; i < 8; ++i) {
      std::string gsha;
      REQUIRE(w->PutPayload(make_gas_doc(20.0 + i), PayloadFormat::kJsonZst, 0, gsha, err));
      REQUIRE(w->InsertWindow(
          {GasOperatingState::kTypeId, kTimelineOnline, static_cast<std::int64_t>(i) * 1'000'000'000LL,
           std::nullopt, false, false, 1U, gsha, std::nullopt, std::nullopt, 0,
           ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
    }
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = r2_db;
    bcfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto ped_slot = prov->ResolveSlot(PlanarPedestal::kTypeId);

    const PlanarPedestal* first_ptr = nullptr;
    for (int i = 0; i < 8; ++i) {
      std::shared_ptr<const ConditionsSlice> sl;
      REQUIRE(prov->AcquireSlice(static_cast<std::int64_t>(i) * 1'000'000'000LL + 1000LL, sl, err));
      const auto p = sl->Get<PlanarPedestal>(ped_slot);
      REQUIRE(p != nullptr);
      REQUIRE(p->entries.size() == 3072U);
      if (i == 0) first_ptr = p.get();
      else REQUIRE(p.get() == first_ptr);  // Must share R2 compiled payload pointer across epochs!
    }
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("P1-2 P1-3 P2-1: Exact before grace across overlays, bracketed_interp grace, and partial overlay ConditionSet",
          "[v3][provider][s4_round2]") {
  RegisterBuiltinConditionTypes();
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r2_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto att_codec = ConditionTypeRegistry::Instance().FindCodec(StationAttitude::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(att_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);

  std::string err;
  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), d, err));
    return d;
  };
  auto make_att = [&](double qx) {
    StationAttitude a{};
    a.q_xyzw = {{qx, 0.0, 0.0, std::sqrt(std::max(0.0, 1.0 - qx * qx))}};
    a.cov_rp_rad2 = {1e-6};
    ConditionDocument d;
    REQUIRE(att_codec->Decompile(&a, MakeMeta(), d, err));
    return d;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument d;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), d, err));
    return d;
  };

  // P1-2 & P2-1: Base has gas [0, inf) = 20 C and context [0, inf) = BASE_REC on reconciled.
  // Overlay has future gas [105s, 200s) = 55 C on reconciled AND partial ConditionSet PARTIAL_SET
  // listing ONLY gas.operating_state -> study_branch (omitting station.context!).
  {
    const std::string base_db = (tmp / "base_p12.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_p12.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r2-station";
    sm.db_instance_uuid = "r2-base-uuid-00000001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(w->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 0},
          err));
    }
    std::string sha_g20, sha_ctx;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha_g20, err));
    REQUIRE(w->PutPayload(make_ctx("BASE_REC"), PayloadFormat::kJsonZst, 0, sha_ctx, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_g20,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, kTimelineReconciled, 0, 500LL * 1'000'000'000LL, false, false, 1U,
         sha_ctx, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT105 = 105LL * 1'000'000'000LL;
    const std::int64_t kT106 = 106LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r2-ovl-uuid-000000001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(ow->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(ow->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(ow->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 0},
          err));
    }
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, "study_branch", std::string(kTimelineOnline), "overlay_bounded",
         "", 0},
        err));
    std::string sha_g55, sha_g77;
    REQUIRE(ow->PutPayload(make_gas(55.0), PayloadFormat::kJsonZst, 0, sha_g55, err));
    REQUIRE(ow->PutPayload(make_gas(77.0), PayloadFormat::kJsonZst, 0, sha_g77, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT105, kT200, false, false, 1U, sha_g55,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, "study_branch", 0, kT200, false, false, 1U, sha_g77,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));

    // Partial ConditionSet omitting station.context!
    ConditionSetRecord partial{};
    partial.condition_set = "PARTIAL_SET";
    partial.members[GasOperatingState::kTypeId] = "study_branch";
    partial.created_utc_ns = 0;
    partial.author = "t";
    REQUIRE(ow->UpsertConditionSet(partial, false, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    // Test P1-2: at t=100s with pre_iov_grace_s=10.0 under LATEST_RECONCILED, active base (20 C)
    // MUST win with kNone (future overlay [105s, 200s) MUST NOT shadow base!).
    {
      ConditionsBindingConfig bcfg{};
      bcfg.db_path = base_db;
      bcfg.candidate_overlay_paths = {ovl_db};
      bcfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
      bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

      std::unique_ptr<ConditionsProvider> prov;
      REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
      const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

      std::shared_ptr<const ConditionsSlice> s100;
      REQUIRE(prov->AcquireSlice(kT100, s100, err, /*pre_iov_grace_s=*/10.0));
      REQUIRE(s100->pre_iov_clamp_status == PreIovClampStatus::kNone);
      REQUIRE_THAT(s100->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(20.0, 1e-9));
      REQUIRE(s100->slice_to_ns <= kT105);

      std::shared_ptr<const ConditionsSlice> s106;
      REQUIRE(prov->AcquireSlice(kT106, s106, err, /*pre_iov_grace_s=*/10.0));
      REQUIRE(s106->pre_iov_clamp_status == PreIovClampStatus::kNone);
      REQUIRE_THAT(s106->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(55.0, 1e-9));
    }

    // Test P2-1: PARTIAL_SET resolves gas from study_branch (77 C) and omitted station.context from base reconciled!
    {
      ConditionsBindingConfig bcfg{};
      bcfg.db_path = base_db;
      bcfg.candidate_overlay_paths = {ovl_db};
      bcfg.spec.defaults.condition_set = "PARTIAL_SET";
      bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

      std::unique_ptr<ConditionsProvider> prov;
      REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
      std::shared_ptr<const ConditionsSlice> sl;
      INFO("P2-1 AcquireSlice err=" << err);
      REQUIRE(prov->AcquireSlice(kT100, sl, err));
      REQUIRE_THAT(
          sl->Get<GasOperatingState>(prov->ResolveSlot(GasOperatingState::kTypeId))->box_temp_c,
          WithinAbs(77.0, 1e-9));
      REQUIRE(sl->Get<StationContext>(prov->ResolveSlot(StationContext::kTypeId))->regime_label ==
              "BASE_REC");
    }
  }

  // P1-3: kBracketedInterp honors pre_iov_grace_s + locked cuts + tombstone skipping + LRU isolation.
  {
    const std::string brk_db = (tmp / "brk_grace_p13.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r2-brk";
    sm.db_instance_uuid = "r2-brk-uuid-00000001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(brk_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(
        att_codec->Traits(), att_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));

    const std::int64_t kT90 = 90LL * 1'000'000'000LL;
    const std::int64_t kT92 = 92LL * 1'000'000'000LL;
    const std::int64_t kT95 = 95LL * 1'000'000'000LL;
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;

    std::string sha_precut, sha_postcut;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_att(0.10), PayloadFormat::kJsonZst, 0, sha_precut, err));
    REQUIRE(w->PutPayload(make_att(0.50), PayloadFormat::kJsonZst, 0, sha_postcut, err));

    // Pre-cut point sample at 100s on online
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT100, std::nullopt, false, false, 1U,
         sha_precut, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "",
         "t", "{}"},
        os, ls, err));
    ConditionSetRecord cs_locked{};
    cs_locked.condition_set = "TAG_BRK_LOCKED";
    cs_locked.locked = true;
    cs_locked.members[StationAttitude::kTypeId] = kTimelineReconciled;
    cs_locked.cuts[sm.db_instance_uuid] = os;
    cs_locked.created_utc_ns = 0;
    cs_locked.author = "t";
    REQUIRE(w->UpsertConditionSet(cs_locked, true, err));

    // Post-cut tombstone [92s, 95s) and post-cut backfill [95s, 100s) on reconciled
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineReconciled, kT92, kT95, false, true, 1U, std::nullopt,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineReconciled, kT95, kT100, false, false, 1U, sha_postcut,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = brk_db;
    bcfg.spec.defaults.condition_set = "TAG_BRK_LOCKED";
    bcfg.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
    bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto att_slot = prov->ResolveSlot(StationAttitude::kTypeId);

    std::shared_ptr<const ConditionsSlice> s90;
    INFO("P1-3 kBracketedInterp grace err=" << err);
    REQUIRE(prov->AcquireSlice(kT90, s90, err, /*pre_iov_grace_s=*/20.0));
    REQUIRE(s90->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    REQUIRE(s90->slice_to_ns <= kT100);
    REQUIRE_THAT(s90->Get<StationAttitude>(att_slot)->q_xyzw[0], WithinAbs(0.10, 1e-9));

    std::shared_ptr<const ConditionsSlice> s100;
    REQUIRE(prov->AcquireSlice(kT100, s100, err, /*pre_iov_grace_s=*/0.0));
    REQUIRE(s100->pre_iov_clamp_status == PreIovClampStatus::kNone);

    std::shared_ptr<const ConditionsSlice> s90_fail;
    REQUIRE_FALSE(prov->AcquireSlice(kT90, s90_fail, err, /*pre_iov_grace_s=*/0.0));
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 3 P0-1 P0-2 P1-1 P1-2 P1-3 P1-4: Locked sets, overlay tombstones, package fallback, bracket interp & grace bounds",
          "[v3][provider][s4_round3]") {
  RegisterBuiltinConditionTypes();
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r3_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto att_codec = ConditionTypeRegistry::Instance().FindCodec(StationAttitude::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(att_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);

  std::string err;
  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), d, err));
    return d;
  };
  auto make_att = [&](double qx) {
    StationAttitude a{};
    a.q_xyzw = {{qx, 0.0, 0.0, std::sqrt(std::max(0.0, 1.0 - qx * qx))}};
    a.cov_rp_rad2 = {1e-6};
    ConditionDocument d;
    REQUIRE(att_codec->Decompile(&a, MakeMeta(), d, err));
    return d;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument d;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), d, err));
    return d;
  };

  // P0-1 & P0-2: Named/locked base ConditionSet `V1_LOCKED` with sparse Tier P2 overlay
  // containing `revert_range`, plus post-cut `online` window in `base_store`.
  {
    const std::string base_db = (tmp / "base_p01_p02.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_p01_p02.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r3-station";
    sm.db_instance_uuid = "r3-base-uuid-00000001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(w->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 0},
          err));
    }
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT150 = 150LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    const std::int64_t kT300 = 300LL * 1'000'000'000LL;

    std::string sha_on_pre, sha_on_post, sha_rec, sha_ctx;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha_on_pre, err));
    REQUIRE(w->PutPayload(make_gas(88.0), PayloadFormat::kJsonZst, 0, sha_on_post, err));
    REQUIRE(w->PutPayload(make_gas(50.0), PayloadFormat::kJsonZst, 0, sha_rec, err));
    REQUIRE(w->PutPayload(make_ctx("V1_CTX"), PayloadFormat::kJsonZst, 0, sha_ctx, err));

    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U,
         sha_on_pre, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT100, kT300, false, false, 1U, sha_rec,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_ctx,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));

    ConditionSetRecord cs_v1{};
    cs_v1.condition_set = "V1_LOCKED";
    cs_v1.locked = true;
    cs_v1.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_v1.members[StationContext::kTypeId] = kTimelineReconciled;
    cs_v1.cuts[sm.db_instance_uuid] = os;
    cs_v1.created_utc_ns = 0;
    cs_v1.author = "t";
    REQUIRE(w->UpsertConditionSet(cs_v1, true, err));

    // Post-cut online window at 50s (must NOT leak when overlay reverts reconciled under V1_LOCKED!).
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 50LL * 1'000'000'000LL, std::nullopt, false,
         false, 1U, sha_on_post, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0,
         "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    // Sparse overlay DB (does NOT define V1_LOCKED!) has:
    //  - revert_range on reconciled [0, 300s) (seq=1)
    //  - put_window on reconciled [150s, 250s) = 77 C (seq=2) -> exercises P1-1 too!
    StationMetaRecord om = sm;
    om.db_instance_uuid = "r3-ovl-uuid-000000001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(ow->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(ow->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(ow->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 0},
          err));
    }
    std::string sha_ovl;
    REQUIRE(ow->PutPayload(make_gas(77.0), PayloadFormat::kJsonZst, 0, sha_ovl, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 0, kT300, false, true, 1U, std::nullopt,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT150, 250LL * 1'000'000'000LL, false,
         false, 1U, sha_ovl, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "",
         "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = "V1_LOCKED";
    bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    // Query at t=100s first:
    //  - P0-1: must NOT abort with unknown condition_set: V1_LOCKED
    //  - P0-2: revert_range must resolve pre-cut online (20.0 C), NOT post-cut online (88.0 C) or rec (50.0 C)
    //  - P1-1: slice_to_ns MUST clamp at 150s (start of put_window [150s, 250s) in same overlay)!
    std::shared_ptr<const ConditionsSlice> s100;
    INFO("P0-1/P0-2 Acquire 100s err=" << err);
    REQUIRE(prov->AcquireSlice(kT100, s100, err));
    REQUIRE_THAT(s100->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(20.0, 1e-9));
    REQUIRE(s100->slice_to_ns <= kT150);

    // Query at t=200s MUST miss LRU and resolve overlay put_window (77.0 C) (P1-1)!
    std::shared_ptr<const ConditionsSlice> s200;
    REQUIRE(prov->AcquireSlice(kT200, s200, err));
    REQUIRE_THAT(s200->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(77.0, 1e-9));
  }

  // P1-2: Partial overlay ConditionSet omitting a type on an online-only base store (package dir)
  {
    const fs::path pkg = tmp / "pkg_online_only";
    fs::create_directories(pkg);
    const std::string ovl_db = (tmp / "ovl_p12_pkg.cond.db").string();
    const std::string pkg_toml = (pkg / "package.toml").string();
    // Build an in-memory package store directly via OpenFromStores / SQLite with ONLY `online` timelines!
    const std::string onl_db = (tmp / "base_online_only.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r3-onl-pkg";
    sm.db_instance_uuid = "r3-onl-pkg-uuid-0001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(onl_db, sm, w, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(w->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    }
    std::string sha_g, sha_c;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(21.0), PayloadFormat::kJsonZst, 0, sha_g, err));
    REQUIRE(w->PutPayload(make_ctx("PKG_ONLINE_ONLY"), PayloadFormat::kJsonZst, 0, sha_c, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_g,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_c,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r3-ovl-pkg-uuid-0001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    for (const char* ct : {GasOperatingState::kTypeId, StationContext::kTypeId}) {
      const auto codec = ConditionTypeRegistry::Instance().FindCodec(ct);
      REQUIRE(ow->EnsureTypeRegistered(codec->Traits(), codec->Traits().schema_json, 0, err));
      REQUIRE(ow->EnsureTimeline({ct, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(ow->EnsureTimeline(
          {ct, kTimelineReconciled, std::string(kTimelineOnline), "overlay_bounded", "", 0},
          err));
    }
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, "study_b", std::string(kTimelineOnline), "overlay_bounded", "",
         0},
        err));
    std::string sha_g99;
    REQUIRE(ow->PutPayload(make_gas(99.0), PayloadFormat::kJsonZst, 0, sha_g99, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, "study_b", 0, 100LL * 1'000'000'000LL, false, false, 1U,
         sha_g99, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    ConditionSetRecord pcs{};
    pcs.condition_set = "PARTIAL_ONL_BASE";
    pcs.members[GasOperatingState::kTypeId] = "study_b";
    pcs.created_utc_ns = 0;
    pcs.author = "t";
    REQUIRE(ow->UpsertConditionSet(pcs, false, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = onl_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = "PARTIAL_ONL_BASE";
    bcfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    std::shared_ptr<const ConditionsSlice> sl;
    INFO("P1-2 AcquireSlice err=" << err);
    REQUIRE(prov->AcquireSlice(10LL * 1'000'000'000LL, sl, err));
    REQUIRE(sl->Get<StationContext>(prov->ResolveSlot(StationContext::kTypeId))->regime_label ==
            "PKG_ONLINE_ONLY");
  }

  // P1-3: kBracketedInterp on base_store MUST NOT interpolate across intervening Tier P2 overlay boxcar!
  {
    const std::string base_db = (tmp / "base_p13.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_p13.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r3-p13";
    sm.db_instance_uuid = "r3-p13-base-uuid-0001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(att_codec->Traits(), att_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    std::string sha_a0, sha_a1;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_att(0.0), PayloadFormat::kJsonZst, 0, sha_a0, err));
    REQUIRE(w->PutPayload(make_att(0.4), PayloadFormat::kJsonZst, 0, sha_a1, err));
    const std::int64_t kT0 = 0;
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, sha_a0,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT100, std::nullopt, false, false, 1U, sha_a1,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    // Overlay puts a boxcar fault [60s, 80s) inside [0, 100s) on reconciled.
    StationMetaRecord om = sm;
    om.db_instance_uuid = "r3-p13-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(att_codec->Traits(), att_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    std::string sha_box;
    REQUIRE(ow->PutPayload(make_att(0.8), PayloadFormat::kJsonZst, 0, sha_box, err));
    const std::int64_t kT60 = 60LL * 1'000'000'000LL;
    const std::int64_t kT80 = 80LL * 1'000'000'000LL;
    REQUIRE(ow->InsertWindow(
        {StationAttitude::kTypeId, kTimelineReconciled, kT60, kT80, false, false, 1U, sha_box,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    bcfg.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
    bcfg.spec.defaults.max_interp_gap_s = 200.0;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto att_slot = prov->ResolveSlot(StationAttitude::kTypeId);

    // At t=50s (before overlay boxcar [60s, 80s)): MUST NOT interpolate across [60s, 80s)!
    std::shared_ptr<const ConditionsSlice> s50;
    REQUIRE(prov->AcquireSlice(50LL * 1'000'000'000LL, s50, err));
    REQUIRE_THAT(s50->Get<StationAttitude>(att_slot)->q_xyzw[0], WithinAbs(0.0, 1e-9));
    REQUIRE(s50->slice_to_ns <= kT60);
  }

  // P1-4: Pass 2 pre_iov_grace_s future overlay LRU MUST clamp slice_to_ns against earlier base start!
  {
    const std::string base_db = (tmp / "base_p14.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_p14.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r3-p14";
    sm.db_instance_uuid = "r3-p14-base-uuid-0001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    const std::int64_t kT90 = 90LL * 1'000'000'000LL;
    const std::int64_t kT95 = 95LL * 1'000'000'000LL;
    const std::int64_t kT96 = 96LL * 1'000'000'000LL;
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    std::string sha_base, sha_ovl;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(25.0), PayloadFormat::kJsonZst, 0, sha_base, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT95, std::nullopt, false, false, 1U,
         sha_base, std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r3-p14-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    REQUIRE(ow->PutPayload(make_gas(66.0), PayloadFormat::kJsonZst, 0, sha_ovl, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT100, kT200, false, false, 1U, sha_ovl,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    // At t=90s (pre-IOV for both base@95s and ovl@100s) with grace=20s:
    // Must clamp slice_to_ns <= 95s so at t=96s base (25.0 C) is resolved with kNone!
    std::shared_ptr<const ConditionsSlice> s90;
    REQUIRE(prov->AcquireSlice(kT90, s90, err, /*pre_iov_grace_s=*/20.0));
    REQUIRE(s90->slice_to_ns <= kT95);

    std::shared_ptr<const ConditionsSlice> s96;
    REQUIRE(prov->AcquireSlice(kT96, s96, err, /*pre_iov_grace_s=*/20.0));
    REQUIRE(s96->pre_iov_clamp_status == PreIovClampStatus::kNone);
    REQUIRE_THAT(s96->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(25.0, 1e-9));
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 4 P1-2 P1-3 P1-4 P1-5: Grace tombstones/puts, QuerySwimlanes package+overlay, ExplainAt multi-source",
          "[v3][provider][s4_round4]") {
  namespace fs = std::filesystem;
  using Catch::Matchers::WithinAbs;
  RegisterBuiltinConditionTypes();
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r4_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);

  std::string err;
  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument d;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), d, err));
    return d;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument d;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), d, err));
    return d;
  };

  // P1-2: pre_iov_grace_s > 0 MUST NOT leak reverted base_store/reconciled windows!
  {
    const std::string base_db = (tmp / "base_r4_p12.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_r4_p12.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r4-p12";
    sm.db_instance_uuid = "r4-p12-base-uuid-0001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));

    const std::int64_t kT90 = 90LL * 1'000'000'000LL;
    const std::int64_t kT92 = 92LL * 1'000'000'000LL;
    const std::int64_t kT95 = 95LL * 1'000'000'000LL;
    const std::int64_t kT105 = 105LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    std::string sha_rec, sha_on;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(99.0), PayloadFormat::kJsonZst, 0, sha_rec, err));
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha_on, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT95, kT200, false, false, 1U, sha_rec,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT105, std::nullopt, false, false, 1U, sha_on,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r4-p12-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    // Tombstone reverts reconciled across [92s, 200s) (does NOT cover utc_ns=90s, DOES cover 95s!).
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT92, kT200, false, true, 1U, "",
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    std::shared_ptr<const ConditionsSlice> s90;
    REQUIRE(prov->AcquireSlice(kT90, s90, err, /*pre_iov_grace_s=*/30.0));
    REQUIRE(s90->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    REQUIRE_THAT(s90->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(20.0, 1e-9));
  }

  // P1-3: pre_iov_grace_s > 0 MUST NOT skip overlay put_window when revert_range covers utc_ns!
  {
    const std::string base_db = (tmp / "base_r4_p13.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_r4_p13.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r4-p13";
    sm.db_instance_uuid = "r4-p13-base-uuid-0001";
    sm.created_utc_ns = 0;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));

    const std::int64_t kT90 = 90LL * 1'000'000'000LL;
    const std::int64_t kT102 = 102LL * 1'000'000'000LL;
    const std::int64_t kT110 = 110LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    std::string sha_on, sha_put;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha_on, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT110, std::nullopt, false, false, 1U, sha_on,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r4-p13-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    REQUIRE(ow->PutPayload(make_gas(77.0), PayloadFormat::kJsonZst, 0, sha_put, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 0, kT200, false, true, 1U, "",
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT102, kT200, false, false, 1U, sha_put,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    std::shared_ptr<const ConditionsSlice> s90;
    REQUIRE(prov->AcquireSlice(kT90, s90, err, /*pre_iov_grace_s=*/30.0));
    REQUIRE(s90->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    REQUIRE(s90->slice_to_ns <= kT102);
    REQUIRE_THAT(s90->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(77.0, 1e-9));
  }

  // P1-4: QuerySwimlanes({}) must include overlay-only types over a planar-only store!
  {
    const std::string ovl_db = (tmp / "ovl_r4_p14.cond.db").string();
    const std::string planar_base = (tmp / "planar_only_r4.cond.db").string();

    StationMetaRecord om{};
    om.station_id = "r4-p14";
    om.db_instance_uuid = "r4-p14-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    std::string sha_g;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(ow->PutPayload(make_gas(31.5), PayloadFormat::kJsonZst, 0, sha_g, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 100LL * 1'000'000'000LL,
         200LL * 1'000'000'000LL, false, false, 1U, sha_g, std::nullopt, std::nullopt, 0,
         ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    StationMetaRecord psm{};
    psm.station_id = "r4-p14-planar";
    psm.db_instance_uuid = "r4-p14-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> pw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(planar_base, psm, pw, err));
    const auto geom_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarGeometry::kTypeId);
    REQUIRE(geom_codec != nullptr);
    REQUIRE(pw->EnsureTypeRegistered(geom_codec->Traits(), geom_codec->Traits().schema_json, 0, err));
    pw->Close();

    std::unique_ptr<SqliteConditionsStoreV3> base_u, ovl_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(planar_base, base_u, err));
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl_db, ovl_u, err));
    std::shared_ptr<const IConditionsStore> base_ro(std::move(base_u));
    std::shared_ptr<const IConditionsStore> ovl_ro(std::move(ovl_u));
    ConditionsInspector insp(base_ro);
    std::vector<SwimlaneSeries> sw;
    REQUIRE(insp.QuerySwimlanes({}, kConditionSetLatestReconciled, 50LL * 1'000'000'000LL,
                                250LL * 1'000'000'000LL, 0U, sw, err, ovl_ro));
    bool saw_gas = false;
    for (const auto& s : sw) {
      if (s.condition_type == GasOperatingState::kTypeId && !s.spans.empty()) {
        saw_gas = true;
      }
    }
    REQUIRE(saw_gas);
  }

  // P1-5: ConditionsInspector::ExplainAt honors multi-source [conditions.sources] bindings!
  {
    const std::string base_db = (tmp / "base_r4_p15.cond.db").string();
    const std::string aux_db = (tmp / "aux_r4_p15.cond.db").string();
    const std::int64_t kT0 = 100LL * 1'000'000'000LL;

    StationMetaRecord sm{};
    sm.station_id = "r4-p15";
    sm.db_instance_uuid = "r4-p15-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    std::string sha_g;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(21.0), PayloadFormat::kJsonZst, 0, sha_g, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, sha_g,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    w->Close();

    StationMetaRecord am = sm;
    am.db_instance_uuid = "r4-p15-aux-uuid-00001";
    std::unique_ptr<SqliteConditionsStoreV3> aw;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(aux_db, am, aw, err));
    REQUIRE(aw->EnsureTypeRegistered(ctx_codec->Traits(), ctx_codec->Traits().schema_json, 0, err));
    REQUIRE(aw->EnsureTimeline(
        {StationContext::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    std::string sha_c;
    REQUIRE(aw->PutPayload(make_ctx("AUX_SRC"), PayloadFormat::kJsonZst, 0, sha_c, err));
    REQUIRE(aw->InsertWindow(
        {StationContext::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, sha_c,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    aw->Close();

    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    bcfg.spec.defaults.source = "base";
    bcfg.spec.sources["base"] = ConditionsBindingSource{"base", "db", base_db};
    bcfg.spec.sources["aux"] = ConditionsBindingSource{"aux", "db", aux_db};
    ConditionsBindingRule ctb{};
    ctb.condition_type = StationContext::kTypeId;
    ctb.source_alias = "aux";
    bcfg.spec.bindings[StationContext::kTypeId] = ctb;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    ConditionsReceipt prov_rec{};
    REQUIRE(prov->ExplainReceipt(kT0, prov_rec, err));

    std::unique_ptr<SqliteConditionsStoreV3> base_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_u, err));
    std::shared_ptr<const IConditionsStore> base_ro(std::move(base_u));
    ConditionsInspector insp(base_ro);
    ConditionsReceipt insp_rec{};
    REQUIRE(insp.ExplainAt(bcfg, kT0, insp_rec, err));

    std::string got_ctx_sha;
    for (const auto& e : insp_rec.entries) {
      if (e.condition_type == StationContext::kTypeId && !e.payload_sha256s.empty()) {
        got_ctx_sha = e.payload_sha256s[0];
      }
    }
    REQUIRE(got_ctx_sha == sha_c);
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 5 P1-1: ExplainAt & OpenFromStores honor explicit spec.sources base path over inspector store_",
          "[v3][provider][s4_round5]") {
  namespace fs = std::filesystem;
  RegisterBuiltinConditionTypes();
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r5_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);
  std::string err;

  auto seed_db = [&](const std::string& dbp, double temp_c, std::string& sha_out) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    StationMetaRecord sm{};
    sm.station_id = "r5-station";
    sm.db_instance_uuid = dbp;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->PutPayload(doc, PayloadFormat::kJsonZst, 0, sha_out, err));
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha_out,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    w->Close();
  };

  const std::string db_a = (tmp / "db_a.cond.db").string();
  const std::string db_b = (tmp / "db_b.cond.db").string();
  std::string sha_a, sha_b;
  seed_db(db_a, 11.0, sha_a);
  seed_db(db_b, 44.0, sha_b);
  REQUIRE(sha_a != sha_b);

  ConditionsBindingConfig bcfg{};
  bcfg.spec.defaults.condition_set = kConditionSetLiveOnline;
  bcfg.spec.defaults.source = "base";
  bcfg.spec.sources["base"] = ConditionsBindingSource{"base", "db", db_b};

  std::unique_ptr<ConditionsProvider> open_prov;
  REQUIRE(ConditionsProvider::Open(bcfg, open_prov, err));
  ConditionsReceipt open_rec{};
  REQUIRE(open_prov->ExplainReceipt(100LL * 1'000'000'000LL, open_rec, err));
  REQUIRE(open_rec.entries.size() == 1U);
  REQUIRE(open_rec.entries[0].payload_sha256s[0] == sha_b);

  std::unique_ptr<SqliteConditionsStoreV3> db_a_u;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_a, db_a_u, err));
  std::shared_ptr<const IConditionsStore> db_a_ro(std::move(db_a_u));

  // Direct OpenFromStores with explicit spec.sources["base"].path = db_b must honor db_b.
  std::unique_ptr<ConditionsProvider> from_stores_prov;
  REQUIRE(ConditionsProvider::OpenFromStores(bcfg, db_a_ro, nullptr, from_stores_prov, err));
  ConditionsReceipt fs_rec{};
  REQUIRE(from_stores_prov->ExplainReceipt(100LL * 1'000'000'000LL, fs_rec, err));
  REQUIRE(fs_rec.entries.size() == 1U);
  REQUIRE(fs_rec.entries[0].payload_sha256s[0] == sha_b);

  // ConditionsInspector opened on db_a calling ExplainAt(bcfg with base=db_b) must return sha_b.
  ConditionsInspector insp(db_a_ro);
  ConditionsReceipt insp_rec{};
  REQUIRE(insp.ExplainAt(bcfg, 100LL * 1'000'000'000LL, insp_rec, err));
  REQUIRE(insp_rec.entries.size() == 1U);
  REQUIRE(insp_rec.entries[0].payload_sha256s[0] == sha_b);

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 6 P1-1 P1-2 P1-3: QuerySwimlanes locked base cut, ExplainAt multi-source leak, and non-base default aliasing",
          "[v3][provider][s4_round6]") {
  namespace fs = std::filesystem;
  RegisterBuiltinConditionTypes();
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r6_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);
  std::string err;

  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    return doc;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument doc;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), doc, err));
    return doc;
  };

  // P1-1: store_ defines V_LOCK locked=true (cuts[base]=2); overlay defines V_LOCK locked=false.
  // QuerySwimlanes MUST enforce base's locked cut on store_ (never leaking lseq=3)!
  {
    const std::string base_db = (tmp / "base_r6_p11.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_r6_p11.cond.db").string();
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT150 = 150LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    const std::int64_t kT300 = 300LL * 1'000'000'000LL;

    StationMetaRecord sm{};
    sm.station_id = "r6-p11";
    sm.db_instance_uuid = "r6-p11-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));

    std::string sha1, sha2, sha3;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha1, err));
    REQUIRE(w->PutPayload(make_gas(30.0), PayloadFormat::kJsonZst, 0, sha2, err));
    REQUIRE(w->PutPayload(make_gas(99.0), PayloadFormat::kJsonZst, 0, sha3, err));
    std::uint64_t os1 = 0, ls1 = 0, os2 = 0, ls2 = 0, os3 = 0, ls3 = 0;
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 0, kT300, false, false, 1U, sha1,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os1, ls1, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT100, kT300, false, false, 1U, sha2,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os2, ls2, err));

    ConditionSetRecord cs_base{};
    cs_base.condition_set = "V_LOCK";
    cs_base.locked = true;
    cs_base.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_base.cuts[sm.db_instance_uuid] = os2;
    REQUIRE(w->UpsertConditionSet(cs_base, true, err));

    // Post-cut window (os3 > os2) that MUST NOT appear in QuerySwimlanes or Provider.
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT150, kT300, false, false, 1U, sha3,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os3, ls3, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r6-p11-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    ConditionSetRecord cs_ovl{};
    cs_ovl.condition_set = "V_LOCK";
    cs_ovl.locked = false;
    cs_ovl.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    REQUIRE(ow->UpsertConditionSet(cs_ovl, false, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    std::unique_ptr<SqliteConditionsStoreV3> base_u, ovl_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_u, err));
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl_db, ovl_u, err));
    std::shared_ptr<const IConditionsStore> base_ro(std::move(base_u));
    std::shared_ptr<const IConditionsStore> ovl_ro(std::move(ovl_u));

    ConditionsInspector insp(base_ro);
    std::vector<SwimlaneSeries> sw;
    REQUIRE(insp.QuerySwimlanes({GasOperatingState::kTypeId}, "V_LOCK", 0, kT300, 0U, sw, err,
                                ovl_ro));
    REQUIRE(sw.size() == 1U);
    REQUIRE(!sw[0].spans.empty());
    for (const auto& sp : sw[0].spans) {
      REQUIRE(sp.payload_sha256 != sha3);
    }

    // Verify Provider agrees: at t=200s, resolves sha2 (30.0), NOT sha3 (99.0).
    ConditionsBindingConfig bcfg{};
    bcfg.db_path = base_db;
    bcfg.candidate_overlay_paths = {ovl_db};
    bcfg.spec.defaults.condition_set = "V_LOCK";
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(bcfg, prov, err));
    std::shared_ptr<const ConditionsSlice> s200;
    REQUIRE(prov->AcquireSlice(kT200, s200, err));
    REQUIRE(s200->receipt.entries[0].payload_sha256s[0] == sha2);
  }

  // P1-2 & P1-3: multi-source config with defaults.source="" and >=2 non-"base" sources (P1-2),
  // plus db_path + defaults.source="geom" + explicit sources["base"]=db_b (P1-3).
  {
    const std::string db_a = (tmp / "db_a_r6.cond.db").string();
    const std::string db_b = (tmp / "db_b_r6.cond.db").string();
    const std::int64_t kT0 = 100LL * 1'000'000'000LL;
    std::string sha_gas_a, sha_ctx_a, sha_gas_b, sha_ctx_b;

    auto seed_both = [&](const std::string& dbp, double temp_c, const std::string& ctx_lbl,
                         std::string& gsha, std::string& csha) {
      StationMetaRecord sm{};
      sm.station_id = "r6-ms";
      sm.db_instance_uuid = dbp;
      std::unique_ptr<SqliteConditionsStoreV3> w;
      REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
      for (const auto& c : {gas_codec, ctx_codec}) {
        REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
        REQUIRE(w->EnsureTimeline(
            {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0},
            err));
      }
      REQUIRE(w->PutPayload(make_gas(temp_c), PayloadFormat::kJsonZst, 0, gsha, err));
      REQUIRE(w->PutPayload(make_ctx(ctx_lbl), PayloadFormat::kJsonZst, 0, csha, err));
      std::uint64_t os = 0, ls = 0;
      REQUIRE(w->InsertWindow(
          {GasOperatingState::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, gsha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      REQUIRE(w->InsertWindow(
          {StationContext::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, csha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      w->Close();
    };
    seed_both(db_a, 11.0, "CTX_A", sha_gas_a, sha_ctx_a);
    seed_both(db_b, 44.0, "CTX_B", sha_gas_b, sha_ctx_b);

    std::unique_ptr<SqliteConditionsStoreV3> db_a_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_a, db_a_u, err));
    std::shared_ptr<const IConditionsStore> db_a_ro(std::move(db_a_u));
    ConditionsInspector insp_a(db_a_ro);

    // P1-2: defaults.source = "", 2 sources ("geom", "cal"), neither named "base",
    // GasOperatingState unbound -> Open fails AND ExplainAt MUST ALSO fail (not leak db_a!).
    ConditionsBindingConfig cfg_p12{};
    cfg_p12.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg_p12.spec.defaults.source = "";
    cfg_p12.spec.sources["geom"] = ConditionsBindingSource{"geom", "db", db_a};
    cfg_p12.spec.sources["cal"] = ConditionsBindingSource{"cal", "db", db_b};
    ConditionsBindingRule rb_ctx{};
    rb_ctx.condition_type = StationContext::kTypeId;
    rb_ctx.source_alias = "cal";
    cfg_p12.spec.bindings[StationContext::kTypeId] = rb_ctx;

    std::unique_ptr<ConditionsProvider> p_fail;
    ConditionsReceipt rec_fail{};
    REQUIRE(ConditionsProvider::Open(cfg_p12, p_fail, err));
    REQUIRE_FALSE(p_fail->ExplainReceipt(kT0, rec_fail, err));
    REQUIRE_FALSE(insp_a.ExplainAt(cfg_p12, kT0, rec_fail, err));

    // P1-3: db_path = db_a, defaults.source = "geom", explicit sources["base"] = db_b.
    // StationContext bound to "base" MUST resolve sha_ctx_b (from db_b), NOT db_a!
    ConditionsBindingConfig cfg_p13{};
    cfg_p13.db_path = db_a;
    cfg_p13.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg_p13.spec.defaults.source = "geom";
    cfg_p13.spec.sources["geom"] = ConditionsBindingSource{"geom", "db", db_a};
    cfg_p13.spec.sources["base"] = ConditionsBindingSource{"base", "db", db_b};
    ConditionsBindingRule rb_base{};
    rb_base.condition_type = StationContext::kTypeId;
    rb_base.source_alias = "base";
    cfg_p13.spec.bindings[StationContext::kTypeId] = rb_base;

    std::unique_ptr<ConditionsProvider> p13_open, p13_from;
    REQUIRE(ConditionsProvider::Open(cfg_p13, p13_open, err));
    ConditionsReceipt rec13_open{};
    REQUIRE(p13_open->ExplainReceipt(kT0, rec13_open, err));
    auto find_sha = [](const ConditionsReceipt& r, std::string_view ct) {
      for (const auto& e : r.entries) {
        if (e.condition_type == ct && !e.payload_sha256s.empty()) return e.payload_sha256s[0];
      }
      return std::string{};
    };
    REQUIRE(find_sha(rec13_open, GasOperatingState::kTypeId) == sha_gas_a);
    REQUIRE(find_sha(rec13_open, StationContext::kTypeId) == sha_ctx_b);

    REQUIRE(ConditionsProvider::OpenFromStores(cfg_p13, db_a_ro, nullptr, p13_from, err));
    ConditionsReceipt rec13_from{};
    REQUIRE(p13_from->ExplainReceipt(kT0, rec13_from, err));
    REQUIRE(find_sha(rec13_from, GasOperatingState::kTypeId) == sha_gas_a);
    REQUIRE(find_sha(rec13_from, StationContext::kTypeId) == sha_ctx_b);
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 7 P0-1 P0-2 P1-2 P1-3 P1-4: Base alias hijack, holdover clock jump, unlocked overlay timeline hijack, OpenFromStores leak, reverted bracket",
          "[v3][provider][s4_round7]") {
  namespace fs = std::filesystem;
  using Catch::Matchers::WithinAbs;
  RegisterBuiltinConditionTypes();
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r7_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);
  std::string err;

  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    return doc;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument doc;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), doc, err));
    return doc;
  };
  auto find_sha = [](const ConditionsReceipt& r, std::string_view ct) {
    for (const auto& e : r.entries) {
      if (e.condition_type == ct && !e.payload_sha256s.empty()) return e.payload_sha256s[0];
    }
    return std::string{};
  };

  // P0-1 & P1-3:
  {
    const std::string db_a = (tmp / "ms_a_r7.cond.db").string();
    const std::string db_b = (tmp / "ms_b_r7.cond.db").string();
    const std::int64_t kT0 = 100LL * 1'000'000'000LL;
    std::string sha_gas_a, sha_ctx_a, sha_gas_b, sha_ctx_b;

    auto seed = [&](const std::string& dbp, double temp_c, const std::string& lbl,
                    std::string& gsha, std::string& csha) {
      StationMetaRecord sm{};
      sm.station_id = "r7-ms";
      sm.db_instance_uuid = dbp;
      std::unique_ptr<SqliteConditionsStoreV3> w;
      REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
      for (const auto& c : {gas_codec, ctx_codec}) {
        REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
        REQUIRE(w->EnsureTimeline(
            {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0},
            err));
      }
      REQUIRE(w->PutPayload(make_gas(temp_c), PayloadFormat::kJsonZst, 0, gsha, err));
      REQUIRE(w->PutPayload(make_ctx(lbl), PayloadFormat::kJsonZst, 0, csha, err));
      std::uint64_t os = 0, ls = 0;
      REQUIRE(w->InsertWindow(
          {GasOperatingState::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, gsha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      REQUIRE(w->InsertWindow(
          {StationContext::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, csha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      w->Close();
    };
    seed(db_a, 11.0, "A", sha_gas_a, sha_ctx_a);
    seed(db_b, 44.0, "B", sha_gas_b, sha_ctx_b);

    // P0-1: db_path = db_a, defaults.source = "", sources["geom"] = db_a, sources["base"] = db_b.
    // StationContext bound to "base" MUST resolve from db_b (sha_ctx_b), NOT db_a!
    ConditionsBindingConfig cfg_p01{};
    cfg_p01.db_path = db_a;
    cfg_p01.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg_p01.spec.defaults.source = "";
    cfg_p01.spec.sources["geom"] = ConditionsBindingSource{"geom", "db", db_a};
    cfg_p01.spec.sources["base"] = ConditionsBindingSource{"base", "db", db_b};
    ConditionsBindingRule rb_ctx{};
    rb_ctx.condition_type = StationContext::kTypeId;
    rb_ctx.source_alias = "base";
    cfg_p01.spec.bindings[StationContext::kTypeId] = rb_ctx;

    std::unique_ptr<ConditionsProvider> p01_open, p01_from;
    REQUIRE(ConditionsProvider::Open(cfg_p01, p01_open, err));
    ConditionsReceipt r01{};
    REQUIRE(p01_open->ExplainReceipt(kT0, r01, err));
    REQUIRE(find_sha(r01, StationContext::kTypeId) == sha_ctx_b);
    REQUIRE(find_sha(r01, GasOperatingState::kTypeId) == sha_gas_a);

    std::unique_ptr<SqliteConditionsStoreV3> db_a_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_a, db_a_u, err));
    std::shared_ptr<const IConditionsStore> db_a_ro(std::move(db_a_u));
    REQUIRE(ConditionsProvider::OpenFromStores(cfg_p01, db_a_ro, nullptr, p01_from, err));
    ConditionsReceipt r01_fs{};
    REQUIRE(p01_from->ExplainReceipt(kT0, r01_fs, err));
    REQUIRE(find_sha(r01_fs, StationContext::kTypeId) == sha_ctx_b);

    // P1-3: OpenFromStores with db_path unset, defaults.source="", >=2 non-"base" sources ("geom", "cal"),
    // and GasOperatingState unbound MUST fail (not silently leak db_a_ro)!
    ConditionsBindingConfig cfg_p13{};
    cfg_p13.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg_p13.spec.defaults.source = "";
    cfg_p13.spec.sources["geom"] = ConditionsBindingSource{"geom", "db", db_a};
    cfg_p13.spec.sources["cal"] = ConditionsBindingSource{"cal", "db", db_b};
    ConditionsBindingRule rb_cal{};
    rb_cal.condition_type = StationContext::kTypeId;
    rb_cal.source_alias = "cal";
    cfg_p13.spec.bindings[StationContext::kTypeId] = rb_cal;

    std::unique_ptr<ConditionsProvider> p13_fs;
    REQUIRE(ConditionsProvider::OpenFromStores(cfg_p13, db_a_ro, nullptr, p13_fs, err));
    ConditionsReceipt r13_fs{};
    REQUIRE_FALSE(p13_fs->ExplainReceipt(kT0, r13_fs, err));
  }

  // P0-2 (via ResolveBracketedWithCut locked revert path): unsynced_holdover -> synced_ntp MUST NOT interpolate!
  {
    const std::string db_cq = (tmp / "cq_r7.cond.db").string();
    const std::string ovl_cq = (tmp / "cq_ovl_r7.cond.db").string();
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT130 = 130LL * 1'000'000'000LL;
    const std::int64_t kT160 = 160LL * 1'000'000'000LL;

    StationMetaRecord sm{};
    sm.station_id = "r7-cq";
    sm.db_instance_uuid = "r7-cq-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_cq, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));

    std::string sha20, sha40;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha20, err));
    REQUIRE(w->PutPayload(make_gas(40.0), PayloadFormat::kJsonZst, 0, sha40, err));
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT100, std::nullopt, false, false, 1U, sha20,
         std::nullopt, std::nullopt, 0, ClockQuality::kUnsyncedHoldover, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT160, std::nullopt, false, false, 1U, sha40,
         std::nullopt, std::nullopt, 0, ClockQuality::kSyncedNtp, 0, "", "", "t", "{}"},
        os, ls, err));
    ConditionSetRecord cs_lk{};
    cs_lk.condition_set = "V_CQ_LOCK";
    cs_lk.locked = true;
    cs_lk.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_lk.cuts[sm.db_instance_uuid] = os;
    REQUIRE(w->UpsertConditionSet(cs_lk, true, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r7-cq-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_cq, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 0, 300LL * 1'000'000'000LL, false, true,
         1U, "", std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t",
         "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig cfg_cq{};
    cfg_cq.db_path = db_cq;
    cfg_cq.candidate_overlay_paths = {ovl_cq};
    cfg_cq.spec.defaults.condition_set = "V_CQ_LOCK";
    cfg_cq.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
    cfg_cq.spec.defaults.max_interp_gap_s = 120.0;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(cfg_cq, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    std::shared_ptr<const ConditionsSlice> s130;
    REQUIRE(prov->AcquireSlice(kT130, s130, err));
    // Holdover -> NTP jump MUST clamp to step_hold (20.0 C), NEVER interpolate to 30.0 C!
    REQUIRE_THAT(s130->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(20.0, 1e-9));
  }

  // P1-2: QuerySwimlanes MUST decouple base_store ConditionSet (reconciled) from overlay ConditionSet (exp_ovl)!
  {
    const std::string base_db = (tmp / "base_r7_p12.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_r7_p12.cond.db").string();
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    const std::int64_t kT300 = 300LL * 1'000'000'000LL;

    StationMetaRecord sm{};
    sm.station_id = "r7-p12";
    sm.db_instance_uuid = "r7-p12-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    std::string sha_rec;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(25.0), PayloadFormat::kJsonZst, 0, sha_rec, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, 0, kT300, false, false, 1U, sha_rec,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    ConditionSetRecord cs_base{};
    cs_base.condition_set = "LOCKED_V1";
    cs_base.locked = true;
    cs_base.members[GasOperatingState::kTypeId] = kTimelineReconciled;
    cs_base.cuts[sm.db_instance_uuid] = os;
    REQUIRE(w->UpsertConditionSet(cs_base, true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r7-p12-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, "exp_ovl", std::string(kTimelineOnline), "overlay_bounded",
         "", 0},
        err));
    std::string sha_ovl;
    REQUIRE(ow->PutPayload(make_gas(77.0), PayloadFormat::kJsonZst, 0, sha_ovl, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, "exp_ovl", kT100, kT200, false, false, 1U, sha_ovl,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    ConditionSetRecord cs_ovl{};
    cs_ovl.condition_set = "LOCKED_V1";
    cs_ovl.locked = false;
    cs_ovl.members[GasOperatingState::kTypeId] = "exp_ovl";
    REQUIRE(ow->UpsertConditionSet(cs_ovl, false, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    std::unique_ptr<SqliteConditionsStoreV3> base_u, ovl_u;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, base_u, err));
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl_db, ovl_u, err));
    ConditionsInspector insp(std::shared_ptr<const IConditionsStore>(std::move(base_u)));
    std::vector<SwimlaneSeries> sw;
    REQUIRE(insp.QuerySwimlanes(
        {GasOperatingState::kTypeId}, "LOCKED_V1", 0, kT300, 0U, sw, err,
        std::shared_ptr<const IConditionsStore>(std::move(ovl_u))));
    REQUIRE(sw.size() == 1U);
    bool saw_rec_pre = false, saw_ovl_mid = false;
    for (const auto& sp : sw[0].spans) {
      if (sp.valid_from_ns == 0 && sp.valid_to_ns == kT100 && sp.payload_sha256 == sha_rec) {
        saw_rec_pre = true;
      }
      if (sp.valid_from_ns == kT100 && sp.valid_to_ns == kT200 && sp.payload_sha256 == sha_ovl) {
        saw_ovl_mid = true;
      }
    }
    REQUIRE(saw_rec_pre);
    REQUIRE(saw_ovl_mid);
  }

  // P1-4: Overlay boxcar [40s, 60s) reverted by revert_range [40s, 60s) MUST NOT block base
  // linear interpolation between 0s (20.0) and 100s (40.0) -> 50s MUST be 30.0!
  {
    const std::string base_db = (tmp / "base_r7_p14.cond.db").string();
    const std::string ovl_db = (tmp / "ovl_r7_p14.cond.db").string();
    const std::int64_t kT40 = 40LL * 1'000'000'000LL;
    const std::int64_t kT50 = 50LL * 1'000'000'000LL;
    const std::int64_t kT60 = 60LL * 1'000'000'000LL;
    const std::int64_t kT100 = 100LL * 1'000'000'000LL;

    StationMetaRecord sm{};
    sm.station_id = "r7-p14";
    sm.db_instance_uuid = "r7-p14-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(w->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    std::string sha20, sha40, sha99;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->PutPayload(make_gas(20.0), PayloadFormat::kJsonZst, 0, sha20, err));
    REQUIRE(w->PutPayload(make_gas(40.0), PayloadFormat::kJsonZst, 0, sha40, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, 0, std::nullopt, false, false, 1U, sha20,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT100, std::nullopt, false, false, 1U, sha40,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r7-p14-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    REQUIRE(ow->EnsureTypeRegistered(gas_codec->Traits(), gas_codec->Traits().schema_json, 0, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    REQUIRE(ow->EnsureTimeline(
        {GasOperatingState::kTypeId, kTimelineReconciled, std::string(kTimelineOnline),
         "overlay_bounded", "", 0},
        err));
    REQUIRE(ow->PutPayload(make_gas(99.0), PayloadFormat::kJsonZst, 0, sha99, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT40, kT60, false, false, 1U, sha99,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineReconciled, kT40, kT60, false, true, 1U, "",
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig cfg{};
    cfg.db_path = base_db;
    cfg.candidate_overlay_paths = {ovl_db};
    cfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    cfg.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
    cfg.spec.defaults.max_interp_gap_s = 200.0;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(cfg, prov, err));
    const auto gas_slot = prov->ResolveSlot(GasOperatingState::kTypeId);

    std::shared_ptr<const ConditionsSlice> s50;
    REQUIRE(prov->AcquireSlice(kT50, s50, err));
    REQUIRE_THAT(s50->Get<GasOperatingState>(gas_slot)->box_temp_c, WithinAbs(30.0, 1e-9));
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 8 F-01 F-02 F-03: Explicit non-base source path, QuerySwimlanes partial overlay CS, and boot_session_seq barrier",
          "[v3][provider][s4_round8]") {
  RegisterBuiltinConditionTypes();
  namespace fs = std::filesystem;
  const fs::path tmp =
      fs::temp_directory_path() /
      ("muon_v3_r8_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  const auto align_codec = ConditionTypeRegistry::Instance().FindCodec(PlanarAlignment::kTypeId);
  const auto att_codec = ConditionTypeRegistry::Instance().FindCodec(StationAttitude::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);
  REQUIRE(align_codec != nullptr);
  REQUIRE(att_codec != nullptr);
  std::string err;

  auto make_gas = [&](double temp_c) {
    GasOperatingState g{};
    g.box_temp_c = temp_c;
    g.ambient_baro_kpa = 101.2;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument doc;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), doc, err));
    return doc;
  };
  auto make_ctx = [&](const std::string& label) {
    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = label;
    c.origin_tier = "commissioned_default";
    ConditionDocument doc;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), doc, err));
    return doc;
  };
  auto make_align = [&](double dx_mm) {
    PlanarAlignment a{};
    PlanarChamberAlignment ch{};
    ch.chamber_id = 0U;
    ch.dx_mm = dx_mm;
    a.chambers.push_back(ch);
    ConditionDocument doc;
    REQUIRE(align_codec->Decompile(&a, MakeMeta(), doc, err));
    return doc;
  };
  auto make_att = [&](double qx) {
    StationAttitude a{};
    a.q_xyzw = {qx, 0.0, 0.0, std::sqrt(std::max(0.0, 1.0 - qx * qx))};
    ConditionDocument doc;
    REQUIRE(att_codec->Decompile(&a, MakeMeta(), doc, err));
    return doc;
  };
  auto find_entry = [](const ConditionsReceipt& r, std::string_view ct)
      -> const ConditionResolutionEntry* {
    for (const auto& e : r.entries) {
      if (e.condition_type == ct) return &e;
    }
    return nullptr;
  };

  // F-01: db_path = db_main, while spec.sources configures explicit src.path = db_geom (!= db_main).
  // Neither Case 2 (defaults.source="" + sources["base"]=db_geom) nor Case 3 (defaults.source="geom"
  // + sources["geom"]=db_geom) may hijack src.alias to db_main!
  {
    const std::string db_main = (tmp / "f01_main.cond.db").string();
    const std::string db_geom = (tmp / "f01_geom.cond.db").string();
    const std::int64_t kT0 = 100LL * 1'000'000'000LL;
    std::string sha_gas_main, sha_ctx_main, sha_gas_geom, sha_ctx_geom;

    auto seed = [&](const std::string& dbp, double temp_c, const std::string& lbl,
                    std::string& gsha, std::string& csha) {
      StationMetaRecord sm{};
      sm.station_id = "r8-f01";
      sm.db_instance_uuid = dbp;
      std::unique_ptr<SqliteConditionsStoreV3> w;
      REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
      for (const auto& c : {gas_codec, ctx_codec}) {
        REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
        REQUIRE(w->EnsureTimeline(
            {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0},
            err));
      }
      REQUIRE(w->PutPayload(make_gas(temp_c), PayloadFormat::kJsonZst, 0, gsha, err));
      REQUIRE(w->PutPayload(make_ctx(lbl), PayloadFormat::kJsonZst, 0, csha, err));
      std::uint64_t os = 0, ls = 0;
      REQUIRE(w->InsertWindow(
          {GasOperatingState::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, gsha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      REQUIRE(w->InsertWindow(
          {StationContext::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, csha,
           std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
          os, ls, err));
      w->Close();
    };
    seed(db_main, 21.0, "MAIN_CTX", sha_gas_main, sha_ctx_main);
    seed(db_geom, 55.0, "GEOM_CTX", sha_gas_geom, sha_ctx_geom);

    std::unique_ptr<SqliteConditionsStoreV3> st_main_ro;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_main, st_main_ro, err));
    std::shared_ptr<const IConditionsStore> sp_main(std::move(st_main_ro));

    // Case 2: defaults.source="", sources["base"] = db:db_geom, bindings["station.context"] = "base"
    {
      ConditionsBindingConfig cfg{};
      cfg.db_path = db_main;
      cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
      cfg.spec.defaults.source = "";
      cfg.spec.sources["base"] = ConditionsBindingSource{"base", "db", db_geom};
      ConditionsBindingRule rb{};
      rb.condition_type = StationContext::kTypeId;
      rb.source_alias = "base";
      cfg.spec.bindings[StationContext::kTypeId] = rb;

      const auto verify_case2 = [&](ConditionsProvider& prov, const char* tag) {
        std::shared_ptr<const ConditionsSlice> sl;
        INFO(tag << " err=" << err);
        REQUIRE(prov.AcquireSlice(kT0 + 1'000'000'000LL, sl, err));
        CHECK(sl->Get<StationContext>(prov.ResolveSlot(StationContext::kTypeId))->regime_label ==
              "GEOM_CTX");
        CHECK_THAT(sl->Get<GasOperatingState>(prov.ResolveSlot(GasOperatingState::kTypeId))
                       ->box_temp_c,
                   WithinAbs(21.0, 1e-9));
        const auto* ce = find_entry(sl->receipt, StationContext::kTypeId);
        const auto* ge = find_entry(sl->receipt, GasOperatingState::kTypeId);
        REQUIRE(ce != nullptr);
        REQUIRE(ge != nullptr);
        CHECK(ce->source_target == db_geom);
        CHECK(ge->source_target == db_main);
      };

      std::unique_ptr<ConditionsProvider> p_open, p_from;
      REQUIRE(ConditionsProvider::Open(cfg, p_open, err));
      verify_case2(*p_open, "F01 Case2 Open");

      REQUIRE(ConditionsProvider::OpenFromStores(cfg, sp_main, nullptr, p_from, err));
      verify_case2(*p_from, "F01 Case2 OpenFromStores");

      ConditionsInspector insp(sp_main);
      ConditionsReceipt rec{};
      REQUIRE(insp.ExplainAt(cfg, kT0 + 1'000'000'000LL, rec, err));
      const auto* ce = find_entry(rec, StationContext::kTypeId);
      REQUIRE(ce != nullptr);
      CHECK(ce->source_target == db_geom);
      REQUIRE(!ce->payload_sha256s.empty());
      CHECK(ce->payload_sha256s[0] == sha_ctx_geom);
    }

    // Case 3: defaults.source="geom", sources["geom"] = db:db_geom, bindings["station.context"]="geom"
    {
      ConditionsBindingConfig cfg{};
      cfg.db_path = db_main;
      cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
      cfg.spec.defaults.source = "geom";
      cfg.spec.sources["geom"] = ConditionsBindingSource{"geom", "db", db_geom};
      ConditionsBindingRule rb{};
      rb.condition_type = StationContext::kTypeId;
      rb.source_alias = "geom";
      cfg.spec.bindings[StationContext::kTypeId] = rb;

      const auto verify_case3 = [&](ConditionsProvider& prov, const char* tag) {
        std::shared_ptr<const ConditionsSlice> sl;
        INFO(tag << " err=" << err);
        REQUIRE(prov.AcquireSlice(kT0 + 1'000'000'000LL, sl, err));
        CHECK(sl->Get<StationContext>(prov.ResolveSlot(StationContext::kTypeId))->regime_label ==
              "GEOM_CTX");
        const auto* ce = find_entry(sl->receipt, StationContext::kTypeId);
        REQUIRE(ce != nullptr);
        CHECK(ce->source_target == db_geom);
      };

      std::unique_ptr<ConditionsProvider> p_open, p_from;
      REQUIRE(ConditionsProvider::Open(cfg, p_open, err));
      verify_case3(*p_open, "F01 Case3 Open");

      REQUIRE(ConditionsProvider::OpenFromStores(cfg, sp_main, nullptr, p_from, err));
      verify_case3(*p_from, "F01 Case3 OpenFromStores");

      ConditionsInspector insp(sp_main);
      ConditionsReceipt rec{};
      REQUIRE(insp.ExplainAt(cfg, kT0 + 1'000'000'000LL, rec, err));
      const auto* ce = find_entry(rec, StationContext::kTypeId);
      REQUIRE(ce != nullptr);
      CHECK(ce->source_target == db_geom);
      REQUIRE(!ce->payload_sha256s.empty());
      CHECK(ce->payload_sha256s[0] == sha_ctx_geom);
    }
  }

  // F-02: Base defines locked ConditionSet "V1" (`station.context -> study_ctx`, `planar.alignment -> reconciled`).
  // Overlay defines unlocked same-name "V1" remapping ONLY `planar.alignment -> study_ovl` (omitting `station.context`)
  // AND has a poison row in `station.context / reconciled`. QuerySwimlanes must NOT pick up `OVL_RECON_POISON`!
  {
    const std::string base_db = (tmp / "f02_base.cond.db").string();
    const std::string ovl_db = (tmp / "f02_ovl.cond.db").string();
    const std::int64_t kT200 = 200LL * 1'000'000'000LL;
    std::string sha_ctx_study, sha_ctx_poison, sha_al_rec, sha_al_ovl;

    StationMetaRecord sm{};
    sm.station_id = "r8-f02";
    sm.db_instance_uuid = "r8-f02-base-uuid-0001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(base_db, sm, w, err));
    for (const auto& c : {ctx_codec, align_codec}) {
      REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline(
          {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(w->EnsureTimeline(
          {c->Traits().condition_type, kTimelineReconciled, std::string(kTimelineOnline),
           "overlay_bounded", "", 0},
          err));
    }
    REQUIRE(w->EnsureTimeline(
        {StationContext::kTypeId, "study_ctx", std::string(kTimelineOnline), "overlay_bounded",
         "", 0},
        err));
    REQUIRE(w->PutPayload(make_ctx("STUDY_CTX_OK"), PayloadFormat::kJsonZst, 0, sha_ctx_study, err));
    REQUIRE(w->PutPayload(make_align(0.1), PayloadFormat::kJsonZst, 0, sha_al_rec, err));
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, "study_ctx", 0, kT200, false, false, 1U, sha_ctx_study,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {PlanarAlignment::kTypeId, kTimelineReconciled, 0, kT200, false, false, 1U, sha_al_rec,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    ConditionSetRecord bcs{};
    bcs.condition_set = "V1";
    bcs.members[StationContext::kTypeId] = "study_ctx";
    bcs.members[PlanarAlignment::kTypeId] = kTimelineReconciled;
    bcs.author = "t";
    REQUIRE(w->UpsertConditionSet(bcs, true, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    StationMetaRecord om = sm;
    om.db_instance_uuid = "r8-f02-ovl-uuid-00001";
    om.deployment_tier = "candidate_overlay";
    std::unique_ptr<SqliteConditionsStoreV3> ow;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(ovl_db, om, ow, err));
    for (const auto& c : {ctx_codec, align_codec}) {
      REQUIRE(ow->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
      REQUIRE(ow->EnsureTimeline(
          {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
      REQUIRE(ow->EnsureTimeline(
          {c->Traits().condition_type, kTimelineReconciled, std::string(kTimelineOnline),
           "overlay_bounded", "", 0},
          err));
    }
    REQUIRE(ow->EnsureTimeline(
        {PlanarAlignment::kTypeId, "study_ovl", std::string(kTimelineOnline), "overlay_bounded",
         "", 0},
        err));
    REQUIRE(
        ow->PutPayload(make_ctx("OVL_RECON_POISON"), PayloadFormat::kJsonZst, 0, sha_ctx_poison, err));
    REQUIRE(ow->PutPayload(make_align(2.5), PayloadFormat::kJsonZst, 0, sha_al_ovl, err));
    REQUIRE(ow->InsertWindow(
        {StationContext::kTypeId, kTimelineReconciled, 0, kT200, false, false, 1U, sha_ctx_poison,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    REQUIRE(ow->InsertWindow(
        {PlanarAlignment::kTypeId, "study_ovl", 0, kT200, false, false, 1U, sha_al_ovl,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    ConditionSetRecord ocs{};
    ocs.condition_set = "V1";
    ocs.members[PlanarAlignment::kTypeId] = "study_ovl";
    ocs.author = "t";
    REQUIRE(ow->UpsertConditionSet(ocs, false, err));
    REQUIRE(ow->CheckpointWal(true, err));
    ow->Close();

    ConditionsBindingConfig cfg{};
    cfg.db_path = base_db;
    cfg.candidate_overlay_paths = {ovl_db};
    cfg.spec.defaults.condition_set = "V1";
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(cfg, prov, err));
    std::shared_ptr<const ConditionsSlice> sl;
    REQUIRE(prov->AcquireSlice(50LL * 1'000'000'000LL, sl, err));
    CHECK(sl->Get<StationContext>(prov->ResolveSlot(StationContext::kTypeId))->regime_label ==
          "STUDY_CTX_OK");
    CHECK_THAT(sl->Get<PlanarAlignment>(prov->ResolveSlot(PlanarAlignment::kTypeId))
                   ->chambers[0]
                   .dx_mm,
               WithinAbs(2.5, 1e-9));

    std::unique_ptr<SqliteConditionsStoreV3> bro, oro;
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(base_db, bro, err));
    REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(ovl_db, oro, err));
    ConditionsInspector insp(std::shared_ptr<const IConditionsStore>(std::move(bro)));
    std::vector<SwimlaneSeries> sw;
    REQUIRE(insp.QuerySwimlanes(
        {StationContext::kTypeId, PlanarAlignment::kTypeId}, "V1", 0, kT200, 0U, sw, err,
        std::shared_ptr<const IConditionsStore>(std::move(oro))));
    REQUIRE(sw.size() == 2U);
    REQUIRE(sw[0].condition_type == StationContext::kTypeId);
    REQUIRE(sw[0].spans.size() == 1U);
    CHECK(sw[0].spans[0].payload_sha256 == sha_ctx_study);
    REQUIRE(sw[1].condition_type == PlanarAlignment::kTypeId);
    REQUIRE(sw[1].spans.size() == 1U);
    CHECK(sw[1].spans[0].payload_sha256 == sha_al_ovl);
  }

  // F-03: Two unsynced_holdover point samples from different boot_session_seq MUST NOT interpolate!
  {
    const std::string db_bs = (tmp / "f03_boot.cond.db").string();
    StationMetaRecord sm{};
    sm.station_id = "r8-f03";
    sm.db_instance_uuid = "r8-f03-uuid-0000001";
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(db_bs, sm, w, err));
    REQUIRE(w->EnsureTypeRegistered(att_codec->Traits(), att_codec->Traits().schema_json, 0, err));
    REQUIRE(w->EnsureTimeline(
        {StationAttitude::kTypeId, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));

    BootSessionRecord bs1{}, bs2{};
    REQUIRE(w->OpenBootSession("boot-1", "daq", 1000, 0, ClockQuality::kUnsyncedHoldover, bs1, err));
    REQUIRE(w->OpenBootSession("boot-2", "daq", 2000, 0, ClockQuality::kUnsyncedHoldover, bs2, err));
    REQUIRE(bs1.boot_session_seq == 1U);
    REQUIRE(bs2.boot_session_seq == 2U);

    std::string sha1, sha2, sha3;
    REQUIRE(w->PutPayload(make_att(0.10), PayloadFormat::kJsonZst, 0, sha1, err));
    REQUIRE(w->PutPayload(make_att(0.50), PayloadFormat::kJsonZst, 0, sha2, err));
    REQUIRE(w->PutPayload(make_att(0.90), PayloadFormat::kJsonZst, 0, sha3, err));

    const std::int64_t kT10 = 10LL * 1'000'000'000LL;
    const std::int64_t kT20 = 20LL * 1'000'000'000LL;
    const std::int64_t kT30 = 30LL * 1'000'000'000LL;
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT10, std::nullopt, false, false, 1U, sha1,
         std::nullopt, bs1.boot_session_seq, 0, ClockQuality::kUnsyncedHoldover, kT10, "", "",
         "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT20, std::nullopt, false, false, 1U, sha2,
         std::nullopt, bs2.boot_session_seq, 0, ClockQuality::kUnsyncedHoldover, kT20, "", "",
         "t", "{}"},
        os, ls, err));
    REQUIRE(w->InsertWindow(
        {StationAttitude::kTypeId, kTimelineOnline, kT30, std::nullopt, false, false, 1U, sha3,
         std::nullopt, bs2.boot_session_seq, 0, ClockQuality::kUnsyncedHoldover, kT30, "", "",
         "t", "{}"},
        os, ls, err));

    ConditionSetRecord cs{};
    cs.condition_set = "BOOT_LOCK";
    cs.members[StationAttitude::kTypeId] = kTimelineOnline;
    cs.author = "t";
    REQUIRE(w->UpsertConditionSet(cs, true, err));
    REQUIRE(w->CheckpointWal(true, err));
    w->Close();

    ConditionsBindingConfig cfg{};
    cfg.db_path = db_bs;
    cfg.spec.defaults.condition_set = "BOOT_LOCK";
    cfg.spec.defaults.eval_mode = ConditionsEvalMode::kBracketedInterp;
    cfg.spec.defaults.max_interp_gap_s = 120.0;
    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(cfg, prov, err));
    const auto att_slot = prov->ResolveSlot(StationAttitude::kTypeId);

    // [10s, 20s): boot_session_seq 1 != 2 -> MUST clamp to 0.10 (NOT interpolate to 0.30)!
    std::shared_ptr<const ConditionsSlice> s15;
    REQUIRE(prov->AcquireSlice(15LL * 1'000'000'000LL, s15, err));
    CHECK_THAT(s15->Get<StationAttitude>(att_slot)->q_xyzw[0], WithinAbs(0.10, 1e-9));

    // [20s, 30s): same boot_session_seq 2 == 2 -> MUST interpolate to ~0.70!
    std::shared_ptr<const ConditionsSlice> s25;
    REQUIRE(prov->AcquireSlice(25LL * 1'000'000'000LL, s25, err));
    CHECK(s25->Get<StationAttitude>(att_slot)->q_xyzw[0] > 0.65);
    CHECK(s25->Get<StationAttitude>(att_slot)->q_xyzw[0] < 0.78);
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 11 P1: Unknown source_alias in defaults or bindings fails fast",
          "[v3][provider][s4_round11]") {
  namespace fs = std::filesystem;
  RegisterBuiltinConditionTypes();
  const fs::path tmp = fs::temp_directory_path() /
                       ("muon_v3_s4_r11_" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  const auto ctx_codec = ConditionTypeRegistry::Instance().FindCodec(StationContext::kTypeId);
  REQUIRE(gas_codec != nullptr);
  REQUIRE(ctx_codec != nullptr);
  std::string err;

  const std::string db_main = (tmp / "r11_main.cond.db").string();
  const std::string db_aux = (tmp / "r11_aux.cond.db").string();
  const std::int64_t kT0 = 100LL * 1'000'000'000LL;

  auto seed_db = [&](const std::string& dbp) {
    StationMetaRecord sm{};
    sm.station_id = "r11-station";
    sm.db_instance_uuid = dbp;
    std::unique_ptr<SqliteConditionsStoreV3> w;
    REQUIRE(SqliteConditionsStoreV3::CreateEmptyWriter(dbp, sm, w, err));
    for (const auto& c : {gas_codec, ctx_codec}) {
      REQUIRE(w->EnsureTypeRegistered(c->Traits(), c->Traits().schema_json, 0, err));
      REQUIRE(w->EnsureTimeline(
          {c->Traits().condition_type, kTimelineOnline, std::nullopt, "since_stream", "", 0}, err));
    }
    GasOperatingState g{};
    g.box_temp_c = 22.0;
    g.ambient_baro_kpa = 101.3;
    g.chamber_mesh_hv_v = {530.0};
    g.chamber_mesh_current_na = {10.0};
    g.hv_state = "on";
    ConditionDocument gdoc;
    REQUIRE(gas_codec->Decompile(&g, MakeMeta(), gdoc, err));
    std::string gsha;
    REQUIRE(gdoc.ComputeParamsCanonicalSha256(gsha, err));
    REQUIRE(w->PutPayload(gdoc, PayloadFormat::kJsonZst, 0, gsha, err));
    std::uint64_t os = 0, ls = 0;
    REQUIRE(w->InsertWindow(
        {GasOperatingState::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, gsha,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));

    StationContext c{};
    c.noise_level = "quiet";
    c.motion_state = "stationary";
    c.regime_label = "R11_BASE";
    c.origin_tier = "commissioned_default";
    ConditionDocument cdoc;
    REQUIRE(ctx_codec->Decompile(&c, MakeMeta(), cdoc, err));
    std::string csha;
    REQUIRE(w->PutPayload(cdoc, PayloadFormat::kJsonZst, 0, csha, err));
    REQUIRE(w->InsertWindow(
        {StationContext::kTypeId, kTimelineOnline, kT0, std::nullopt, false, false, 1U, csha,
         std::nullopt, std::nullopt, 0, ClockQuality::kOfflineAuthored, 0, "", "", "t", "{}"},
        os, ls, err));
    w->Close();
  };

  seed_db(db_main);
  seed_db(db_aux);

  std::unique_ptr<SqliteConditionsStoreV3> ro;
  REQUIRE(SqliteConditionsStoreV3::OpenReadOnly(db_main, ro, err));
  std::shared_ptr<const IConditionsStore> base_ro(std::move(ro));

  // (1) Open with unknown binding source_alias = "bogus_src" -> MUST fail fast
  {
    ConditionsBindingConfig cfg{};
    cfg.db_path = db_main;
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    ConditionsBindingRule rb{};
    rb.condition_type = GasOperatingState::kTypeId;
    rb.source_alias = "bogus_src";
    cfg.spec.bindings[GasOperatingState::kTypeId] = rb;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE_FALSE(ConditionsProvider::Open(cfg, prov, err));
  }

  // (2) Open with unknown defaults.source = "bogus_default_src" -> MUST fail fast
  {
    ConditionsBindingConfig cfg{};
    cfg.db_path = db_main;
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg.spec.defaults.source = "bogus_default_src";

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE_FALSE(ConditionsProvider::Open(cfg, prov, err));
  }

  // (3) OpenFromStores with unknown binding source_alias = "bogus_bind_src" -> MUST fail fast
  {
    ConditionsBindingConfig cfg{};
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    ConditionsBindingRule rb{};
    rb.condition_type = GasOperatingState::kTypeId;
    rb.source_alias = "bogus_bind_src";
    cfg.spec.bindings[GasOperatingState::kTypeId] = rb;

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE_FALSE(ConditionsProvider::OpenFromStores(cfg, base_ro, nullptr, prov, err));
  }

  // (4) Non-empty spec.sources without "base" + defaults.source = "base" -> MUST fail fast
  {
    ConditionsBindingConfig cfg{};
    cfg.db_path = db_main;
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg.spec.defaults.source = "base";
    cfg.spec.sources["aux"] = ConditionsBindingSource{"aux", "db", db_aux};

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE_FALSE(ConditionsProvider::Open(cfg, prov, err));
  }

  // (5) Positive control: db_path set + defaults.source = "base" + empty spec.sources -> succeeds
  {
    ConditionsBindingConfig cfg{};
    cfg.db_path = db_main;
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg.spec.defaults.source = "base";

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::Open(cfg, prov, err));
    std::shared_ptr<const ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(kT0, slice, err));
    CHECK_THAT(slice->Get<GasOperatingState>(prov->ResolveSlot(GasOperatingState::kTypeId))
                   ->box_temp_c,
               WithinAbs(22.0, 1e-9));
  }

  // (6) Round 13 P2-1: kAllowSyntheticDefaults caches SynthesizeDefaultCompiled across repeated
  //     misses & concurrent std::thread calls and preserves identical immutable R2 pointers/SHAs.
  {
    ConditionsBindingConfig cfg{};
    cfg.db_path = db_main;
    cfg.spec.defaults.condition_set = kConditionSetLiveOnline;
    cfg.spec.defaults.missing_policy = MissingPolicy::kAllowSyntheticDefaults;
    cfg.spec.bindings[PlanarPedestal::kTypeId] =
        ConditionsBindingRule{PlanarPedestal::kTypeId, "", "", "", "", std::nullopt, std::nullopt,
                              true};

    std::unique_ptr<ConditionsProvider> prov1, prov2;
    REQUIRE(ConditionsProvider::Open(cfg, prov1, err));
    REQUIRE(ConditionsProvider::Open(cfg, prov2, err));
    const auto ped_slot = prov1->ResolveSlot(PlanarPedestal::kTypeId);

    std::shared_ptr<const ConditionsSlice> s1, s2;
    REQUIRE(prov1->AcquireSlice(kT0 + 1'000'000'000LL, s1, err));
    REQUIRE(prov2->AcquireSlice(kT0 + 2'000'000'000LL, s2, err));
    const auto p1 = s1->GetRaw(ped_slot);
    const auto p2 = s2->GetRaw(ped_slot);
    REQUIRE(p1 != nullptr);
    REQUIRE(p1.get() == p2.get());

    std::vector<std::thread> ths;
    for (int ti = 0; ti < 4; ++ti) {
      ths.emplace_back([&, ti]() {
        std::unique_ptr<ConditionsProvider> lp;
        std::string lerr;
        REQUIRE(ConditionsProvider::Open(cfg, lp, lerr));
        for (int k = 0; k < 5; ++k) {
          std::shared_ptr<const ConditionsSlice> ls;
          REQUIRE(lp->AcquireSlice(kT0 + static_cast<std::int64_t>(ti * 10 + k), ls, lerr));
          REQUIRE(ls->GetRaw(ped_slot).get() == p1.get());
        }
      });
    }
    for (auto& t : ths) t.join();
  }

  fs::remove_all(tmp, ec);
}

TEST_CASE("S4 Round 15 P1-4: pre_iov_grace_s CLAMPED_FORWARD clears reproducible_grade in Pass 2",
          "[v3][provider][s4_round15]") {
  RegisterBuiltinConditionTypes();
  const std::int64_t kT100 = 100LL * 1'000'000'000LL;
  const std::int64_t kT90 = 90LL * 1'000'000'000LL;
  const auto gas_codec = ConditionTypeRegistry::Instance().FindCodec(GasOperatingState::kTypeId);
  REQUIRE(gas_codec != nullptr);

  GasOperatingState g{};
  g.box_temp_c = 25.0;
  g.ambient_baro_kpa = 101.2;
  g.chamber_mesh_hv_v = {530.0};
  g.chamber_mesh_current_na = {10.0};
  g.hv_state = "on";
  ConditionDocument gas_doc;
  std::string err;
  REQUIRE(gas_codec->Decompile(&g, MakeMeta(), gas_doc, err));

  // Base store has window at kT100 (and overlay is attached, forcing Pass 2) -> Pass 2 best_is_p1=true!
  // Overlay-only test too -> Pass 2 best_is_p1=false!
  {
    auto base_k100 = std::make_shared<MockConditionsStore>();
    base_k100->AddWindow(GasOperatingState::kTypeId, kTimelineReconciled, kT100, kOpenEndedValidToNs,
                         std::nullopt, gas_doc);
    auto ovl_empty = std::make_shared<MockConditionsStore>();

    ConditionsBindingConfig cfg{};
    cfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
    cfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;
    cfg.spec.bindings[GasOperatingState::kTypeId] = ConditionsBindingRule{
        GasOperatingState::kTypeId, "", "", "", "", std::nullopt, std::nullopt, true};

    std::unique_ptr<ConditionsProvider> prov;
    REQUIRE(ConditionsProvider::OpenFromStores(cfg, base_k100, ovl_empty, prov, err));

    std::shared_ptr<const ConditionsSlice> slice;
    REQUIRE(prov->AcquireSlice(kT90, slice, err, /*pre_iov_grace_s=*/20.0));
    REQUIRE(slice != nullptr);
    REQUIRE(slice->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    REQUIRE(slice->receipt.pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
    REQUIRE_FALSE(slice->receipt.reproducible_grade);
  }

  // Base store has NO window; overlay has window at kT100 -> Pass 2 resolves overlay under grace!
  auto base_empty = std::make_shared<MockConditionsStore>();
  auto ovl = std::make_shared<MockConditionsStore>();
  ovl->AddWindow(GasOperatingState::kTypeId, kTimelineReconciled, kT100, kOpenEndedValidToNs,
                 std::nullopt, gas_doc);

  ConditionsBindingConfig cfg{};
  cfg.spec.defaults.condition_set = kConditionSetLatestReconciled;
  cfg.spec.defaults.missing_policy = MissingPolicy::kFailFastProduction;
  cfg.spec.bindings[GasOperatingState::kTypeId] = ConditionsBindingRule{
      GasOperatingState::kTypeId, "", "", "", "", std::nullopt, std::nullopt, true};

  std::unique_ptr<ConditionsProvider> prov;
  REQUIRE(ConditionsProvider::OpenFromStores(cfg, base_empty, ovl, prov, err));

  std::shared_ptr<const ConditionsSlice> slice;
  REQUIRE(prov->AcquireSlice(kT90, slice, err, /*pre_iov_grace_s=*/20.0));
  REQUIRE(slice != nullptr);
  REQUIRE(slice->pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE(slice->receipt.pre_iov_clamp_status == PreIovClampStatus::kClampedForward);
  REQUIRE_FALSE(slice->receipt.reproducible_grade);
}
