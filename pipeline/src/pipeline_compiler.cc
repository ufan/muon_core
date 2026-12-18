#include "muon/pipeline/pipeline_compiler.hh"

#include <tbb/flow_graph.h>
#include <tbb/task_arena.h>
#include <toml.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/conditions/schema_validator.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/pipeline/stage_registry.hh"

namespace muon::pipeline {
namespace {

namespace fs = std::filesystem;

std::string ResolveConfigPath(const std::string& base_dir, const std::string& raw_path) {
  if (raw_path.empty()) {
    return {};
  }
  const fs::path p(raw_path);
  if (p.is_absolute()) {
    return raw_path;
  }
  if (!base_dir.empty()) {
    const fs::path candidate = fs::path(base_dir) / p;
    if (fs::exists(candidate)) {
      return candidate.lexically_normal().string();
    }
    fs::path cur(base_dir);
    for (int depth = 0; depth < 5 && cur.has_parent_path(); ++depth) {
      cur = cur.parent_path();
      const fs::path up = cur / p;
      if (fs::exists(up)) {
        return up.lexically_normal().string();
      }
    }
  }
  if (fs::exists(p)) {
    return p.lexically_normal().string();
  }
  if (!base_dir.empty()) {
    return (fs::path(base_dir) / p).lexically_normal().string();
  }
  return raw_path;
}

std::string TomlScalarToString(const toml::node& node) {
  if (node.is_string()) {
    return std::string(node.as_string()->get());
  }
  if (node.is_integer()) {
    return std::to_string(node.as_integer()->get());
  }
  if (node.is_floating_point()) {
    std::ostringstream oss;
    oss << node.as_floating_point()->get();
    return oss.str();
  }
  if (node.is_boolean()) {
    return node.as_boolean()->get() ? "true" : "false";
  }
  return {};
}

bool ParseSignalPolarity(std::string_view text, SignalPolarity& out) noexcept {
  if (text == "negative" || text == "neg") {
    out = SignalPolarity::kNegative;
    return true;
  }
  if (text == "positive" || text == "pos") {
    out = SignalPolarity::kPositive;
    return true;
  }
  if (text == "abs") {
    out = SignalPolarity::kAbs;
    return true;
  }
  return false;
}

std::pair<std::string, std::string> DefaultSourceColumn(const SourceSpec& src) {
  if (!src.column_tag.empty() && !src.column_type.empty()) {
    return {src.column_tag, src.column_type};
  }
  if (src.kind == "aux_csv") {
    return {src.column_tag.empty() ? "aux.samples" : src.column_tag,
            src.column_type.empty() ? muon::edm::AuxSensorSample::kTypeName : src.column_type};
  }
  if (src.kind == "raw_dat" || src.kind == "mcap") {
    return {src.column_tag.empty() ? "raw.bytes" : src.column_tag,
            src.column_type.empty() ? muon::edm::RawBytesSlice::kTypeName : src.column_type};
  }
  return {src.column_tag, src.column_type};
}

struct SourceReaderRegistryHolder {
  std::mutex mu{};
  std::unordered_map<std::string, PipelineCompiler::SourceSchemaReader> readers{};
};

SourceReaderRegistryHolder& SourceSchemaReaders() {
  static SourceReaderRegistryHolder holder;
  return holder;
}

bool ResolveConditions(const PipelineConfig& cfg,
                       ConditionsBundle& out,
                       std::string& error_out) {
  if (!out.site_config_dir.empty()) {
    out.site_config_dir = ResolveConfigPath(cfg.base_dir, out.site_config_dir);
  }
  if (!out.conditions_db_path.empty()) {
    out.conditions_db_path = ResolveConfigPath(cfg.base_dir, out.conditions_db_path);
  }
  if (!out.campaign_json_path.empty()) {
    out.campaign_json_path = ResolveConfigPath(cfg.base_dir, out.campaign_json_path);
  }
  if (!out.channel_map_dir.empty()) {
    out.channel_map_dir = ResolveConfigPath(cfg.base_dir, out.channel_map_dir);
  }
  if (!out.pedestal_csv_path.empty()) {
    out.pedestal_csv_path = ResolveConfigPath(cfg.base_dir, out.pedestal_csv_path);
  }
  if (!out.gain_csv_path.empty()) {
    out.gain_csv_path = ResolveConfigPath(cfg.base_dir, out.gain_csv_path);
  }
  if (!out.geometry_json_path.empty()) {
    out.geometry_json_path = ResolveConfigPath(cfg.base_dir, out.geometry_json_path);
  }
  if (!out.layer_tuning_json_path.empty()) {
    out.layer_tuning_json_path = ResolveConfigPath(cfg.base_dir, out.layer_tuning_json_path);
  }

  if (!out.geometry) {
    if (!out.geometry_json_path.empty() && fs::exists(out.geometry_json_path)) {
      auto geom = std::make_shared<muon::conditions::DetectorGeometry>();
      if (!muon::conditions::DetectorGeometry::LoadFromJsonFile(
              out.geometry_json_path, *geom, error_out)) {
        return false;
      }
      out.geometry = geom;
    }
  }

  if (!out.geometry) {
    if (out.site_config_dir.empty() && !out.detector_model.empty()) {
      const std::string probe = ResolveConfigPath(cfg.base_dir, "legacy/config/" + out.detector_model);
      if (!probe.empty() && fs::exists(probe)) {
        out.site_config_dir = probe;
      }
    }
    if (!out.site_config_dir.empty() && fs::exists(out.site_config_dir)) {
      auto geom = std::make_shared<muon::conditions::DetectorGeometry>();
      if (!muon::conditions::DetectorGeometry::LoadFromLegacySiteDir(
              out.site_config_dir, *geom, error_out)) {
        return false;
      }
      out.geometry = geom;
      if (!out.channel_map) {
        auto cmap = std::make_shared<muon::conditions::ChannelMap>();
        if (!geom->LoadChannelMapFromLegacySiteDir(out.site_config_dir, *cmap, error_out)) {
          return false;
        }
        out.channel_map = cmap;
      }
    } else if (out.detector_model == "nankeda") {
      out.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
          muon::conditions::DetectorGeometry::MakeDefaultNankeda());
    } else {
      out.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
          muon::conditions::DetectorGeometry::MakeDefaultShentie());
    }
  }

  if (out.geometry && (!out.dut_layers.empty() || !out.disabled_layers.empty())) {
    out.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
        out.geometry->WithLayerRoles(out.dut_layers, out.disabled_layers));
  }
  if (out.geometry && out.has_mount_rotation_deg) {
    auto mounted = std::make_shared<muon::conditions::DetectorGeometry>(*out.geometry);
    mounted->set_site_rotation_deg(out.mount_rotation_deg);
    out.geometry = std::move(mounted);
  }

  if (!out.channel_map && !out.channel_map_dir.empty() && fs::exists(out.channel_map_dir)) {
    auto cmap = std::make_shared<muon::conditions::ChannelMap>();
    if (!muon::conditions::ChannelMap::LoadFromDirectory(out.channel_map_dir, nullptr, *cmap,
                                                         error_out)) {
      return false;
    }
    out.channel_map = cmap;
  }

  if (!out.campaign) {
    if (!out.campaign_json_path.empty()) {
      if (!fs::exists(out.campaign_json_path)) {
        error_out = "campaign_json file not found: " + out.campaign_json_path;
        return false;
      }
      std::ifstream ifs(out.campaign_json_path, std::ios::binary);
      if (!ifs.is_open()) {
        error_out = "Failed to open campaign_json: " + out.campaign_json_path;
        return false;
      }
      std::ostringstream oss;
      oss << ifs.rdbuf();
      if (!ifs.good() && !ifs.eof()) {
        error_out = "Failed reading campaign_json: " + out.campaign_json_path;
        return false;
      }

      std::unique_ptr<muon::conditions::SchemaValidator> validator;
      for (const std::string& cand : {
               ResolveConfigPath(cfg.base_dir, "contracts"),
               ResolveConfigPath(cfg.base_dir, "core/contracts"),
               ResolveConfigPath(cfg.base_dir, "../contracts"),
           }) {
        if (!cand.empty() &&
            fs::exists(fs::path(cand) / "science/conditions/campaign_config.schema.json")) {
          validator = std::make_unique<muon::conditions::SchemaValidator>(cand);
          break;
        }
      }

      auto camp = std::make_shared<muon::conditions::CampaignConfig>();
      if (!muon::conditions::LoadCampaignConfigFromJsonString(
              oss.str(), validator.get(), *camp, error_out)) {
        error_out = "Failed parsing campaign_json '" + out.campaign_json_path + "': " + error_out;
        return false;
      }
      out.campaign = std::move(camp);
    } else {
      out.campaign = std::make_shared<muon::conditions::CampaignConfig>(
          muon::conditions::MakeDefaultLab3SigmaConfig());
    }
  }

  if (!out.conditions_store && !out.conditions_db_path.empty()) {
    const fs::path cpath(out.conditions_db_path);
    const fs::path db_file = fs::is_directory(cpath) ? (cpath / "conditions.db") : cpath;
    if (fs::is_regular_file(db_file)) {
      auto store = std::make_shared<muon::conditions::SqliteConditionsStore>();
      if (!store->OpenReadOnly(out.conditions_db_path, error_out)) {
        return false;
      }
      out.conditions_store = store;
    }
  }

  if (!out.layer_tuning && !out.layer_tuning_json_path.empty()) {
    auto lt = std::make_shared<muon::conditions::LayerTuningProfilePayload>();
    if (!muon::conditions::LoadLayerTuningProfileFile(out.layer_tuning_json_path, *lt, error_out)) {
      return false;
    }
    out.layer_tuning = std::move(lt);
  } else if (!out.layer_tuning && out.conditions_store) {
    std::optional<muon::conditions::IovRecord> iov;
    std::string qerr;
    if (out.conditions_store->ResolveIovAt(
            muon::conditions::kLayerTuningSubsystem, muon::conditions::kLayerTuningDefaultTag,
            std::numeric_limits<std::int64_t>::max() / 2, iov, qerr) &&
        iov.has_value()) {
      muon::conditions::BlobRecord blob;
      auto lt = std::make_shared<muon::conditions::LayerTuningProfilePayload>();
      if (out.conditions_store->GetBlob(iov->blob_sha256, blob, qerr) &&
          muon::conditions::ParseLayerTuningProfileJson(blob.bytes, *lt, qerr)) {
        out.layer_tuning = std::move(lt);
      }
    }
  }
  if (out.geometry && out.layer_tuning) {
    out.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
        out.geometry->WithLayerTuning(*out.layer_tuning));
  }

  return true;
}

DepotStatsSnapshot CollectDepotStats(
    const std::vector<const muon::edm::FrameDepot*>& readout_depots,
    const std::vector<const muon::edm::FrameDepot*>& event_depots) noexcept {
  DepotStatsSnapshot dstats;
  for (const auto* d : readout_depots) {
    if (d != nullptr) {
      dstats.readout_capacity += d->capacity();
      dstats.readout_available += d->available();
      dstats.readout_active += d->active_leases();
      dstats.readout_acquired += d->total_acquired();
      dstats.readout_recycled += d->total_recycled();
    }
  }
  for (const auto* d : event_depots) {
    if (d != nullptr) {
      dstats.event_capacity += d->capacity();
      dstats.event_available += d->available();
      dstats.event_active += d->active_leases();
      dstats.event_acquired += d->total_acquired();
      dstats.event_recycled += d->total_recycled();
    }
  }
  return dstats;
}

}  // namespace

