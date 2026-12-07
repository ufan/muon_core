#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/io/data_sinks.hh"
#include "muon/pipeline/data_endpoint.hh"
#include "muon/pipeline/node_tap.hh"
#include "muon/pipeline/pipeline_compiler.hh"
#include "muon/pipeline/stage_registry.hh"

namespace {

namespace fs = std::filesystem;
using namespace muon::edm;
using namespace muon::pipeline;

class SyntheticFanoutSource final : public IDataSource {
 public:
  explicit SyntheticFanoutSource(std::size_t total_batches, std::size_t sp_per_batch)
      : total_batches_(total_batches), sp_per_batch_(sp_per_batch) {}

  std::string_view Name() const noexcept override { return "SyntheticFanoutSource"; }

  bool DeclareOutputColumns(BatchSchema& schema,
                            std::string_view owner_name,
                            std::string& error_out) const override {
    if (schema.DeclareColumn("events", EventHeader::kTypeName, owner_name, &error_out) ==
        kInvalidSlotId) {
      return false;
    }
    return schema.DeclareColumn("spacepoints.root", SpacePoint::kTypeName, owner_name,
                                &error_out) != kInvalidSlotId;
  }

  bool Open(const BatchSchema& schema, std::string& error_out) override {
    ev_slot_ = schema.FindSlot("events");
    sp_slot_ = schema.FindSlot("spacepoints.root");
    if (ev_slot_ == kInvalidSlotId || sp_slot_ == kInvalidSlotId) {
      error_out = "SyntheticFanoutSource missing declared slots";
      return false;
    }
    cursor_ = 0U;
    return true;
  }

  bool NextBatch(BatchFrame& frame_out,
                 std::uint64_t& batch_id_out,
                 std::uint64_t& seq_no_out,
                 std::uint64_t& event_key_out,
                 bool& eof_out,
                 std::string&) override {
    if (cursor_ >= total_batches_) {
      eof_out = true;
      return true;
    }
    const std::uint64_t bid = cursor_++;
    batch_id_out = bid;
    seq_no_out = bid;
    event_key_out = bid * 100ULL;
    eof_out = false;
    frame_out.set_timestamp_ns(1000000ULL + bid * 1000ULL);

    auto& evs = frame_out.MutableColumn<EventHeader>(ev_slot_);
    evs.clear_keep_capacity();
    EventHeader eh;
    eh.event_key = event_key_out;
    eh.trigger_id = static_cast<std::uint32_t>(bid);
    eh.t0_ns = frame_out.timestamp_ns();
    evs.push_back(eh);

    auto& sps = frame_out.MutableColumn<SpacePoint>(sp_slot_);
    sps.clear_keep_capacity();
    sps.begin_event();
    for (std::size_t i = 0; i < sp_per_batch_; ++i) {
      SpacePoint sp;
      sp.event_key = event_key_out;
      sp.trigger_id = eh.trigger_id;
      sp.x_mm = static_cast<double>(bid) * 0.5 + static_cast<double>(i);
      sp.y_mm = -static_cast<double>(i);
      sp.z_mm = static_cast<double>(i % 3U) * 120.0;
      sp.layer = static_cast<std::int8_t>(i % 3U);
      sps.push_back(sp);
    }
    sps.end_event();
    return true;
  }

  void Close() noexcept override {}
  std::uint64_t TotalBatchesRead() const noexcept override { return cursor_; }

 private:
  std::size_t total_batches_{1200U};
  std::size_t sp_per_batch_{16U};
  std::size_t cursor_{0U};
  SlotId ev_slot_{kInvalidSlotId};
  SlotId sp_slot_{kInvalidSlotId};
};

class FanoutSpacePointRelay final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "TestFanoutRootRelay",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Relays spacepoints into shared branch input column",
        {
            {"sp_in", "spacepoints.root", SpacePoint::kTypeName, true, false},
            {"sp_out", "spacepoints.shared", SpacePoint::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle&,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "sp_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "sp_out", schema, true, error_out);
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext&, std::string&) override {
    const auto& in = frame.ConstColumn<SpacePoint>(in_slot_);
    auto& out = frame.MutableColumn<SpacePoint>(out_slot_);
    out.clear_keep_capacity();
    out.begin_event();
    for (const auto& sp : in.rows()) {
      out.push_back(sp);
    }
    out.end_event();
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
};

class SameTypeBranchTrackStage final : public IStage {
 public:
  StageDescriptor Describe() const override {
    return {
        "TestSameTypeTrackStage",
        NodeKind::kParallelTransform,
        StageConcurrency::kParallel,
        "Emits Track rows with repeated vector growth under concurrent fanout",
        {
            {"sp_in", "spacepoints.shared", SpacePoint::kTypeName, true, false},
            {"tracks_out", "tracks.branch", Track::kTypeName, true, true},
        },
    };
  }

