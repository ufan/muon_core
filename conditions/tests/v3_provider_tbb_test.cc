#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <tbb/parallel_for.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/document.hh"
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