struct CompiledStage {
  StageConfig cfg{};
  StageDescriptor desc{};
  std::unique_ptr<IStage> stage{};
  std::unique_ptr<NodeMetrics> metrics{};
  std::unique_ptr<TapDispatcher> tap_dispatcher{};
  std::atomic<TapDispatcher*> tap_hook{nullptr};
  std::vector<std::string> resolved_from{};
  std::vector<muon::edm::SlotId> input_slots{};
  std::vector<muon::edm::SlotId> output_slots{};
};

struct CompiledPipeline::Impl {
  PipelineConfig config{};
  ConditionsBundle conditions{};
  muon::edm::BatchSchema schema{};
  std::vector<std::string> execution_order{};
  std::vector<std::string> active_output_stages{};
  std::vector<std::string> keep_stages{};
  std::vector<std::unique_ptr<CompiledStage>> stages{};
  std::unordered_map<std::string, std::size_t> stage_index{};
  std::unordered_map<std::string, std::shared_ptr<IDataSource>> sources{};
  std::unordered_map<std::string, std::shared_ptr<IDataSink>> sinks{};
  ITelemetrySink* telemetry_sink{nullptr};
  mutable std::mutex depot_mu{};
  mutable std::mutex reload_mu{};
  std::vector<const muon::edm::FrameDepot*> active_readout_depots{};
  std::vector<const muon::edm::FrameDepot*> active_event_depots{};
  DepotStatsSnapshot last_depot_stats{};
};

CompiledPipeline::CompiledPipeline() : impl_(std::make_unique<Impl>()) {}
CompiledPipeline::~CompiledPipeline() = default;

const PipelineConfig& CompiledPipeline::config() const noexcept {
  return impl_->config;
}

const muon::edm::BatchSchema& CompiledPipeline::schema() const noexcept {
  return impl_->schema;
}

const std::vector<std::string>& CompiledPipeline::execution_order() const noexcept {
  return impl_->execution_order;
}

const std::vector<std::string>& CompiledPipeline::active_output_stages() const noexcept {
  return impl_->active_output_stages;
}

const ConditionsBundle& CompiledPipeline::resolved_conditions() const noexcept {
  return impl_->conditions;
}

bool CompiledPipeline::AttachSource(std::string_view source_id,
                                    std::shared_ptr<IDataSource> source,
                                    std::string& error_out) {
  if (!source) {
    error_out = "Null IDataSource for '" + std::string(source_id) + "'";
    return false;
  }
  impl_->sources[std::string(source_id)] = std::move(source);
  return true;
}

bool CompiledPipeline::AttachSink(std::string_view output_id,
                                  std::shared_ptr<IDataSink> sink,
                                  std::string& error_out) {
  if (!sink) {
    error_out = "Null IDataSink for '" + std::string(output_id) + "'";
    return false;
  }
  impl_->sinks[std::string(output_id)] = std::move(sink);
  return true;
}

bool CompiledPipeline::EnableTap(std::string_view stage_id,
                                 double max_hz,
                                 TapCallback cb,
                                 std::string& error_out) {
  const auto it = impl_->stage_index.find(std::string(stage_id));
  if (it == impl_->stage_index.end()) {
    error_out = "EnableTap: unknown or pruned stage '" + std::string(stage_id) + "'";
    return false;
  }
  auto& cs = *impl_->stages[it->second];
  cs.tap_dispatcher->Enable(max_hz, std::move(cb));
  cs.tap_hook.store(cs.tap_dispatcher.get(), std::memory_order_release);
  return true;
}

bool CompiledPipeline::DisableTap(std::string_view stage_id) {
  const auto it = impl_->stage_index.find(std::string(stage_id));
  if (it == impl_->stage_index.end()) {
    return false;
  }
  auto& cs = *impl_->stages[it->second];
  cs.tap_hook.store(nullptr, std::memory_order_release);
  cs.tap_dispatcher->Disable();
  return true;
}

void CompiledPipeline::SetTelemetrySink(ITelemetrySink* sink) {
  impl_->telemetry_sink = sink;
}

bool CompiledPipeline::ReloadConditions(std::string& error_out) {
  std::lock_guard<std::mutex> rlk(impl_->reload_mu);
  error_out.clear();
  auto& conds = impl_->conditions;
  if ((!conds.conditions_store || !conds.conditions_store->IsOpen()) &&
      !conds.conditions_db_path.empty()) {
    const fs::path cpath(conds.conditions_db_path);
    const fs::path db_file = fs::is_directory(cpath) ? (cpath / "conditions.db") : cpath;
    if (fs::is_regular_file(db_file)) {
      auto store = std::make_shared<muon::conditions::SqliteConditionsStore>();
      if (!store->OpenReadOnly(conds.conditions_db_path, error_out)) {
        return false;
      }
      conds.conditions_store = std::move(store);
    }
  }
  if (conds.conditions_store && conds.conditions_store->IsOpen() &&
      conds.layer_tuning_json_path.empty()) {
    std::optional<muon::conditions::IovRecord> iov;
    std::string qerr;
    if (conds.conditions_store->ResolveIovAt(
            muon::conditions::kLayerTuningSubsystem, muon::conditions::kLayerTuningDefaultTag,
            std::numeric_limits<std::int64_t>::max() / 2, iov, qerr) &&
        iov.has_value()) {
      muon::conditions::BlobRecord blob;
      auto lt = std::make_shared<muon::conditions::LayerTuningProfilePayload>();
      if (conds.conditions_store->GetBlob(iov->blob_sha256, blob, qerr) &&
          muon::conditions::ParseLayerTuningProfileJson(blob.bytes, *lt, qerr)) {
        conds.layer_tuning = std::move(lt);
        if (conds.geometry) {
          conds.geometry = std::make_shared<muon::conditions::DetectorGeometry>(
              conds.geometry->WithLayerTuning(*conds.layer_tuning));
        }
      }
    }
  }
  for (const auto& cs_ptr : impl_->stages) {
    if (cs_ptr && cs_ptr->stage) {
      cs_ptr->stage->OnConditionsReloaded(conds);
    }
  }
  return true;
}

std::vector<StageMetricsSnapshot> CompiledPipeline::MetricsSnapshots() const {
  std::vector<StageMetricsSnapshot> out;
  out.reserve(impl_->stages.size());
  for (const auto& cs_ptr : impl_->stages) {
    const auto& cs = *cs_ptr;
    if (cs.metrics) {
      if (cs.tap_dispatcher) {
        const auto ts = cs.tap_dispatcher->Stats();
        cs.metrics->UpdateTapCounters(ts.received, ts.delivered, ts.dropped);
      }
      out.push_back(cs.metrics->Snapshot());
    }
  }
  return out;
}

TapStatsSnapshot CompiledPipeline::TapStats(std::string_view stage_id) const {
  const auto it = impl_->stage_index.find(std::string(stage_id));
  if (it == impl_->stage_index.end() || !impl_->stages[it->second]->tap_dispatcher) {
    return {};
  }
  return impl_->stages[it->second]->tap_dispatcher->Stats();
}

DepotStatsSnapshot CompiledPipeline::DepotStats() const {
  std::lock_guard<std::mutex> lock(impl_->depot_mu);
  if (!impl_->active_readout_depots.empty() || !impl_->active_event_depots.empty()) {
    return CollectDepotStats(impl_->active_readout_depots, impl_->active_event_depots);
  }
  return impl_->last_depot_stats;
}

namespace {

void CommitSlotsIfStaged(muon::edm::BatchFrame& frame,
                         const std::vector<muon::edm::SlotId>& slots) noexcept {
  for (const muon::edm::SlotId s : slots) {
    if (frame.SlotStaged(s)) {
      frame.CommitSlotWritten(s);
    }
  }
}

void CommitAllStagedSlots(muon::edm::BatchFrame& frame) noexcept {
  for (muon::edm::SlotId s = 0U; s < frame.slot_count(); ++s) {
    if (frame.SlotStaged(s)) {
      frame.CommitSlotWritten(s);
    }
  }
}

std::uint64_t CountSlotsRows(const muon::edm::BatchFrame& frame,
                             const std::vector<muon::edm::SlotId>& slots) noexcept {
  std::uint64_t total = 0U;
  for (const muon::edm::SlotId s : slots) {
    if (frame.SlotWritten(s)) {
      const auto* col = frame.RawConstSlot(s);
      if (col != nullptr) {
        total += col->RowCount();
      }
    }
  }
  return total;
}

std::uint64_t CountAndRecordSlotsRows(const muon::edm::BatchFrame& frame,
                                      const std::vector<muon::edm::SlotId>& slots,
                                      NodeMetrics* metrics) noexcept {
  std::uint64_t total = 0U;
  for (std::size_t idx = 0U; idx < slots.size(); ++idx) {
    const muon::edm::SlotId s = slots[idx];
    if (frame.SlotWritten(s)) {
      const auto* col = frame.RawConstSlot(s);
      if (col != nullptr) {
        const std::uint64_t rc = col->RowCount();
        total += rc;
        if (metrics != nullptr) {
          metrics->RecordOutputColumnRows(idx, rc);
        }
      }
    }
  }
  return total;
}

// Helper for 2/3/4-input key_matching join_node wiring.
class IJoinHandle {
 public:
  virtual ~IJoinHandle() = default;
  virtual tbb::flow::receiver<muon::edm::FrameLease>& InputPort(std::size_t idx) = 0;
  virtual tbb::flow::sender<muon::edm::FrameLease>& OutputSender() = 0;
  virtual void FlushAtEof(std::vector<muon::edm::FrameLease>& /*out_leases*/) {}
};

template <std::size_t N>
class JoinHandleN final : public IJoinHandle {
 public:
  using TupleT = std::conditional_t<
      N == 2,
      std::tuple<muon::edm::FrameLease, muon::edm::FrameLease>,
      std::conditional_t<
          N == 3,
          std::tuple<muon::edm::FrameLease, muon::edm::FrameLease, muon::edm::FrameLease>,
          std::tuple<muon::edm::FrameLease,
                     muon::edm::FrameLease,
                     muon::edm::FrameLease,
                     muon::edm::FrameLease>>>;

  template <typename KeyFn, typename ProcFn>
  JoinHandleN(tbb::flow::graph& g, KeyFn key_fn, ProcFn proc_fn)
      : join_(MakeJoin(g, std::move(key_fn))),
        fn_(g, tbb::flow::unlimited, std::move(proc_fn)) {
    tbb::flow::make_edge(join_, fn_);
  }

  tbb::flow::receiver<muon::edm::FrameLease>& InputPort(std::size_t idx) override {
    if constexpr (N == 2) {
      if (idx == 0U) return tbb::flow::input_port<0>(join_);
      return tbb::flow::input_port<1>(join_);
    } else if constexpr (N == 3) {
      if (idx == 0U) return tbb::flow::input_port<0>(join_);
      if (idx == 1U) return tbb::flow::input_port<1>(join_);
      return tbb::flow::input_port<2>(join_);
    } else {
      if (idx == 0U) return tbb::flow::input_port<0>(join_);
      if (idx == 1U) return tbb::flow::input_port<1>(join_);
      if (idx == 2U) return tbb::flow::input_port<2>(join_);
      return tbb::flow::input_port<3>(join_);
    }
  }

  tbb::flow::sender<muon::edm::FrameLease>& OutputSender() override { return fn_; }

 private:
  using JoinT = tbb::flow::join_node<TupleT, tbb::flow::key_matching<std::uint64_t>>;

  template <typename KeyFn>
  static JoinT MakeJoin(tbb::flow::graph& g, KeyFn key_fn) {
    if constexpr (N == 2) {
      return JoinT(g, [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 0U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 1U); });
    } else if constexpr (N == 3) {
      return JoinT(g, [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 0U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 1U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 2U); });
    } else {
      return JoinT(g, [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 0U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 1U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 2U); },
                   [key_fn](const muon::edm::FrameLease& f) { return key_fn(f, 3U); });
    }
  }

  JoinT join_;
  tbb::flow::function_node<TupleT, muon::edm::FrameLease> fn_;
};