  bool Configure(const StageConfig& cfg,
                 const ConditionsBundle&,
                 const BatchSchema& schema,
                 std::string& error_out) override {
    const auto desc = Describe();
    in_slot_ = ResolveConfiguredSlot(cfg, desc, "sp_in", schema, true, error_out);
    out_slot_ = ResolveConfiguredSlot(cfg, desc, "tracks_out", schema, true, error_out);
    bias_ = cfg.params.GetDouble("bias", 10.0);
    rows_per_batch_ =
        static_cast<std::size_t>(std::max<std::int64_t>(1, cfg.params.GetInt("rows", 64)));
    return in_slot_ != kInvalidSlotId && out_slot_ != kInvalidSlotId;
  }

  bool Process(BatchFrame& frame, StageExecContext&, std::string& error_out) override {
    if (!frame.header_frozen()) {
      error_out = "frame header must be frozen before stage Process";
      return false;
    }
    const auto& in = frame.ConstColumn<SpacePoint>(in_slot_);
    if (in.empty()) {
      error_out = "expected non-empty input SpacePoints";
      return false;
    }
    // Mutate without reserving first to force reallocations before CommitSlotWritten!
    auto& out = frame.MutableColumn<Track>(out_slot_);
    out.clear_keep_capacity();
    if (frame.SlotWritten(out_slot_) || !frame.SlotStaged(out_slot_)) {
      error_out = "slot must be staged (not written) during stage Process";
      return false;
    }
    const double base_x = static_cast<double>(frame.batch_id()) * 0.1 + bias_;
    for (std::size_t i = 0; i < rows_per_batch_; ++i) {
      Track tr;
      tr.event_key = frame.event_key();
      tr.trigger_id = static_cast<std::uint32_t>(frame.batch_id());
      tr.x0_mm = base_x + static_cast<double>(i) * 0.01;
      tr.y0_mm = -bias_;
      tr.kx = 0.05 * static_cast<double>((i % 5U) + 1U);
      tr.ky = -0.02;
      tr.t0_ns = frame.timestamp_ns();
      tr.n_spacepoints = static_cast<std::uint16_t>(in.size());
      out.push_back(tr);
      if ((frame.batch_id() & 1U) == 1U && i == rows_per_batch_ / 2U) {
        std::this_thread::yield();
      }
    }
    return true;
  }

 private:
  SlotId in_slot_{kInvalidSlotId};
  SlotId out_slot_{kInvalidSlotId};
  double bias_{10.0};
  std::size_t rows_per_batch_{64U};
};

class VerifyingTrackSink final : public IDataSink {
 public:
  VerifyingTrackSink(std::string track_tag, double expected_bias, std::size_t expected_rows)
      : track_tag_(std::move(track_tag)),
        expected_bias_(expected_bias),
        expected_rows_(expected_rows) {}

  std::string_view Name() const noexcept override { return "VerifyingTrackSink"; }

  bool Open(const BatchSchema& schema, std::string& error_out) override {
    schema_ = &schema;
    track_slot_ = schema.FindSlot(track_tag_);
    if (track_slot_ == kInvalidSlotId) {
      error_out = "missing track slot " + track_tag_;
      return false;
    }
    return true;
  }

  bool Consume(const BatchFrame& frame, std::string& error_out) override {
    if (!frame.header_frozen()) {
      error_out = "header not frozen in sink";
      return false;
    }
    if (!frame.SlotWritten(track_slot_)) {
      error_out = "track slot not committed when sink called";
      return false;
    }
    const auto& tbl = frame.ConstColumn<Track>(track_slot_);
    if (tbl.size() != expected_rows_) {
      error_out = "unexpected row count in sink";
      return false;
    }
    const double expected_base = static_cast<double>(frame.batch_id()) * 0.1 + expected_bias_;
    for (std::size_t i = 0; i < tbl.size(); ++i) {
      const double want = expected_base + static_cast<double>(i) * 0.01;
      if (std::abs(tbl[i].x0_mm - want) > 1e-6 || tbl[i].trigger_id != frame.batch_id()) {
        error_out = "cross-branch corruption or torn read detected";
        return false;
      }
    }
    std::lock_guard<std::mutex> lock(mu_);
    seen_batches_.insert(frame.batch_id());
    total_rows_ += tbl.size();
    return true;
  }