// Bounded timestamp-window multi-stream join (`|ts_p - ts_0| <= window_ns`).
class TimestampWindowJoinHandle final : public IJoinHandle {
 public:
  using TsFn = std::function<std::uint64_t(const muon::edm::FrameLease&, std::size_t)>;
  using ProcFn = std::function<muon::edm::FrameLease(std::vector<muon::edm::FrameLease>)>;
  using TaggedItem = std::pair<std::size_t, muon::edm::FrameLease>;
  using MfNode = tbb::flow::multifunction_node<TaggedItem, std::tuple<muon::edm::FrameLease>>;
  using InNode = tbb::flow::function_node<muon::edm::FrameLease, TaggedItem>;

  TimestampWindowJoinHandle(tbb::flow::graph& g,
                            std::size_t n_in,
                            std::int64_t window_ns,
                            TsFn ts_fn,
                            ProcFn proc_fn)
      : window_ns_(window_ns),
        ts_fn_(std::move(ts_fn)),
        proc_fn_(std::move(proc_fn)),
        buffers_(n_in),
        out_bcast_(g),
        mf_(g, tbb::flow::serial,
            [this](const TaggedItem& item, MfNode::output_ports_type& out_ports) {
              OnArrive(item.first, item.second, out_ports);
            }) {
    inputs_.reserve(n_in);
    for (std::size_t p = 0U; p < n_in; ++p) {
      auto fn = std::make_unique<InNode>(
          g, tbb::flow::unlimited, [p](const muon::edm::FrameLease& f) {
            return TaggedItem{p, f};
          });
      tbb::flow::make_edge(*fn, mf_);
      inputs_.push_back(std::move(fn));
    }
    tbb::flow::make_edge(tbb::flow::output_port<0>(mf_), out_bcast_);
  }

  tbb::flow::receiver<muon::edm::FrameLease>& InputPort(std::size_t idx) override {
    return *inputs_.at(idx);
  }

  tbb::flow::sender<muon::edm::FrameLease>& OutputSender() override { return out_bcast_; }

  void FlushAtEof(std::vector<muon::edm::FrameLease>& out_leases) override {
    MatchBuffered(/*at_eof=*/true, [&](muon::edm::FrameLease out_l) {
      if (out_l.valid()) {
        out_leases.push_back(std::move(out_l));
      }
    });
    for (auto& buf : buffers_) {
      buf.clear();
    }
  }

 private:
  struct StampedFrame {
    std::uint64_t ts_ns{0};
    muon::edm::FrameLease lease{};
  };

  template <typename EmitFn>
  void MatchBuffered(bool at_eof, EmitFn&& emit) {
    std::size_t i0 = 0U;
    while (i0 < buffers_[0].size()) {
      const std::uint64_t t0 = buffers_[0][i0].ts_ns;
      std::vector<std::size_t> best_idx(buffers_.size(), 0U);
      bool all_matched = true;
      bool wait_for_closer_secondary = false;
      for (std::size_t p = 1U; p < buffers_.size(); ++p) {
        if (buffers_[p].empty()) {
          all_matched = false;
          break;
        }
        // If not at EOF and secondary stream p has not yet reached t0 and its latest sample is not
        // yet identical to t0, only wait if no sample is within window_ns_ yet; if a sample IS
        // already within window_ns_, match against the nearest available sample immediately while
        // retaining secondary samples in the sliding window so 1 Hz aux matches 20 Hz primary.
        std::int64_t best_dt = window_ns_ + 1;
        bool found = false;
        for (std::size_t k = 0U; k < buffers_[p].size(); ++k) {
          const std::int64_t diff =
              static_cast<std::int64_t>(buffers_[p][k].ts_ns) - static_cast<std::int64_t>(t0);
          const std::int64_t abs_dt = std::llabs(diff);
          if (abs_dt <= window_ns_ && abs_dt < best_dt) {
            best_dt = abs_dt;
            best_idx[p] = k;
            found = true;
          }
        }
        if (!found) {
          all_matched = false;
          if (!at_eof && buffers_[p].back().ts_ns < t0) {
            wait_for_closer_secondary = true;
          }
          break;
        }
      }
      if (!all_matched) {
        if (at_eof || !wait_for_closer_secondary) {
          ++i0;
          continue;
        }
        break;
      }

      std::vector<muon::edm::FrameLease> matched_inputs;
      matched_inputs.reserve(buffers_.size());
      matched_inputs.push_back(buffers_[0][i0].lease);
      for (std::size_t p = 1U; p < buffers_.size(); ++p) {
        matched_inputs.push_back(buffers_[p][best_idx[p]].lease);
      }

      buffers_[0].erase(buffers_[0].begin() + static_cast<std::ptrdiff_t>(i0));
      if (t0 > max_matched_primary_ts_) {
        max_matched_primary_ts_ = t0;
      }

      muon::edm::FrameLease out_l = proc_fn_(std::move(matched_inputs));
      if (out_l.valid()) {
        emit(std::move(out_l));
      }
    }

    // Evict stale secondary samples strictly behind the active primary horizon - window_ns_,
    // keeping at least the most recent secondary sample so low-rate sensors remain joinable.
    std::uint64_t horizon_ts = max_matched_primary_ts_;
    if (!buffers_[0].empty()) {
      std::uint64_t min_pending = buffers_[0].front().ts_ns;
      for (const auto& sf : buffers_[0]) {
        min_pending = std::min(min_pending, sf.ts_ns);
      }
      horizon_ts = (horizon_ts == 0U) ? min_pending : std::min(horizon_ts, min_pending);
    }
    if (horizon_ts > static_cast<std::uint64_t>(window_ns_)) {
      const std::uint64_t cutoff = horizon_ts - static_cast<std::uint64_t>(window_ns_);
      for (std::size_t p = 1U; p < buffers_.size(); ++p) {
        while (buffers_[p].size() > 1U && buffers_[p].front().ts_ns < cutoff) {
          buffers_[p].pop_front();
        }
      }
    }
  }

  void OnArrive(std::size_t port,
                const muon::edm::FrameLease& lease,
                MfNode::output_ports_type& out_ports) {
    if (!lease.valid() || port >= buffers_.size()) {
      return;
    }
    const std::uint64_t ts = ts_fn_(lease, port);
    buffers_[port].push_back(StampedFrame{ts, lease});
    if (buffers_[port].size() > 4096U) {
      buffers_[port].pop_front();
    }

    MatchBuffered(/*at_eof=*/false, [&](muon::edm::FrameLease out_l) {
      std::get<0>(out_ports).try_put(std::move(out_l));
    });
  }

  std::int64_t window_ns_{0};
  std::uint64_t max_matched_primary_ts_{0};
  TsFn ts_fn_{};
  ProcFn proc_fn_{};
  std::vector<std::deque<StampedFrame>> buffers_{};
  std::vector<std::unique_ptr<InNode>> inputs_{};
  tbb::flow::broadcast_node<muon::edm::FrameLease> out_bcast_;
  MfNode mf_;
};

}  // namespace

bool CompiledPipeline::Run(std::string& error_out) {
  if (impl_->config.sources.empty()) {
    error_out = "Pipeline has no configured sources";
    return false;
  }

  // Open all sources before entering TBB graph.
  for (const auto& src_spec : impl_->config.sources) {
    auto it = impl_->sources.find(src_spec.id);
    if (it == impl_->sources.end() || !it->second) {
      error_out = "Source '" + src_spec.id + "' has no attached IDataSource";
      return false;
    }
    if (!it->second->Open(impl_->schema, error_out)) {
      return false;
    }
  }

  // Open all attached sinks.
  for (auto& kv : impl_->sinks) {
    if (kv.second && !kv.second->Open(impl_->schema, error_out)) {
      return false;
    }
  }

  const std::size_t max_inflight = std::max<std::size_t>(1U, impl_->config.max_inflight);
  const std::size_t readout_cap =
      std::max<std::size_t>(impl_->config.readout_depot_capacity, max_inflight + 2U);
  const std::size_t event_cap =
      std::max<std::size_t>(impl_->config.event_depot_capacity, max_inflight + 4U);

  auto event_depot = std::make_unique<muon::edm::FrameDepot>(
      event_cap, impl_->schema, muon::edm::DepotKind::kEvent);

  struct SourceRuntime {
    std::string id;
    bool loop{false};
    std::shared_ptr<IDataSource> source;
    std::unique_ptr<muon::edm::FrameDepot> depot;
    std::unique_ptr<tbb::flow::input_node<muon::edm::FrameLease>> input;
    std::unique_ptr<tbb::flow::limiter_node<muon::edm::FrameLease>> limiter;
    std::unique_ptr<tbb::flow::broadcast_node<muon::edm::FrameLease>> bcast;
    std::atomic<bool> stop_flag{false};
  };

  struct StageRuntime {
    std::unique_ptr<IJoinHandle> join_handle;
    std::unique_ptr<tbb::flow::function_node<muon::edm::FrameLease, muon::edm::FrameLease>>
        loop_pump;
    std::unique_ptr<tbb::flow::function_node<muon::edm::FrameLease, muon::edm::FrameLease>> fn_node;
    std::unique_ptr<tbb::flow::sequencer_node<muon::edm::FrameLease>> seq_node;
    std::unique_ptr<
        tbb::flow::multifunction_node<muon::edm::FrameLease, std::tuple<muon::edm::FrameLease>>>
        mf_node;
    std::unique_ptr<tbb::flow::broadcast_node<muon::edm::FrameLease>> out_bcast;
    std::unique_ptr<tbb::flow::broadcast_node<muon::edm::FrameLease>> tap_bcast;
    std::unique_ptr<
        tbb::flow::function_node<muon::edm::FrameLease, tbb::flow::continue_msg, tbb::flow::lightweight>>
        tap_lightweight;
  };

  struct SinkRuntime {
    std::unique_ptr<tbb::flow::sequencer_node<muon::edm::FrameLease>> seq_node;
    std::unique_ptr<tbb::flow::function_node<muon::edm::FrameLease, tbb::flow::continue_msg>> node;
  };

  bool has_stream_join = false;
  for (const auto& cs_ptr : impl_->stages) {
    if (cs_ptr->desc.kind == NodeKind::kStreamJoin ||
        (cs_ptr->resolved_from.size() >= 2U && cs_ptr->stage->SupportsMultiFrameJoin())) {
      has_stream_join = true;
      break;
    }
  }
  std::unique_ptr<muon::edm::FrameDepot> join_depot;
  if (has_stream_join) {
    join_depot = std::make_unique<muon::edm::FrameDepot>(
        event_cap, impl_->schema, muon::edm::DepotKind::kEvent);
  }

  std::unordered_set<std::string> join_paced_loop_sources;
  for (const auto& s : impl_->config.sources) {
    if (!s.loop) {
      continue;
    }
    bool all_consumers_secondary_join = false;
    bool has_any_consumer = false;
    for (const auto& cs_ptr : impl_->stages) {
      for (std::size_t p = 0U; p < cs_ptr->resolved_from.size(); ++p) {
        if (cs_ptr->resolved_from[p] == s.id) {
          has_any_consumer = true;
          if ((cs_ptr->desc.kind == NodeKind::kStreamJoin ||
               cs_ptr->stage->SupportsMultiFrameJoin()) &&
              p >= 1U) {
            all_consumers_secondary_join = true;
          } else {
            all_consumers_secondary_join = false;
            break;
          }
        }
      }
      if (has_any_consumer && !all_consumers_secondary_join) {
        break;
      }
    }
    if (has_any_consumer && all_consumers_secondary_join) {
      join_paced_loop_sources.insert(s.id);
    }
  }

  std::mutex err_mu;
  std::string runtime_err;
  std::atomic<bool> failed{false};
  std::atomic<std::uint64_t> primary_batches_emitted{0};
  std::atomic<bool> non_loop_sources_eof{false};
  std::atomic<std::uint32_t> active_non_loop_sources{0};
  for (const auto& s : impl_->config.sources) {
    if (!s.loop) {
      active_non_loop_sources.fetch_add(1U, std::memory_order_relaxed);
    }
  }

  // Scope ensures TBB graph and all node buffers destruct cleanly before DepotStats / closing.
  std::vector<std::unique_ptr<SourceRuntime>> src_runtimes;
  std::unordered_map<std::string, SourceRuntime*> src_by_id;

  auto record_error = [&](const std::string& msg) {
    if (!failed.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard<std::mutex> lock(err_mu);
      runtime_err = msg;
    }
    for (auto& sr : src_runtimes) {
      if (sr) {
        sr->stop_flag.store(true, std::memory_order_release);
        if (sr->depot) {
          sr->depot->NotifyWaiters();
        }
      }
    }
  };

  const int arena_threads = (impl_->config.workers > 0U)
                                ? static_cast<int>(impl_->config.workers)
                                : tbb::task_arena::automatic;
  tbb::task_arena arena(arena_threads);

  struct ActiveDepotsGuard {
    CompiledPipeline::Impl* impl{nullptr};
    bool attached{false};

    explicit ActiveDepotsGuard(CompiledPipeline::Impl* p) : impl(p) {}
    ~ActiveDepotsGuard() { FinalizeAndDetach(); }

    void Attach(const std::vector<std::unique_ptr<SourceRuntime>>& srcs,
                const muon::edm::FrameDepot* ev_depot,
                const muon::edm::FrameDepot* j_depot) {
      if (impl == nullptr) {
        return;
      }
      std::lock_guard<std::mutex> lock(impl->depot_mu);
      impl->active_readout_depots.clear();
      impl->active_readout_depots.reserve(srcs.size());
      for (const auto& sr : srcs) {
        if (sr && sr->depot) {
          impl->active_readout_depots.push_back(sr->depot.get());
        }
      }
      impl->active_event_depots.clear();
      if (ev_depot != nullptr) {
        impl->active_event_depots.push_back(ev_depot);
      }
      if (j_depot != nullptr) {
        impl->active_event_depots.push_back(j_depot);
      }
      attached = true;
    }

    void FinalizeAndDetach() {
      if (impl == nullptr || !attached) {
        return;
      }
      std::lock_guard<std::mutex> lock(impl->depot_mu);
      impl->last_depot_stats =
          CollectDepotStats(impl->active_readout_depots, impl->active_event_depots);
      impl->active_readout_depots.clear();
      impl->active_event_depots.clear();
      attached = false;
    }
  } depots_guard(impl_.get());

  {
    tbb::flow::graph graph;
    std::unordered_map<std::string, tbb::flow::broadcast_node<muon::edm::FrameLease>*> producers;

    // 1. Build sources (input_node -> limiter_node -> broadcast_node; join-paced loops omit input_node).
    src_runtimes.reserve(impl_->config.sources.size());
    for (const auto& src_spec : impl_->config.sources) {
      auto sr = std::make_unique<SourceRuntime>();
      sr->id = src_spec.id;
      sr->loop = src_spec.loop;
      sr->source = impl_->sources[src_spec.id];
      const bool join_paced = join_paced_loop_sources.count(src_spec.id) > 0U;
      const std::size_t src_cap = join_paced ? std::max(readout_cap, event_cap + 8U) : readout_cap;
      sr->depot = std::make_unique<muon::edm::FrameDepot>(
          src_cap, impl_->schema, muon::edm::DepotKind::kReadout);
      sr->bcast = std::make_unique<tbb::flow::broadcast_node<muon::edm::FrameLease>>(graph);

      if (!join_paced) {
        sr->limiter =
            std::make_unique<tbb::flow::limiter_node<muon::edm::FrameLease>>(graph, max_inflight);
        tbb::flow::limiter_node<muon::edm::FrameLease>* lim_ptr = sr->limiter.get();
        sr->depot->SetOnRecycle([lim_ptr]() {
          lim_ptr->decrementer().try_put(tbb::flow::continue_msg{});
        });

        SourceRuntime* sr_raw = sr.get();
        sr->input = std::make_unique<tbb::flow::input_node<muon::edm::FrameLease>>(
            graph, [&, sr_raw](tbb::flow_control& fc) -> muon::edm::FrameLease {
              if (failed.load(std::memory_order_acquire)) {
                fc.stop();
                return {};
              }
              if (sr_raw->loop && non_loop_sources_eof.load(std::memory_order_acquire)) {
                const std::uint64_t target = primary_batches_emitted.load(std::memory_order_acquire);
                if (sr_raw->source->TotalBatchesRead() >= target) {
                  fc.stop();
                  return {};
                }
              }
              muon::edm::FrameLease lease = sr_raw->depot->AcquireBlocking(&sr_raw->stop_flag);
              if (!lease.valid()) {
                fc.stop();
                return {};
              }
              std::uint64_t bid = 0U;
              std::uint64_t seq = 0U;
              std::uint64_t ekey = 0U;
              bool eof = false;
              std::string err;
              if (!sr_raw->source->NextBatch(*lease, bid, seq, ekey, eof, err)) {
                record_error("Source '" + sr_raw->id + "' error: " + err);
                fc.stop();
                return {};
              }
              if (eof) {
                if (!sr_raw->loop) {
                  if (active_non_loop_sources.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
                    non_loop_sources_eof.store(true, std::memory_order_release);
                  }
                }
                fc.stop();
                return {};
              }
              lease->set_batch_id(bid);
              lease->set_seq_no(seq);
              lease->set_event_key(ekey);
              if (!impl_->conditions.run_id.empty()) {
                lease->set_run_id(impl_->conditions.run_id);
              }
              CommitAllStagedSlots(*lease);
              lease->FreezeHeader();
              if (!sr_raw->loop) {
                primary_batches_emitted.fetch_add(1U, std::memory_order_relaxed);
              }
              return lease;
            });

        tbb::flow::make_edge(*sr->input, *sr->limiter);
        tbb::flow::make_edge(*sr->limiter, *sr->bcast);
      }
      producers[sr->id] = sr->bcast.get();
      src_by_id[sr->id] = sr.get();
      src_runtimes.push_back(std::move(sr));
    }

    depots_guard.Attach(src_runtimes, event_depot.get(), join_depot.get());

    // 2. Build compiled stage nodes + lightweight tap branches.
    std::vector<StageRuntime> stage_runtimes(impl_->stages.size());
    for (std::size_t idx = 0; idx < impl_->stages.size(); ++idx) {
      auto& cs = *impl_->stages[idx];
      auto& rt = stage_runtimes[idx];

      rt.out_bcast = std::make_unique<tbb::flow::broadcast_node<muon::edm::FrameLease>>(graph);
      rt.tap_bcast = std::make_unique<tbb::flow::broadcast_node<muon::edm::FrameLease>>(graph);

      std::atomic<TapDispatcher*>* hook_ptr = &cs.tap_hook;
      std::string stage_id_copy = cs.cfg.id;
      ITelemetrySink* tel_sink = impl_->telemetry_sink;
      rt.tap_lightweight = std::make_unique<tbb::flow::function_node<
          muon::edm::FrameLease, tbb::flow::continue_msg, tbb::flow::lightweight>>(
          graph, tbb::flow::unlimited,
          [hook_ptr, stage_id_copy, tel_sink](const muon::edm::FrameLease& lease) {
            if (auto* hook = hook_ptr->load(std::memory_order_acquire)) {
              hook->EnqueueLightweight(lease);
            }
            if (tel_sink != nullptr && lease.valid()) {
              tel_sink->OnTapFrame(stage_id_copy, lease);
            }
            return tbb::flow::continue_msg{};
          });
      tbb::flow::make_edge(*rt.tap_bcast, *rt.tap_lightweight);

      auto emit_tap = [hook_ptr, tap_b = rt.tap_bcast.get()](const muon::edm::FrameLease& l) {
        if (hook_ptr->load(std::memory_order_acquire) != nullptr && l.valid()) {
          tap_b->try_put(l);
        }
      };

      const std::size_t conc =
          (cs.desc.concurrency == StageConcurrency::kSerial) ? tbb::flow::serial
                                                             : tbb::flow::unlimited;

      if (cs.desc.kind == NodeKind::kOrderedWindow) {
        rt.seq_node = std::make_unique<tbb::flow::sequencer_node<muon::edm::FrameLease>>(
            graph, [](const muon::edm::FrameLease& f) -> std::size_t {
              return static_cast<std::size_t>(f.seq_no());
            });
        rt.mf_node = std::make_unique<
            tbb::flow::multifunction_node<muon::edm::FrameLease, std::tuple<muon::edm::FrameLease>>>(
            graph, tbb::flow::serial,
            [&, idx, emit_tap](
                const muon::edm::FrameLease& in_lease,
                tbb::flow::multifunction_node<
                    muon::edm::FrameLease,
                    std::tuple<muon::edm::FrameLease>>::output_ports_type& out_ports) {
              if (!in_lease.valid() || failed.load(std::memory_order_acquire)) {
                return;
              }
              auto& stage_obj = *impl_->stages[idx];
              const auto t0 = std::chrono::steady_clock::now();
              StageExecContext ctx;
              ctx.conditions = &impl_->conditions;
              ctx.schema = &impl_->schema;
              ctx.event_depot = event_depot.get();
              ctx.metrics = stage_obj.metrics.get();
              ctx.telemetry = impl_->telemetry_sink;
              ctx.run_id = impl_->conditions.run_id;

              std::vector<muon::edm::FrameLease> produced;
              std::uint64_t streamed_rows = 0U;
              ctx.window_emit = [&](muon::edm::FrameLease out_l) {
                if (!out_l.valid() || failed.load(std::memory_order_acquire)) {
                  return;
                }
                CommitAllStagedSlots(*out_l);
                out_l->FreezeHeader();
                streamed_rows += CountAndRecordSlotsRows(
                    *out_l, stage_obj.output_slots, stage_obj.metrics.get());
                emit_tap(out_l);
                std::get<0>(out_ports).try_put(std::move(out_l));
              };
              std::string err;
              const bool ok = stage_obj.stage->ProcessWindowed(in_lease, produced, ctx, err);
              const auto dt = static_cast<std::uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count());
              std::uint64_t r_out = streamed_rows;
              if (ok) {
                for (auto& out_l : produced) {
                  if (out_l.valid()) {
                    CommitAllStagedSlots(*out_l);
                    out_l->FreezeHeader();
                    r_out += CountAndRecordSlotsRows(
                        *out_l, stage_obj.output_slots, stage_obj.metrics.get());
                    emit_tap(out_l);
                    std::get<0>(out_ports).try_put(std::move(out_l));
                  }
                }
              }
              if (stage_obj.metrics) {
                stage_obj.metrics->RecordCall(
                    CountSlotsRows(*in_lease, stage_obj.input_slots), r_out, dt, ok);
              }
              if (!ok) {
                record_error("Stage '" + stage_obj.cfg.id + "' failed: " + err);
              }
            });
        tbb::flow::make_edge(*rt.seq_node, *rt.mf_node);
        tbb::flow::make_edge(tbb::flow::output_port<0>(*rt.mf_node), *rt.out_bcast);

        if (cs.resolved_from.size() != 1U) {
          error_out = "OrderedWindow stage '" + cs.cfg.id + "' must have exactly 1 upstream input";
          return false;
        }
        tbb::flow::make_edge(*producers.at(cs.resolved_from[0]), *rt.seq_node);
      } else if (cs.desc.kind == NodeKind::kRunReducer) {
        rt.mf_node = std::make_unique<
            tbb::flow::multifunction_node<muon::edm::FrameLease, std::tuple<muon::edm::FrameLease>>>(
            graph, tbb::flow::serial,
            [&, idx, emit_tap](
                const muon::edm::FrameLease& in_lease,
                tbb::flow::multifunction_node<
                    muon::edm::FrameLease,
                    std::tuple<muon::edm::FrameLease>>::output_ports_type& /*out_ports*/) {
              if (!in_lease.valid() || failed.load(std::memory_order_acquire)) {
                return;
              }
              auto& stage_obj = *impl_->stages[idx];
              const auto t0 = std::chrono::steady_clock::now();
              StageExecContext ctx;
              ctx.conditions = &impl_->conditions;
              ctx.schema = &impl_->schema;
              ctx.event_depot = event_depot.get();
              ctx.metrics = stage_obj.metrics.get();
              ctx.telemetry = impl_->telemetry_sink;
              ctx.run_id = impl_->conditions.run_id;

              std::string err;
              const bool ok = stage_obj.stage->Accumulate(*in_lease, ctx, err);
              const auto dt = static_cast<std::uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count());
              if (stage_obj.metrics) {
                stage_obj.metrics->RecordCall(
                    CountSlotsRows(*in_lease, stage_obj.input_slots), 0U, dt, ok);
              }
              emit_tap(in_lease);
              if (!ok) {
                record_error("Stage '" + stage_obj.cfg.id + "' failed: " + err);
              }
            });
        tbb::flow::make_edge(tbb::flow::output_port<0>(*rt.mf_node), *rt.out_bcast);

        if (cs.resolved_from.size() != 1U) {
          error_out = "RunReducer stage '" + cs.cfg.id + "' must have exactly 1 upstream input";
          return false;
        }
        tbb::flow::make_edge(*producers.at(cs.resolved_from[0]), *rt.mf_node);
      } else if (cs.resolved_from.size() >= 2U) {
        const std::size_t n_in = cs.resolved_from.size();
        if (n_in > 4U) {
          error_out = "Stage '" + cs.cfg.id + "' exceeds maximum 4 join inputs";
          return false;
        }
        IStage* stage_raw = cs.stage.get();
        auto key_fn = [stage_raw](const muon::edm::FrameLease& f, std::size_t in_idx) {
          return stage_raw->ExtractJoinKey(f, in_idx);
        };

        auto run_join = [&, idx, emit_tap](
                            std::vector<muon::edm::FrameLease> inputs) -> muon::edm::FrameLease {
          if (failed.load(std::memory_order_acquire)) {
            return {};
          }
          auto& stage_obj = *impl_->stages[idx];
          const auto t0 = std::chrono::steady_clock::now();
          StageExecContext ctx;
          ctx.conditions = &impl_->conditions;
          ctx.schema = &impl_->schema;
          ctx.event_depot = event_depot.get();
          ctx.join_depot = join_depot.get();
          ctx.metrics = stage_obj.metrics.get();
          ctx.telemetry = impl_->telemetry_sink;
          ctx.run_id = impl_->conditions.run_id;

          std::uint64_t r_in = 0U;
          for (const auto& il : inputs) {
            if (il.valid()) {
              r_in += CountSlotsRows(*il, stage_obj.input_slots);
            }
          }

          muon::edm::FrameLease out_lease;
          bool ok = true;
          std::string err;
          if (stage_obj.desc.kind == NodeKind::kStreamJoin ||
              stage_obj.stage->SupportsMultiFrameJoin()) {
            ok = stage_obj.stage->ProcessJoin(inputs, out_lease, ctx, err);
            if (ok && out_lease.valid()) {
              CommitAllStagedSlots(*out_lease);
              out_lease->FreezeHeader();
            }
          } else {
            // Fan-in parallel transform after broadcast: merge/reuse batch frame.
            out_lease = inputs[0];
            if (out_lease.valid()) {
              ok = stage_obj.stage->Process(*out_lease, ctx, err);
              if (ok) {
                CommitSlotsIfStaged(*out_lease, stage_obj.output_slots);
              }
            }
          }
          const auto dt = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count());
          const std::uint64_t r_out =
              (ok && out_lease.valid())
                  ? CountAndRecordSlotsRows(*out_lease, stage_obj.output_slots,
                                            stage_obj.metrics.get())
                  : 0U;
          if (stage_obj.metrics) {
            stage_obj.metrics->RecordCall(r_in, r_out, dt, ok);
          }
          if (!ok) {
            record_error("Stage '" + stage_obj.cfg.id + "' failed: " + err);
            return {};
          }
          emit_tap(out_lease);
          return out_lease;
        };

        const std::int64_t ts_window_ns =
            (cs.desc.kind == NodeKind::kStreamJoin || stage_raw->SupportsMultiFrameJoin())
                ? stage_raw->JoinTimestampWindowNs()
                : 0;
        if (ts_window_ns > 0) {
          rt.join_handle = std::make_unique<TimestampWindowJoinHandle>(
              graph, n_in, ts_window_ns,
              [stage_raw](const muon::edm::FrameLease& f, std::size_t in_idx) {
                return stage_raw->ExtractJoinTimestampNs(f, in_idx);
              },
              run_join);
        } else if (n_in == 2U) {
          using Tup2 = std::tuple<muon::edm::FrameLease, muon::edm::FrameLease>;
          rt.join_handle = std::make_unique<JoinHandleN<2>>(
              graph, key_fn, [run_join](const Tup2& t) {
                return run_join({std::get<0>(t), std::get<1>(t)});
              });
        } else if (n_in == 3U) {
          using Tup3 =
              std::tuple<muon::edm::FrameLease, muon::edm::FrameLease, muon::edm::FrameLease>;
          rt.join_handle = std::make_unique<JoinHandleN<3>>(
              graph, key_fn, [run_join](const Tup3& t) {
                return run_join({std::get<0>(t), std::get<1>(t), std::get<2>(t)});
              });
        } else {
          using Tup4 = std::tuple<muon::edm::FrameLease,
                                  muon::edm::FrameLease,
                                  muon::edm::FrameLease,
                                  muon::edm::FrameLease>;
          rt.join_handle = std::make_unique<JoinHandleN<4>>(
              graph, key_fn, [run_join](const Tup4& t) {
                return run_join({std::get<0>(t), std::get<1>(t), std::get<2>(t), std::get<3>(t)});
              });
        }
        std::vector<SourceRuntime*> paced_sources;
        for (std::size_t p = 1U; p < n_in; ++p) {
          if (join_paced_loop_sources.count(cs.resolved_from[p]) > 0U) {
            paced_sources.push_back(src_by_id.at(cs.resolved_from[p]));
          }
          tbb::flow::make_edge(*producers.at(cs.resolved_from[p]),
                               rt.join_handle->InputPort(p));
        }
        if (!paced_sources.empty()) {
          rt.loop_pump = std::make_unique<
              tbb::flow::function_node<muon::edm::FrameLease, muon::edm::FrameLease>>(
              graph, tbb::flow::serial,
              [&, paced_sources, stage_raw, ts_window_ns](
                  muon::edm::FrameLease f0) -> muon::edm::FrameLease {
                if (!f0.valid() || failed.load(std::memory_order_acquire)) {
                  return {};
                }
                const std::uint64_t join_key = stage_raw->ExtractJoinKey(f0, 0U);
                for (SourceRuntime* aux_sr : paced_sources) {
                  muon::edm::FrameLease aux_lease =
                      aux_sr->depot->AcquireBlocking(&aux_sr->stop_flag);
                  if (!aux_lease.valid()) {
                    return {};
                  }
                  std::uint64_t bid = 0U, seq = 0U, ekey = 0U;
                  bool eof = false;
                  std::string err;
                  if (!aux_sr->source->NextBatch(*aux_lease, bid, seq, ekey, eof, err)) {
                    record_error("Source '" + aux_sr->id + "' error: " + err);
                    return {};
                  }
                  if (eof) {
                    record_error("Looped source '" + aux_sr->id + "' unexpectedly hit EOF");
                    return {};
                  }
                  aux_lease->set_batch_id(join_key);
                  aux_lease->set_event_key(join_key);
                  aux_lease->set_seq_no(f0.seq_no());
                  if (ts_window_ns <= 0 || aux_lease->timestamp_ns() == 0U) {
                    aux_lease->set_timestamp_ns(f0->timestamp_ns());
                  }
                  aux_lease->set_run_id(impl_->conditions.run_id);
                  CommitAllStagedSlots(*aux_lease);
                  aux_lease->FreezeHeader();
                  aux_sr->bcast->try_put(std::move(aux_lease));
                }
                return f0;
              });
          tbb::flow::make_edge(*producers.at(cs.resolved_from[0]), *rt.loop_pump);
          tbb::flow::make_edge(*rt.loop_pump, rt.join_handle->InputPort(0));
        } else {
          tbb::flow::make_edge(*producers.at(cs.resolved_from[0]),
                               rt.join_handle->InputPort(0));
        }
        tbb::flow::make_edge(rt.join_handle->OutputSender(), *rt.out_bcast);
      } else {
        rt.fn_node =
            std::make_unique<tbb::flow::function_node<muon::edm::FrameLease, muon::edm::FrameLease>>(
                graph, conc,
                [&, idx, emit_tap](muon::edm::FrameLease lease) -> muon::edm::FrameLease {
                  if (!lease.valid() || failed.load(std::memory_order_acquire)) {
                    return {};
                  }
                  auto& stage_obj = *impl_->stages[idx];
                  const auto t0 = std::chrono::steady_clock::now();
                  StageExecContext ctx;
                  ctx.conditions = &impl_->conditions;
                  ctx.schema = &impl_->schema;
                  ctx.event_depot = event_depot.get();
                  ctx.metrics = stage_obj.metrics.get();
                  ctx.telemetry = impl_->telemetry_sink;
                  ctx.run_id = impl_->conditions.run_id;

                  const std::uint64_t r_in = CountSlotsRows(*lease, stage_obj.input_slots);
                  std::string err;
                  const bool ok = stage_obj.stage->Process(*lease, ctx, err);
                  const auto dt = static_cast<std::uint64_t>(
                      std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count());
                  if (ok) {
                    CommitSlotsIfStaged(*lease, stage_obj.output_slots);
                  }
                  const std::uint64_t r_out =
                      ok ? CountAndRecordSlotsRows(*lease, stage_obj.output_slots,
                                                   stage_obj.metrics.get())
                         : 0U;
                  if (stage_obj.metrics) {
                    stage_obj.metrics->RecordCall(r_in, r_out, dt, ok);
                  }
                  if (!ok) {
                    record_error("Stage '" + stage_obj.cfg.id + "' failed: " + err);
                    return {};
                  }
                  emit_tap(lease);
                  return lease;
                });
        if (cs.resolved_from.size() == 1U) {
          tbb::flow::make_edge(*producers.at(cs.resolved_from[0]), *rt.fn_node);
        }
        tbb::flow::make_edge(*rt.fn_node, *rt.out_bcast);
      }

      producers[cs.cfg.id] = rt.out_bcast.get();
    }

    // 3. Wire sinks to configured outputs or terminal leaf stages (with per-sink mutex guard).
    std::vector<SinkRuntime> sink_runtimes;
    std::unordered_map<IDataSink*, std::shared_ptr<std::mutex>> sink_mutexes;
    auto wire_sink = [&](const std::string& from_stage, const std::shared_ptr<IDataSink>& sink) {
      auto pit = producers.find(from_stage);
      if (pit == producers.end() || !sink) {
        return;
      }
      auto& sink_mu = sink_mutexes[sink.get()];
      if (!sink_mu) {
        sink_mu = std::make_shared<std::mutex>();
      }
      SinkRuntime sr;
      sr.node = std::make_unique<
          tbb::flow::function_node<muon::edm::FrameLease, tbb::flow::continue_msg>>(
          graph, tbb::flow::serial,
          [&, sink, sink_mu](const muon::edm::FrameLease& lease) {
            if (!lease.valid() || failed.load(std::memory_order_acquire)) {
              return tbb::flow::continue_msg{};
            }
            std::string err;
            std::lock_guard<std::mutex> lock(*sink_mu);
            if (!sink->Consume(*lease, err)) {
              record_error("Sink '" + std::string(sink->Name()) + "' failed: " + err);
            }
            return tbb::flow::continue_msg{};
          });
      if (!has_stream_join) {
        sr.seq_node = std::make_unique<tbb::flow::sequencer_node<muon::edm::FrameLease>>(
            graph, [](const muon::edm::FrameLease& f) -> std::size_t {
              return static_cast<std::size_t>(f.seq_no());
            });
        tbb::flow::make_edge(*pit->second, *sr.seq_node);
        tbb::flow::make_edge(*sr.seq_node, *sr.node);
      } else {
        tbb::flow::make_edge(*pit->second, *sr.node);
      }
      sink_runtimes.push_back(std::move(sr));
    };

    for (const auto& out_spec : impl_->config.outputs) {
      auto sit = impl_->sinks.find(out_spec.id);
      if (sit != impl_->sinks.end() && sit->second) {
        wire_sink(out_spec.from, sit->second);
      }
    }
    if (sink_runtimes.empty() && !impl_->active_output_stages.empty()) {
      auto def_it = impl_->sinks.find("default");
      if (def_it != impl_->sinks.end() && def_it->second) {
        for (const auto& leaf : impl_->active_output_stages) {
          wire_sink(leaf, def_it->second);
        }
      }
    }

    // 4. Execute Phase 1 (streaming sources to EOF) + deterministic Phase 2 EOF flushes.
    arena.execute([&]() {
      for (auto& sr : src_runtimes) {
        if (sr->input) {
          sr->input->activate();
        }
      }
      graph.wait_for_all();

      for (std::size_t idx = 0; idx < impl_->stages.size() && !failed.load(); ++idx) {
        auto& cs = *impl_->stages[idx];
        auto& rt = stage_runtimes[idx];
        StageExecContext ctx;
        ctx.conditions = &impl_->conditions;
        ctx.schema = &impl_->schema;
        ctx.event_depot = event_depot.get();
        ctx.metrics = cs.metrics.get();
        ctx.telemetry = impl_->telemetry_sink;
        ctx.run_id = impl_->conditions.run_id;

        if (cs.desc.kind == NodeKind::kOrderedWindow) {
          std::vector<muon::edm::FrameLease> flushed;
          std::uint64_t flushed_frames = 0U;
          std::uint64_t flushed_rows = 0U;
          ctx.window_emit = [&](muon::edm::FrameLease fl) {
            if (!fl.valid()) {
              return;
            }
            CommitAllStagedSlots(*fl);
            fl->FreezeHeader();
            ++flushed_frames;
            flushed_rows += CountAndRecordSlotsRows(*fl, cs.output_slots, cs.metrics.get());
            if (cs.tap_hook.load(std::memory_order_acquire) != nullptr) {
              rt.tap_bcast->try_put(fl);
            }
            rt.out_bcast->try_put(std::move(fl));
            // Drain immediately so bounded EventDepot capacity recycles before
            // the next FlushWindowed batch calls AcquireBlocking(), even at workers=1.
            graph.wait_for_all();
          };
          std::string err;
          const auto t0 = std::chrono::steady_clock::now();
          const bool ok = cs.stage->FlushWindowed(flushed, ctx, err);
          const auto dt = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count());
          if (!ok) {
            if (cs.metrics) {
              cs.metrics->RecordFlush(0U, 0U, dt, false);
            }
            record_error("FlushWindowed failed on '" + cs.cfg.id + "': " + err);
            break;
          }
          for (auto& fl : flushed) {
            if (fl.valid()) {
              CommitAllStagedSlots(*fl);
              fl->FreezeHeader();
              ++flushed_frames;
              flushed_rows +=
                  CountAndRecordSlotsRows(*fl, cs.output_slots, cs.metrics.get());
              if (cs.tap_hook.load(std::memory_order_acquire) != nullptr) {
                rt.tap_bcast->try_put(fl);
              }
              rt.out_bcast->try_put(std::move(fl));
            }
          }
          if (cs.metrics) {
            cs.metrics->RecordFlush(flushed_frames, flushed_rows, dt, true);
          }
          graph.wait_for_all();
        } else if (cs.desc.kind == NodeKind::kRunReducer) {
          muon::edm::FrameLease final_lease;
          std::string err;
          const auto t0 = std::chrono::steady_clock::now();
          const bool ok = cs.stage->FinalizeRun(final_lease, ctx, err);
          const auto dt = static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count());
          if (!ok) {
            if (cs.metrics) {
              cs.metrics->RecordFlush(0U, 0U, dt, false);
            }
            record_error("FinalizeRun failed on '" + cs.cfg.id + "': " + err);
            break;
          }
          if (final_lease.valid()) {
            CommitAllStagedSlots(*final_lease);
            final_lease->FreezeHeader();
            const std::uint64_t final_rows =
                CountAndRecordSlotsRows(*final_lease, cs.output_slots, cs.metrics.get());
            if (cs.metrics) {
              cs.metrics->RecordFlush(1U, final_rows, dt, true);
            }
            if (cs.tap_hook.load(std::memory_order_acquire) != nullptr) {
              rt.tap_bcast->try_put(final_lease);
            }
            rt.out_bcast->try_put(std::move(final_lease));
          } else if (cs.metrics) {
            cs.metrics->RecordFlush(0U, 0U, dt, true);
          }
          graph.wait_for_all();
        } else if (rt.join_handle != nullptr) {
          std::vector<muon::edm::FrameLease> flushed_joins;
          rt.join_handle->FlushAtEof(flushed_joins);
          for (auto& fl : flushed_joins) {
            if (fl.valid()) {
              rt.out_bcast->try_put(std::move(fl));
            }
          }
          if (!flushed_joins.empty()) {
            graph.wait_for_all();
          }
        }
      }
    });

    // Stop any running tap consumer threads cleanly so 100% of FrameLeases recycle before exit.
    for (auto& cs_ptr : impl_->stages) {
      cs_ptr->tap_hook.store(nullptr, std::memory_order_release);
      if (cs_ptr->tap_dispatcher) {
        cs_ptr->tap_dispatcher->Disable();
      }
    }

    // Clear recycle callbacks before stack graph nodes go out of scope.
    for (auto& sr : src_runtimes) {
      sr->depot->SetOnRecycle(nullptr);
    }
  }  // flow::graph destroyed here -> every buffered FrameLease returned cleanly.

  // Synchronize final depot statistics (readout depots + event depot) & detach active pointers
  // before local runtime depots destruct, then emit telemetry snapshots.
  depots_guard.FinalizeAndDetach();

  if (impl_->telemetry_sink != nullptr) {
    for (const auto& snap : MetricsSnapshots()) {
      impl_->telemetry_sink->OnStageMetrics(snap);
    }
  }

  for (auto& sr : src_runtimes) {
    if (sr->source) {
      sr->source->Close();
    }
  }

  std::string close_err;
  for (auto& kv : impl_->sinks) {
    if (kv.second && !kv.second->Close(close_err)) {
      if (!failed.load()) {
        error_out = close_err;
        return false;
      }
    }
  }

  if (failed.load()) {
    std::lock_guard<std::mutex> lock(err_mu);
    error_out = runtime_err;
    return false;
  }
  return true;
}