  bool Close(std::string&) override { return true; }

  std::size_t batch_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return seen_batches_.size();
  }
  std::uint64_t total_rows() const {
    std::lock_guard<std::mutex> lock(mu_);
    return total_rows_;
  }

 private:
  std::string track_tag_;
  double expected_bias_;
  std::size_t expected_rows_;
  const BatchSchema* schema_{nullptr};
  SlotId track_slot_{kInvalidSlotId};
  mutable std::mutex mu_;
  std::set<std::uint64_t> seen_batches_;
  std::uint64_t total_rows_{0U};
};

}  // namespace

TEST_CASE("BatchFrame staged/committed slot synchronization & header freeze", "[edm][issue5]") {
  RegisterBuiltinEdmColumns();
  BatchSchema schema;
  std::string err;
  const SlotId c_slot = schema.DeclareColumn("clusters", Cluster1D::kTypeName, "stage0", &err);
  REQUIRE(c_slot != kInvalidSlotId);

  BatchFrame frame(schema);
  REQUIRE(!frame.header_frozen());
  REQUIRE(!frame.SlotStaged(c_slot));
  REQUIRE(!frame.SlotWritten(c_slot));

  {
    auto& tbl = frame.MutableColumn<Cluster1D>(c_slot);
    REQUIRE(frame.SlotStaged(c_slot));
    REQUIRE(!frame.SlotWritten(c_slot));
    Cluster1D cl;
    cl.layer = 1;
    cl.centroid_strip = 42.5;
    tbl.push_back(cl);
  }
  REQUIRE(!frame.SlotWritten(c_slot));
  frame.CommitSlotWritten(c_slot);
  REQUIRE(frame.SlotWritten(c_slot));
  REQUIRE(frame.ConstColumn<Cluster1D>(c_slot).size() == 1U);

  frame.set_seq_no(7U);
  frame.set_batch_id(3U);
  frame.set_event_key(99U);
  frame.set_timestamp_ns(123456ULL);
  frame.FreezeHeader();
  REQUIRE(frame.header_frozen());
  REQUIRE_THROWS_AS(frame.set_seq_no(8U), std::logic_error);
  REQUIRE_THROWS_AS(frame.set_batch_id(4U), std::logic_error);
  REQUIRE_THROWS_AS(frame.set_event_key(100U), std::logic_error);
  REQUIRE_THROWS_AS(frame.set_timestamp_ns(999ULL), std::logic_error);
  REQUIRE_THROWS_AS(frame.set_run_id("mutated"), std::logic_error);

  frame.ResetForReuse();
  REQUIRE(!frame.header_frozen());
  REQUIRE(!frame.SlotStaged(c_slot));
  REQUIRE(!frame.SlotWritten(c_slot));
}