bool LoadPipelineConfigFromToml(const std::string& toml_path,
                                PipelineConfig& out,
                                std::string& error_out) {
  std::ifstream ifs(toml_path, std::ios::binary);
  if (!ifs.is_open()) {
    error_out = "Failed to open pipeline TOML: " + toml_path;
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const fs::path p(toml_path);
  return LoadPipelineConfigFromTomlString(oss.str(), p.parent_path().string(), out, error_out);
}

bool LoadPipelineConfigFromTomlString(std::string_view toml_text,
                                      const std::string& base_dir,
                                      PipelineConfig& out,
                                      std::string& error_out) {
  PipelineConfig cfg;
  cfg.base_dir = base_dir;
  try {
    const auto tbl = toml::parse(toml_text);

    if (const auto* pipe = tbl["pipeline"].as_table()) {
      if (auto v = (*pipe)["name"].value<std::string>()) cfg.name = *v;
      if (auto v = (*pipe)["workers"].value<std::int64_t>())
        cfg.workers = static_cast<std::uint32_t>(std::max<std::int64_t>(0, *v));
      if (auto v = (*pipe)["readout_depot_capacity"].value<std::int64_t>())
        cfg.readout_depot_capacity = static_cast<std::size_t>(std::max<std::int64_t>(2, *v));
      if (auto v = (*pipe)["event_depot_capacity"].value<std::int64_t>())
        cfg.event_depot_capacity = static_cast<std::size_t>(std::max<std::int64_t>(2, *v));
      if (auto v = (*pipe)["depot_capacity"].value<std::int64_t>()) {
        const auto cap = static_cast<std::size_t>(std::max<std::int64_t>(2, *v));
        cfg.readout_depot_capacity = cap;
        cfg.event_depot_capacity = cap;
      }
      if (auto v = (*pipe)["max_inflight"].value<std::int64_t>())
        cfg.max_inflight = static_cast<std::size_t>(std::max<std::int64_t>(1, *v));
      if (auto v = (*pipe)["metrics"].value<std::string>()) {
        if (!ParseMetricsMode(*v, cfg.metrics)) {
          error_out = "Unknown pipeline.metrics mode '" + *v + "'";
          return false;
        }
      }
      if (const auto* arr = (*pipe)["plugins"].as_array()) {
        for (const auto& elem : *arr) {
          if (auto p = elem.value<std::string>()) {
            const fs::path pp(*p);
            if (pp.has_parent_path() ||
                (!base_dir.empty() && fs::exists(fs::path(base_dir) / pp))) {
              cfg.plugins.push_back(ResolveConfigPath(base_dir, *p));
            } else {
              cfg.plugins.push_back(*p);
            }
          }
        }
      }
    }

    if (const auto* cond = tbl["conditions"].as_table()) {
      auto& c = cfg.conditions;
      if (auto v = (*cond)["detector_model"].value<std::string>()) c.detector_model = *v;
      if (auto v = (*cond)["site_config_dir"].value<std::string>()) c.site_config_dir = *v;
      if (auto v = (*cond)["conditions_db"].value<std::string>()) c.conditions_db_path = *v;
      if (auto v = (*cond)["campaign_json"].value<std::string>()) c.campaign_json_path = *v;
      if (auto v = (*cond)["channel_map_dir"].value<std::string>()) c.channel_map_dir = *v;
      if (auto v = (*cond)["pedestal_csv"].value<std::string>()) c.pedestal_csv_path = *v;
      if (auto v = (*cond)["gain_csv"].value<std::string>()) c.gain_csv_path = *v;
      if (auto v = (*cond)["geometry_json"].value<std::string>()) c.geometry_json_path = *v;
      if (auto v = (*cond)["layer_tuning_json"].value<std::string>()) c.layer_tuning_json_path = *v;
      if (auto v = (*cond)["run_id"].value<std::string>()) c.run_id = *v;
      if (const auto* dl = (*cond)["dut_layers"].as_array()) {
        c.dut_layers.clear();
        for (const auto& elem : *dl) {
          if (auto iv = elem.value<std::int64_t>()) {
            if (*iv >= 0 && *iv < 16) {
              c.dut_layers.push_back(static_cast<std::int8_t>(*iv));
            }
          }
        }
      }
      if (const auto* dis = (*cond)["disabled_layers"].as_array()) {
        c.disabled_layers.clear();
        for (const auto& elem : *dis) {
          if (auto iv = elem.value<std::int64_t>()) {
            if (*iv >= 0 && *iv < 16) {
              c.disabled_layers.push_back(static_cast<std::int8_t>(*iv));
            }
          }
        }
      }
      if (auto v = (*cond)["hot_mask"].value<std::string>()) c.hot_mask_spec = *v;
      if (auto v = (*cond)["hot_strip_occupancy_limit"].value<double>()) {
        c.hot_strip_occupancy_limit = std::max(0.0, *v);
      }
      if (auto v = (*cond)["clip_box"].value<std::string>()) c.clip_box = *v;
      if (const auto* mr = (*cond)["mount_rotation_deg"].as_array()) {
        if (mr->size() != 3U) {
          error_out = "conditions.mount_rotation_deg must have exactly 3 numeric elements [roll, pitch, yaw]";
          return false;
        }
        std::array<double, 3> rot{0.0, 0.0, 0.0};
        for (std::size_t i = 0U; i < 3U; ++i) {
          if (auto dv = (*mr)[i].value<double>()) {
            rot[i] = *dv;
          } else if (auto iv = (*mr)[i].value<std::int64_t>()) {
            rot[i] = static_cast<double>(*iv);
          } else {
            error_out = "conditions.mount_rotation_deg elements must be numeric";
            return false;
          }
        }
        c.has_mount_rotation_deg = true;
        c.mount_rotation_deg = rot;
      }
      if (auto v = (*cond)["signal_polarity"].value<std::string>()) {
        if (!ParseSignalPolarity(*v, c.signal_polarity)) {
          error_out = "Unknown conditions.signal_polarity '" + *v + "'";
          return false;
        }
      }
      if (auto v = (*cond)["seed_sn"].value<double>()) c.seed_sn = *v;
      if (auto v = (*cond)["neighbor_sn"].value<double>()) c.neighbor_sn = *v;
      if (auto v = (*cond)["zero_suppress_sigma"].value<double>()) c.zero_suppress_sigma = *v;
      if (auto v = (*cond)["min_signal_adc"].value<double>()) c.min_signal_adc = *v;
      if (auto v = (*cond)["event_window_ns"].value<double>()) c.event_window_ns = *v;
      if (auto v = (*cond)["max_track_rmse_mm"].value<double>()) c.max_track_rmse_mm = *v;
    }

    if (const auto* srcs = tbl["sources"].as_array()) {
      for (const auto& elem : *srcs) {
        const auto* st = elem.as_table();
        if (!st) continue;
        SourceSpec spec;
        if (auto v = (*st)["id"].value<std::string>()) spec.id = *v;
        if (auto v = (*st)["kind"].value<std::string>()) spec.kind = *v;
        if (auto v = (*st)["path"].value<std::string>())
          spec.path = ResolveConfigPath(base_dir, *v);
        if (auto v = (*st)["batch_frames"].value<std::int64_t>())
          spec.batch_frames = static_cast<std::size_t>(std::max<std::int64_t>(1, *v));
        if (auto v = (*st)["loop"].value<bool>()) spec.loop = *v;
        if (auto v = (*st)["column_tag"].value<std::string>()) spec.column_tag = *v;
        if (auto v = (*st)["column_type"].value<std::string>()) spec.column_type = *v;
        cfg.sources.push_back(std::move(spec));
      }
    }
    if (cfg.sources.empty()) {
      cfg.sources.push_back(SourceSpec{});
    }

    if (const auto* stgs = tbl["stages"].as_array()) {
      for (const auto& elem : *stgs) {
        const auto* st = elem.as_table();
        if (!st) continue;
        StageConfig sc;
        if (auto v = (*st)["id"].value<std::string>()) sc.id = *v;
        if (auto v = (*st)["type"].value<std::string>()) sc.type = *v;
        if (const auto* from_arr = (*st)["from"].as_array()) {
          for (const auto& fe : *from_arr) {
            if (auto fs_v = fe.value<std::string>()) sc.from.push_back(*fs_v);
          }
        } else if (auto fs_v = (*st)["from"].value<std::string>()) {
          sc.from.push_back(*fs_v);
        }
        if (const auto* ports_tbl = (*st)["ports"].as_table()) {
          for (const auto& [k, v] : *ports_tbl) {
            if (auto sv = v.value<std::string>()) {
              sc.port_tags[std::string(k.str())] = *sv;
            }
          }
        }
        if (const auto* params_tbl = (*st)["params"].as_table()) {
          for (const auto& [k, v] : *params_tbl) {
            sc.params.Set(std::string(k.str()), TomlScalarToString(v));
          }
        }
        cfg.stages.push_back(std::move(sc));
      }
    }

    if (const auto* taps = tbl["taps"].as_array()) {
      for (const auto& elem : *taps) {
        const auto* tt = elem.as_table();
        if (!tt) continue;
        TapSpec ts;
        if (auto v = (*tt)["stage_id"].value<std::string>()) ts.stage_id = *v;
        if (auto v = (*tt)["stage"].value<std::string>()) ts.stage_id = *v;
        if (auto v = (*tt)["rate_hz"].value<double>()) ts.max_hz = *v;
        if (auto v = (*tt)["output"].value<std::string>())
          ts.output = ResolveConfigPath(base_dir, *v);
        cfg.taps.push_back(std::move(ts));
      }
    }

    if (const auto* outs = tbl["outputs"].as_array()) {
      for (const auto& elem : *outs) {
        const auto* ot = elem.as_table();
        if (!ot) continue;
        OutputSpec os;
        if (auto v = (*ot)["id"].value<std::string>()) os.id = *v;
        if (auto v = (*ot)["kind"].value<std::string>()) os.kind = *v;
        if (auto v = (*ot)["from"].value<std::string>()) os.from = *v;
        if (auto v = (*ot)["path"].value<std::string>()) os.path = *v;
        if (const auto* cols = (*ot)["columns"].as_array()) {
          for (const auto& ce : *cols) {
            if (auto cs_v = ce.value<std::string>()) os.columns.push_back(*cs_v);
          }
        }
        cfg.outputs.push_back(std::move(os));
      }
    }
  } catch (const toml::parse_error& ex) {
    error_out = std::string("TOML parse error: ") + ex.what();
    return false;
  }

  out = std::move(cfg);
  return true;
}

void PipelineCompiler::RegisterSourceSchemaReader(std::string kind,
                                                  SourceSchemaReader reader) {
  auto& holder = SourceSchemaReaders();
  std::lock_guard<std::mutex> lock(holder.mu);
  holder.readers[std::move(kind)] = std::move(reader);
}

bool PipelineCompiler::Compile(const PipelineConfig& raw_cfg,
                               const CompileOptions& opts,
                               std::unique_ptr<CompiledPipeline>& out,
                               std::string& error_out) {
  muon::edm::RegisterBuiltinEdmColumns();

  PipelineConfig cfg = raw_cfg;
  if (opts.override_workers.has_value()) {
    cfg.workers = *opts.override_workers;
  }
  if (opts.override_metrics.has_value()) {
    cfg.metrics = *opts.override_metrics;
  }
  if (opts.override_conditions.has_value()) {
    cfg.conditions = *opts.override_conditions;
  }
  if (cfg.sources.empty()) {
    cfg.sources.push_back(SourceSpec{});
  }

  // Load configured and CLI-specified plugins.
  auto& reg = StageRegistry::Instance();
  for (const auto& p : cfg.plugins) {
    if (!reg.LoadPlugin(p, error_out)) {
      return false;
    }
  }
  for (const auto& p : opts.extra_plugins) {
    const std::string resolved = ResolveConfigPath(cfg.base_dir, p);
    if (!reg.LoadPlugin(resolved, error_out)) {
      return false;
    }
  }

  if (cfg.stages.empty()) {
    error_out = "PipelineConfig has no [[stages]]";
    return false;
  }

  // Validate unique source IDs & stage IDs.
  std::unordered_map<std::string, SourceSpec> src_map;
  for (const auto& s : cfg.sources) {
    if (s.id.empty() || !src_map.emplace(s.id, s).second) {
      error_out = "Invalid or duplicate source id '" + s.id + "'";
      return false;
    }
  }

  std::unordered_map<std::string, std::size_t> orig_stage_idx;
  for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
    const auto& sc = cfg.stages[i];
    if (sc.id.empty() || src_map.count(sc.id) > 0U ||
        !orig_stage_idx.emplace(sc.id, i).second) {
      error_out = "Invalid or duplicate stage id '" + sc.id + "'";
      return false;
    }
  }

  // Resolve implicit `from` edges cleanly before DAG sort.
  std::vector<std::vector<std::string>> resolved_from(cfg.stages.size());
  for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
    if (!cfg.stages[i].from.empty()) {
      resolved_from[i] = cfg.stages[i].from;
    } else if (i == 0U) {
      resolved_from[i] = {cfg.sources[0].id};
    } else {
      resolved_from[i] = {cfg.stages[i - 1U].id};
    }
    for (const auto& up : resolved_from[i]) {
      if (src_map.count(up) == 0U && orig_stage_idx.count(up) == 0U) {
        error_out = "Stage '" + cfg.stages[i].id + "' references unknown upstream '" + up + "'";
        return false;
      }
    }
  }

  // Kahn topological sort on full DAG (detect cycles early).
  std::vector<std::vector<std::size_t>> succs(cfg.stages.size());
  std::vector<std::size_t> indeg(cfg.stages.size(), 0U);
  for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
    for (const auto& up : resolved_from[i]) {
      auto it = orig_stage_idx.find(up);
      if (it != orig_stage_idx.end()) {
        succs[it->second].push_back(i);
        ++indeg[i];
      }
    }
  }

  std::queue<std::size_t> q;
  for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
    if (indeg[i] == 0U) {
      q.push(i);
    }
  }
  std::vector<std::size_t> topo_all;
  topo_all.reserve(cfg.stages.size());
  while (!q.empty()) {
    const std::size_t cur = q.front();
    q.pop();
    topo_all.push_back(cur);
    for (std::size_t nxt : succs[cur]) {
      if (--indeg[nxt] == 0U) {
        q.push(nxt);
      }
    }
  }
  if (topo_all.size() != cfg.stages.size()) {
    error_out = "Pipeline DAG contains a cycle";
    return false;
  }

  for (const auto& os : cfg.outputs) {
    if (!os.from.empty() && orig_stage_idx.count(os.from) == 0U &&
        src_map.count(os.from) == 0U) {
      error_out =
          "Output '" + os.id + "' references nonexistent stage/source '" + os.from + "'";
      return false;
    }
  }

  // Instantiate all stage descriptors once to inspect full schema before --until/--from slicing.
  std::vector<std::unique_ptr<IStage>> all_instances(cfg.stages.size());
  std::vector<StageDescriptor> all_descs(cfg.stages.size());
  for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
    auto inst = reg.Create(cfg.stages[i].type);
    if (!inst) {
      error_out = "Unknown pipeline stage type '" + cfg.stages[i].type + "' on stage '" +
                  cfg.stages[i].id + "'";
      return false;
    }
    all_descs[i] = inst->Describe();
    all_instances[i] = std::move(inst);
    if (!all_descs[i].param_schema.json_schema.empty()) {
      std::vector<muon::component::Diagnostic> diags;
      if (!reg.ValidateStageParams(cfg.stages[i].type, cfg.stages[i].params, cfg.stages[i].id, diags)) {
        error_out = "Invalid parameters on stage '" + cfg.stages[i].id + "' (" +
                    cfg.stages[i].type + ")";
        if (!diags.empty()) {
          error_out += " [" + diags.front().field_path + "]: " + diags.front().message;
        }
        return false;
      }
    }
  }

  // Apply `--until`, `--from`, `--keep` DAG slicing.
  std::vector<bool> keep_mask(cfg.stages.size(), true);
  if (!opts.until_stage.empty()) {
    auto it = orig_stage_idx.find(opts.until_stage);
    if (it == orig_stage_idx.end()) {
      error_out = "--until unknown stage '" + opts.until_stage + "'";
      return false;
    }
    std::fill(keep_mask.begin(), keep_mask.end(), false);
    std::queue<std::size_t> bfs;
    bfs.push(it->second);
    keep_mask[it->second] = true;
    while (!bfs.empty()) {
      const std::size_t cur = bfs.front();
      bfs.pop();
      for (const auto& up : resolved_from[cur]) {
        auto u_it = orig_stage_idx.find(up);
        if (u_it != orig_stage_idx.end() && !keep_mask[u_it->second]) {
          keep_mask[u_it->second] = true;
          bfs.push(u_it->second);
        }
      }
    }
  }

  std::unordered_set<std::string> pruned_upstream_tags;
  if (!opts.from_stage.empty()) {
    auto it = orig_stage_idx.find(opts.from_stage);
    if (it == orig_stage_idx.end() || !keep_mask[it->second]) {
      error_out = "--from unknown or excluded stage '" + opts.from_stage + "'";
      return false;
    }
    std::vector<bool> desc_mask(cfg.stages.size(), false);
    std::queue<std::size_t> bfs;
    bfs.push(it->second);
    desc_mask[it->second] = true;
    while (!bfs.empty()) {
      const std::size_t cur = bfs.front();
      bfs.pop();
      for (std::size_t nxt : succs[cur]) {
        if (keep_mask[nxt] && !desc_mask[nxt]) {
          desc_mask[nxt] = true;
          bfs.push(nxt);
        }
      }
    }
    for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
      if (keep_mask[i] && !desc_mask[i]) {
        keep_mask[i] = false;
        for (const auto& p : all_descs[i].ports) {
          if (p.is_output) {
            pruned_upstream_tags.insert(
                ResolveEffectivePortTag(cfg.stages[i], all_descs[i], p.port));
          }
        }
      }
    }
  }

  for (const auto& ks : opts.keep_stages) {
    if (orig_stage_idx.count(ks) == 0U) {
      error_out = "--keep unknown stage '" + ks + "'";
      return false;
    }
  }

  // Build BatchSchema cleanly (sources + resume source + kept stages), checking single-writer.
  auto compiled = std::make_unique<CompiledPipeline>();
  compiled->impl_->config = cfg;
  compiled->impl_->keep_stages = opts.keep_stages;
  compiled->impl_->conditions = cfg.conditions;
  if (!ResolveConditions(cfg, compiled->impl_->conditions, error_out)) {
    return false;
  }

  auto& schema = compiled->impl_->schema;

  // When `--from` is used, switch upstream pruned writers into source columns from primary/resume.
  if (!opts.from_stage.empty()) {
    if (opts.resume_source) {
      if (!opts.resume_source->DeclareOutputColumns(schema, cfg.sources[0].id, error_out)) {
        return false;
      }
      compiled->impl_->sources[cfg.sources[0].id] = opts.resume_source;
    }
    // Ensure every output column previously produced by pruned upstream stages exists in schema.
    for (std::size_t i : topo_all) {
      if (!keep_mask[i]) {
        for (const auto& p : all_descs[i].ports) {
          if (p.is_output) {
            const std::string tag = ResolveEffectivePortTag(cfg.stages[i], all_descs[i], p.port);
            if (schema.FindSlot(tag) == muon::edm::kInvalidSlotId) {
              if (schema.DeclareColumn(tag, p.type_name, cfg.sources[0].id, &error_out) ==
                  muon::edm::kInvalidSlotId) {
                return false;
              }
            }
          }
        }
      }
    }
  } else {
    for (const auto& s : cfg.sources) {
      auto pre_it = opts.preattached_sources.find(s.id);
      if (pre_it != opts.preattached_sources.end() && pre_it->second) {
        if (!pre_it->second->DeclareOutputColumns(schema, s.id, error_out)) {
          return false;
        }
        compiled->impl_->sources[s.id] = pre_it->second;
        continue;
      }

      PipelineCompiler::SourceSchemaReader reader;
      {
        auto& holder = SourceSchemaReaders();
        std::lock_guard<std::mutex> lock(holder.mu);
        auto rit = holder.readers.find(s.kind);
        if (rit != holder.readers.end()) {
          reader = rit->second;
        }
      }
      if (reader && !s.path.empty()) {
        if (!reader(s, schema, error_out)) {
          return false;
        }
        continue;
      }

      const auto [col_tag, col_type] = DefaultSourceColumn(s);
      if (!col_tag.empty() && !col_type.empty()) {
        if (schema.DeclareColumn(col_tag, col_type, s.id, &error_out) ==
            muon::edm::kInvalidSlotId) {
          return false;
        }
      }
    }
  }

  // Filter kept stages in topological order and validate ports + single-writer claims.
  std::unordered_set<std::string> has_downstream_consumer;
  for (std::size_t i : topo_all) {
    if (!keep_mask[i]) {
      continue;
    }
    auto cs_ptr = std::make_unique<CompiledStage>();
    auto& cs = *cs_ptr;
    cs.cfg = cfg.stages[i];
    cs.desc = all_descs[i];
    cs.stage = std::move(all_instances[i]);
    cs.metrics = std::make_unique<NodeMetrics>(cs.cfg.id, cs.desc.type, cfg.metrics);
    cs.tap_dispatcher = std::make_unique<TapDispatcher>(cs.cfg.id);

    // Remap any `from` reference targeting a stage pruned by `--from` to the primary resume source.
    std::vector<std::string> eff_from;
    for (const auto& up : resolved_from[i]) {
      auto u_it = orig_stage_idx.find(up);
      if (u_it != orig_stage_idx.end() && !keep_mask[u_it->second]) {
        if (std::find(eff_from.begin(), eff_from.end(), cfg.sources[0].id) == eff_from.end()) {
          eff_from.push_back(cfg.sources[0].id);
        }
      } else {
        eff_from.push_back(up);
        if (u_it != orig_stage_idx.end()) {
          has_downstream_consumer.insert(up);
        }
      }
    }
    cs.resolved_from = std::move(eff_from);

    // Validate inputs & declare outputs BEFORE Configure, and resolve per-stage SlotIds.
    for (const auto& p : cs.desc.ports) {
      const std::string tag = ResolveEffectivePortTag(cs.cfg, cs.desc, p.port);
      if (!p.is_output) {
        const auto slot = schema.FindSlot(tag);
        if (slot == muon::edm::kInvalidSlotId) {
          if (p.required) {
            error_out = "Stage '" + cs.cfg.id + "' (" + cs.desc.type + ") required input column '" +
                        tag + "' (port '" + p.port + "') is missing from upstream schema";
            return false;
          }
        } else {
          if (!p.type_name.empty()) {
            const auto* spec = schema.Spec(slot);
            if (spec != nullptr && spec->type_name != p.type_name) {
              error_out = "Type mismatch on stage '" + cs.cfg.id + "' port '" + p.port + "': expects '" +
                          p.type_name + "', upstream provides '" + spec->type_name + "'";
              return false;
            }
          }
          if (std::find(cs.input_slots.begin(), cs.input_slots.end(), slot) ==
              cs.input_slots.end()) {
            cs.input_slots.push_back(slot);
          }
        }
      } else {
        const auto out_slot = schema.DeclareColumn(tag, p.type_name, cs.cfg.id, &error_out);
        if (out_slot == muon::edm::kInvalidSlotId) {
          return false;
        }
        if (!schema.ClaimWriter(tag, cs.cfg.id, &error_out)) {
          return false;
        }
        if (std::find(cs.output_slots.begin(), cs.output_slots.end(), out_slot) ==
            cs.output_slots.end()) {
          cs.output_slots.push_back(out_slot);
        }
      }
    }

    if (!cs.stage->Configure(cs.cfg, compiled->impl_->conditions, schema, error_out)) {
      error_out = "Configure failed on stage '" + cs.cfg.id + "': " + error_out;
      return false;
    }

    if (cs.metrics) {
      std::vector<std::pair<std::string, std::string>> col_defs;
      col_defs.reserve(cs.output_slots.size());
      for (const auto s : cs.output_slots) {
        if (const auto* spec = schema.Spec(s)) {
          col_defs.emplace_back(spec->tag, spec->type_name);
        }
      }
      cs.metrics->SetOutputColumns(std::move(col_defs));
    }

    compiled->impl_->stage_index[cs.cfg.id] = compiled->impl_->stages.size();
    compiled->impl_->execution_order.push_back(cs.cfg.id);
    compiled->impl_->stages.push_back(std::move(cs_ptr));
  }

  // Compute active leaf stages and validate/rewrite config outputs cleanly.
  for (const auto& cptr : compiled->impl_->stages) {
    if (has_downstream_consumer.count(cptr->cfg.id) == 0U) {
      compiled->impl_->active_output_stages.push_back(cptr->cfg.id);
    }
  }
  if (!cfg.outputs.empty()) {
    std::vector<OutputSpec> resolved_outputs;
    resolved_outputs.reserve(cfg.outputs.size());
    for (auto os : cfg.outputs) {
      if (os.from.empty()) {
        if (!opts.until_stage.empty()) {
          os.from = opts.until_stage;
        } else if (!compiled->impl_->active_output_stages.empty()) {
          os.from = compiled->impl_->active_output_stages.back();
        }
        resolved_outputs.push_back(std::move(os));
        continue;
      }
      const bool kept = (compiled->impl_->stage_index.count(os.from) > 0U) ||
                        (src_map.count(os.from) > 0U);
      if (kept) {
        resolved_outputs.push_back(std::move(os));
        continue;
      }
      // Single "default" output sliced via --until redirects to opts.until_stage;
      // explicit multi-output or non-default pruned references fail fast.
      if (!opts.until_stage.empty() && cfg.outputs.size() == 1U && os.id == "default") {
        os.from = opts.until_stage;
        resolved_outputs.push_back(std::move(os));
        continue;
      }
      error_out = "Output '" + os.id + "' references pruned stage '" + os.from + "'";
      return false;
    }
    compiled->impl_->config.outputs = std::move(resolved_outputs);
  } else if (!opts.until_stage.empty()) {
    OutputSpec def;
    def.id = "default";
    def.kind = "edm";
    def.from = opts.until_stage;
    compiled->impl_->config.outputs = {std::move(def)};
  }

  out = std::move(compiled);
  return true;
}

DepotStatsSnapshot CollectDepotStats(
    const std::vector<const muon::edm::FrameDepot*>& readout_depots,
    const std::vector<const muon::edm::FrameDepot*>& event_depots) noexcept {
  DepotStatsSnapshot dstats;
  for (const auto* d : readout_depots) {
    if (d != nullptr) {
      dstats.readout_capacity += d->capacity();
      dstats.readout_available += d->available();
      dstats.readout_active += d->active_leases();
      dstats.readout_acquired += d->total_acquired();
      dstats.readout_recycled += d->total_recycled();
    }
  }
  for (const auto* d : event_depots) {
    if (d != nullptr) {
      dstats.event_capacity += d->capacity();
      dstats.event_available += d->available();
      dstats.event_active += d->active_leases();
      dstats.event_acquired += d->total_acquired();
      dstats.event_recycled += d->total_recycled();
    }
  }
  return dstats;
}

}  // namespace muon::pipeline