TEST_CASE("Concurrent multi-branch same-type fanout + concurrent taps + sinks over 1200 batches",
          "[pipeline][concurrent][issue5]") {
  RegisterBuiltinEdmColumns();
  auto& reg = StageRegistry::Instance();
  reg.RegisterType<FanoutSpacePointRelay>();
  reg.RegisterType<SameTypeBranchTrackStage>();

  constexpr std::size_t kBatches = 1200U;
  constexpr std::size_t kRowsPerBatch = 64U;

  const auto scratch =
      fs::temp_directory_path() /
      ("muon_core_fanout_" + std::to_string(static_cast<long>(::getpid())));
  fs::create_directories(scratch);
  const std::string gamma_jsonl = (scratch / "branch_gamma.jsonl").string();

  PipelineConfig cfg;
  cfg.name = "concurrent_fanout_same_type";
  cfg.workers = 4U;
  cfg.readout_depot_capacity = 32U;
  cfg.event_depot_capacity = 16U;
  cfg.max_inflight = 16U;
  cfg.sources = {SourceSpec{"primary", "edm", "", 1U, false}};

  StageConfig root;
  root.id = "root_relay";
  root.type = "TestFanoutRootRelay";
  root.from = {"primary"};

  auto make_branch = [&](const char* id, const char* tag, const char* bias_str) {
    StageConfig st;
    st.id = id;
    st.type = "TestSameTypeTrackStage";
    st.from = {"root_relay"};
    st.port_tags["tracks_out"] = tag;
    st.params.Set("bias", bias_str);
    st.params.Set("rows", std::to_string(kRowsPerBatch));
    return st;
  };

  cfg.stages = {
      root,
      make_branch("branch_a", "tracks.alpha", "100.0"),
      make_branch("branch_b", "tracks.beta", "200.0"),
      make_branch("branch_c", "tracks.gamma", "300.0"),
  };
  cfg.outputs = {
      OutputSpec{"out_a", "memory", "branch_a", "", {"events", "tracks.alpha"}},
      OutputSpec{"out_b", "memory", "branch_b", "", {"events", "tracks.beta"}},
      OutputSpec{"out_c", "jsonl", "branch_c", gamma_jsonl, {"events", "tracks.gamma"}},
  };

  std::unique_ptr<CompiledPipeline> pipe;
  std::string err;
  CompileOptions opts;
  opts.preattached_sources["primary"] = std::make_shared<SyntheticFanoutSource>(kBatches, 16U);
  REQUIRE(PipelineCompiler::Compile(cfg, opts, pipe, err));

  auto sink_a = std::make_shared<VerifyingTrackSink>("tracks.alpha", 100.0, kRowsPerBatch);
  auto sink_b = std::make_shared<VerifyingTrackSink>("tracks.beta", 200.0, kRowsPerBatch);
  auto sink_c = std::make_shared<muon::io::JsonlSummarySink>(
      gamma_jsonl, false, std::vector<std::string>{"events", "tracks.gamma"});
  REQUIRE(pipe->AttachSink("out_a", sink_a, err));
  REQUIRE(pipe->AttachSink("out_b", sink_b, err));
  REQUIRE(pipe->AttachSink("out_c", sink_c, err));

  std::atomic<std::uint64_t> tap_a_calls{0U};
  std::atomic<std::uint64_t> tap_b_calls{0U};
  std::atomic<std::uint64_t> tap_errors{0U};
  const BatchSchema& schema_ref = pipe->schema();
  const SlotId alpha_slot = schema_ref.FindSlot("tracks.alpha");
  const SlotId beta_slot = schema_ref.FindSlot("tracks.beta");
  REQUIRE(alpha_slot != kInvalidSlotId);
  REQUIRE(beta_slot != kInvalidSlotId);

  auto install_concurrent_tap = [&](const char* stage_id, SlotId slot, double expected_bias,
                                    std::atomic<std::uint64_t>& counter) {
    REQUIRE(pipe->EnableTap(
        stage_id, 100000.0,
        [&, slot, expected_bias](std::string_view, const FrameLease& lease) {
          if (!lease.valid() || !lease->header_frozen() || !lease->SlotWritten(slot)) {
            tap_errors.fetch_add(1U, std::memory_order_relaxed);
            return;
          }
          const auto& tbl = lease->ConstColumn<Track>(slot);
          if (tbl.size() != kRowsPerBatch) {
            tap_errors.fetch_add(1U, std::memory_order_relaxed);
            return;
          }
          const double expected = static_cast<double>(lease.batch_id()) * 0.1 + expected_bias;
          if (std::abs(tbl[0].x0_mm - expected) > 1e-6 ||
              std::abs(tbl[kRowsPerBatch - 1U].x0_mm -
                       (expected + static_cast<double>(kRowsPerBatch - 1U) * 0.01)) > 1e-6) {
            tap_errors.fetch_add(1U, std::memory_order_relaxed);
            return;
          }
          counter.fetch_add(1U, std::memory_order_relaxed);
        },
        err));
  };

  install_concurrent_tap("branch_a", alpha_slot, 100.0, tap_a_calls);
  install_concurrent_tap("branch_b", beta_slot, 200.0, tap_b_calls);

  REQUIRE(pipe->Run(err));
  REQUIRE(tap_errors.load() == 0U);
  REQUIRE(tap_a_calls.load() > 0U);
  REQUIRE(tap_b_calls.load() > 0U);
  REQUIRE(sink_a->batch_count() == kBatches);
  REQUIRE(sink_b->batch_count() == kBatches);
  REQUIRE(sink_a->total_rows() == kBatches * kRowsPerBatch);
  REQUIRE(sink_b->total_rows() == kBatches * kRowsPerBatch);
  REQUIRE(sink_c->frames_written() == kBatches);

  const auto ds = pipe->DepotStats();
  REQUIRE(ds.readout_active == 0U);
  REQUIRE(ds.event_active == 0U);
  REQUIRE(ds.readout_acquired == ds.readout_recycled);

  fs::remove_all(scratch);
}
