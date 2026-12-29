#include "muon/pipeline/pipeline_compiler.hh"

#include <tbb/flow_graph.h>
#include <tbb/task_arena.h>
#include <nlohmann/json.hpp>
#include <toml.hpp>

#include <dlfcn.h>
#include <unistd.h>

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

#include "muon/conditions/v3/builtin_types.hh"
#include "muon/conditions/v3/exposure.hh"
#include "muon/conditions/v3/provider.hh"
#include "muon/conditions/v3/registry.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/sha256.hh"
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
      return fs::absolute(candidate).lexically_normal().string();
    }
    fs::path cur(base_dir);
    for (int depth = 0; depth < 5 && cur.has_parent_path(); ++depth) {
      cur = cur.parent_path();
      const fs::path up = cur / p;
      if (fs::exists(up)) {
        return fs::absolute(up).lexically_normal().string();
      }
    }
  }
  if (fs::exists(p)) {
    return fs::absolute(p).lexically_normal().string();
  }
  if (!base_dir.empty()) {
    return (fs::absolute(fs::path(base_dir)) / p).lexically_normal().string();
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

std::string ExecutableDir() {
  char buf[4096]{};
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    return fs::path(buf).parent_path().lexically_normal().string();
  }
  return {};
}

std::string ResolveConditionsArtifactPath(const std::string& base_dir,
                                          const std::string& raw,
                                          bool is_package_dir) {
  if (raw.empty()) {
    return {};
  }
  // Leave inline JSON override text untouched.
  for (std::size_t i = 0U; i < raw.size(); ++i) {
    const char ch = raw[i];
    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
      continue;
    }
    if (ch == '{' || raw.compare(i, 7U, "inline:") == 0) {
      return raw;
    }
    break;
  }
  const fs::path p(raw);
  if (p.is_absolute()) {
    return raw;
  }

  auto matches = [&](const fs::path& cand) -> bool {
    std::error_code ec;
    if (is_package_dir) {
      return fs::is_directory(cand, ec) && fs::exists(cand / "condition_package.toml", ec);
    }
    return fs::exists(cand, ec);
  };

  if (!base_dir.empty()) {
    const fs::path bd(base_dir);
    for (const fs::path& cand : {bd / p, bd / "conditions" / p}) {
      if (matches(cand)) {
        return fs::absolute(cand).lexically_normal().string();
      }
    }
    if (is_package_dir) {
      fs::path cur = bd;
      for (int depth = 0; depth < 5 && cur.has_parent_path(); ++depth) {
        cur = cur.parent_path();
        for (const fs::path& cand :
             {cur / p, cur / "conditions" / p, cur / "configs" / "conditions" / p}) {
          if (matches(cand)) {
            return fs::absolute(cand).lexically_normal().string();
          }
        }
      }
    }
  }

  if (const char* env_cond = std::getenv("MUON_CORE_CONDITIONS_DIR");
      env_cond != nullptr && env_cond[0] != '\0') {
    const fs::path env_cand = fs::path(env_cond) / p;
    if (matches(env_cand)) {
      return fs::absolute(env_cand).lexically_normal().string();
    }
  }

  const std::string exe_dir = ExecutableDir();
  if (!exe_dir.empty()) {
    const fs::path prefix = fs::path(exe_dir).parent_path();
    const fs::path inst_cand = prefix / "share" / "muon_core" / "conditions" / p;
    if (matches(inst_cand)) {
      return fs::absolute(inst_cand).lexically_normal().string();
    }
  }

#ifdef MUON_CORE_CONDITIONS_SOURCE_DIR
  {
    const fs::path src_cand = fs::path(MUON_CORE_CONDITIONS_SOURCE_DIR) / p;
    if (matches(src_cand)) {
      return fs::absolute(src_cand).lexically_normal().string();
    }
  }
#endif

  if (base_dir.empty() && !is_package_dir && matches(p)) {
    return fs::absolute(p).lexically_normal().string();
  }
  if (!base_dir.empty()) {
    return (fs::absolute(fs::path(base_dir)) / p).lexically_normal().string();
  }
  return raw;
}

void ResolveBindingPaths(const std::string& base_dir,
                         muon::conditions::v3::ConditionsBindingConfig& binding) {
  if (binding.db_path.has_value() && !binding.db_path->empty()) {
    binding.db_path = muon::conditions::v3::ResolveConditionsDbFilePath(
        ResolveConditionsArtifactPath(base_dir, *binding.db_path, false), false);
  }
  if (binding.package_dir.has_value() && !binding.package_dir->empty()) {
    binding.package_dir = ResolveConditionsArtifactPath(base_dir, *binding.package_dir, true);
  }
  for (auto& ov : binding.candidate_overlay_paths) {
    ov = muon::conditions::v3::ResolveConditionsDbFilePath(
        ResolveConditionsArtifactPath(base_dir, ov, false), false);
  }
  for (auto& kv : binding.spec.sources) {
    const bool is_pkg = (kv.second.kind == "package");
    kv.second.path = ResolveConditionsArtifactPath(base_dir, kv.second.path, is_pkg);
    if (kv.second.kind == "db" && !kv.second.path.empty()) {
      kv.second.path =
          muon::conditions::v3::ResolveConditionsDbFilePath(kv.second.path, false);
    }
  }
  for (auto& kv : binding.spec.bindings) {
    if (!kv.second.file.empty()) {
      kv.second.file = ResolveConditionsArtifactPath(base_dir, kv.second.file, false);
    }
  }
  for (auto& kv : binding.spec.overrides) {
    kv.second = ResolveConditionsArtifactPath(base_dir, kv.second, false);
  }
  for (auto& cli : binding.cli_overrides) {
    const std::size_t eq = cli.find('=');
    if (eq != std::string::npos && eq + 1U < cli.size()) {
      const std::string key = cli.substr(0U, eq + 1U);
      std::string raw_val = cli.substr(eq + 1U);
      std::size_t pos = 0U;
      while (pos < raw_val.size() &&
             (raw_val[pos] == ' ' || raw_val[pos] == '\t' ||
              raw_val[pos] == '\n' || raw_val[pos] == '\r')) {
        ++pos;
      }
      const bool is_inline =
          pos < raw_val.size() &&
          (raw_val[pos] == '{' || raw_val.compare(pos, 7U, "inline:") == 0);
      const std::string val =
          is_inline ? raw_val : ResolveConditionsArtifactPath(base_dir, raw_val, false);
      cli = key + val;
    }
  }
}

bool HasConfiguredConditionsSource(const muon::conditions::v3::ConditionsBindingConfig& b) {
  return (b.db_path.has_value() && !b.db_path->empty()) ||
         (b.package_dir.has_value() && !b.package_dir->empty()) ||
         (b.mcap_bundle_zstd_bytes.has_value() && !b.mcap_bundle_zstd_bytes->empty()) ||
         !b.spec.sources.empty() || !b.spec.bindings.empty() || !b.spec.overrides.empty() ||
         !b.cli_overrides.empty() || !b.candidate_overlay_paths.empty();
}

void SyncTuningBundle(PipelineConfig& cfg) {
  cfg.conditions.tuning = cfg.tuning;
  if (cfg.conditions.binding.run_id.empty() && !cfg.conditions.run_id.empty()) {
    cfg.conditions.binding.run_id = cfg.conditions.run_id;
  } else if (!cfg.conditions.binding.run_id.empty()) {
    cfg.conditions.run_id = cfg.conditions.binding.run_id;
  }
}

struct SourceReaderRegistryHolder {
  std::mutex mu{};
  std::unordered_map<std::string, PipelineCompiler::SourceSchemaReader> readers{};
};

SourceReaderRegistryHolder& SourceSchemaReaders() {
  static SourceReaderRegistryHolder holder;
  return holder;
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
  std::unique_ptr<muon::conditions::v3::ConditionsProvider> provider{};
  std::shared_ptr<const muon::conditions::v3::ConditionsSlice> initial_slice{};
  muon::conditions::v3::ConditionsReceipt latest_receipt{};
  mutable std::mutex receipt_mu{};
  std::vector<muon::conditions::v3::ExposureEpochSummary> exposure_epochs{};
  std::string last_regime_key{};
  bool has_pre_iov_clamp{false};
  bool has_l1_stage{false};
  bool has_l2_stage{false};
  std::string algo_config_l1_sha{};
  std::string algo_config_l2_sha{};
  std::string upstream_provenance_json{};
  std::string provenance_json{};
  mutable std::mutex epoch_mu{};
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
  std::vector<const muon::edm::FrameDepot*> active_readout_depots{};
  std::vector<const muon::edm::FrameDepot*> active_event_depots{};
  DepotStatsSnapshot last_depot_stats{};

  std::uint32_t RegisterOrUpdateEpochLocked(
      const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& slice,
      std::int64_t t0_ns,
      std::int64_t t1_ns) {
    std::lock_guard<std::mutex> lk(epoch_mu);
    if (slice &&
        slice->pre_iov_clamp_status == muon::conditions::v3::PreIovClampStatus::kClampedForward) {
      has_pre_iov_clamp = true;
    }
    const std::string digest = slice ? slice->slice_digest_sha256 : std::string{};
    muon::conditions::v3::PlanarAcceptanceModel acc_model;
    muon::conditions::v3::AcceptanceSnapshot acc_snap;
    bool has_acc = false;
    if (slice) {
      std::string acc_err;
      has_acc = acc_model.ComputeAcceptance(*slice, acc_snap, acc_err);
    }
    std::ostringstream reg_ss;
    reg_ss << digest << '|';
    if (has_acc) {
      reg_ss << acc_snap.model_id;
      for (const auto& vs : acc_snap.view_states) {
        reg_ss << ':' << vs.chamber_id << '.' << vs.view_id << '=' << vs.active_channels << '/'
               << vs.total_channels << '@' << vs.view_efficiency << '*' << vs.relative_gain_scale;
      }
    }
    const std::string regime = reg_ss.str();
    const bool start_new = exposure_epochs.empty() ||
                           digest != exposure_epochs.back().slice_digest_sha256 ||
                           regime != last_regime_key;
    if (start_new) {
      muon::conditions::v3::ExposureEpochSummary ep{};
      ep.epoch_idx = static_cast<std::uint32_t>(exposure_epochs.size());
      ep.valid_from_utc_ns = std::max<std::int64_t>(0, t0_ns);
      ep.valid_to_utc_ns = std::max<std::int64_t>(ep.valid_from_utc_ns, t1_ns);
      ep.valid_live_seconds =
          (ep.valid_to_utc_ns > ep.valid_from_utc_ns)
              ? static_cast<double>(ep.valid_to_utc_ns - ep.valid_from_utc_ns) * 1e-9
              : 0.0;
      ep.slice_digest_sha256 = digest;
      if (slice) {
        if (const auto fc = slice->GetDerived<muon::conditions::v3::StationFrameChain>()) {
          ep.T_level_from_det = fc->T_level_from_det;
          ep.T_site_from_det = fc->T_site_from_det;
        }
        if (has_acc) {
          ep.acceptance_model = std::string(acc_model.ModelId());
          ep.acceptance_state = std::move(acc_snap);
        } else {
          ep.acceptance_model = "planar.acceptance.v1";
        }
      } else {
        ep.acceptance_model = "planar.acceptance.v1";
      }
      exposure_epochs.push_back(std::move(ep));
      last_regime_key = regime;
    } else {
      auto& cur = exposure_epochs.back();
      if (t0_ns > 0 && (cur.valid_from_utc_ns == 0 || t0_ns < cur.valid_from_utc_ns)) {
        cur.valid_from_utc_ns = t0_ns;
      }
      if (t1_ns > cur.valid_to_utc_ns) {
        cur.valid_to_utc_ns = t1_ns;
      }
      if (cur.valid_to_utc_ns > cur.valid_from_utc_ns && cur.valid_from_utc_ns > 0) {
        cur.valid_live_seconds =
            static_cast<double>(cur.valid_to_utc_ns - cur.valid_from_utc_ns) * 1e-9;
      }
    }
    return exposure_epochs.back().epoch_idx;
  }

  void UpdateEpochBoundsLocked(std::uint32_t idx, std::int64_t t0_ns, std::int64_t t1_ns) {
    std::lock_guard<std::mutex> lk(epoch_mu);
    if (idx >= exposure_epochs.size()) {
      return;
    }
    auto& cur = exposure_epochs[idx];
    if (t0_ns > 0 && (cur.valid_from_utc_ns == 0 || t0_ns < cur.valid_from_utc_ns)) {
      cur.valid_from_utc_ns = t0_ns;
    }
    if (t1_ns > cur.valid_to_utc_ns) {
      cur.valid_to_utc_ns = t1_ns;
    }
    if (cur.valid_to_utc_ns > cur.valid_from_utc_ns && cur.valid_from_utc_ns > 0) {
      cur.valid_live_seconds =
          static_cast<double>(cur.valid_to_utc_ns - cur.valid_from_utc_ns) * 1e-9;
    }
  }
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

const muon::conditions::v3::ConditionsProvider* CompiledPipeline::conditions_provider()
    const noexcept {
  return impl_->provider.get();
}

muon::conditions::v3::ConditionsProvider* CompiledPipeline::conditions_provider() noexcept {
  return impl_->provider.get();
}

const muon::conditions::v3::ConditionsReceipt& CompiledPipeline::conditions_receipt()
    const noexcept {
  return impl_->latest_receipt;
}

std::shared_ptr<const muon::conditions::v3::ConditionsSlice>
CompiledPipeline::initial_conditions_slice() const noexcept {
  return impl_->initial_slice;
}

const std::string& CompiledPipeline::provenance_json() const noexcept {
  return impl_->provenance_json;
}

const std::vector<muon::conditions::v3::ExposureEpochSummary>& CompiledPipeline::exposure_epochs()
    const noexcept {
  return impl_->exposure_epochs;
}

bool CompiledPipeline::AttachSource(std::string_view source_id,
                                    std::shared_ptr<IDataSource> source,
                                    std::string& error_out) {
  if (!source) {
    error_out = "Null IDataSource for '" + std::string(source_id) + "'";
    return false;
  }
  const auto bundle = source->EmbeddedConditionsBundleZstd();
  if (bundle.has_value() && !bundle->empty() &&
      (!impl_->conditions.binding.db_path.has_value() ||
       impl_->conditions.binding.db_path->empty()) &&
      (!impl_->conditions.binding.package_dir.has_value() ||
       impl_->conditions.binding.package_dir->empty()) &&
      (!impl_->conditions.binding.mcap_bundle_zstd_bytes.has_value() ||
       impl_->conditions.binding.mcap_bundle_zstd_bytes->empty())) {
    impl_->conditions.binding.mcap_bundle_zstd_bytes = *bundle;
    impl_->conditions.binding.spec.sources.erase("base");
    std::unique_ptr<muon::conditions::v3::ConditionsProvider> mcap_prov;
    if (!muon::conditions::v3::ConditionsProvider::Open(
            impl_->conditions.binding, mcap_prov, error_out)) {
      error_out = "Failed hydrating embedded MCAP conditions bundle: " + error_out;
      return false;
    }
    impl_->provider = std::move(mcap_prov);
    std::shared_ptr<const muon::conditions::v3::ConditionsSlice> init_slice;
    std::string probe_err;
    const std::int64_t init_ts = source->InitialTimestampUtcNs().value_or(0);
    if (impl_->provider->AcquireSlice(
            init_ts, init_slice, probe_err, impl_->conditions.tuning.pre_iov_grace_s)) {
      impl_->initial_slice = init_slice;
      impl_->conditions.initial_slice = init_slice;
      if (init_slice) {
        impl_->latest_receipt = init_slice->receipt;
      }
    }
  } else if (impl_->provider != nullptr &&
             (HasConfiguredConditionsSource(impl_->conditions.binding) ||
              impl_->conditions.binding.spec.defaults.missing_policy ==
                  muon::conditions::v3::MissingPolicy::kAllowSyntheticDefaults) &&
             (!impl_->initial_slice || impl_->latest_receipt.query_utc_ns == 0)) {
    const auto init_ts_opt = source->InitialTimestampUtcNs();
    if (init_ts_opt.has_value() && *init_ts_opt > 0) {
      std::shared_ptr<const muon::conditions::v3::ConditionsSlice> init_slice;
      std::string probe_err;
      if (impl_->provider->AcquireSlice(
              *init_ts_opt, init_slice, probe_err, impl_->conditions.tuning.pre_iov_grace_s) &&
          init_slice) {
        impl_->initial_slice = init_slice;
        impl_->conditions.initial_slice = init_slice;
        impl_->latest_receipt = init_slice->receipt;
      }
    }
  }
  if (impl_->upstream_provenance_json.empty()) {
    const std::string sp = source->SourceProvenanceJson();
    if (!sp.empty()) {
      impl_->upstream_provenance_json = sp;
    }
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
          g, tbb::flow::serial, [p](const muon::edm::FrameLease& f) {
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
        while (buffers_[p].size() > 4U && buffers_[p].front().ts_ns < cutoff) {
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

bool IsL1PreprocessStageType(std::string_view stype) noexcept {
  return stype == "Fx3PacketFramer" || stype == "Adas1128Decoder" ||
         stype == "PedestalSubtractor" || stype == "CommonModeFilter" ||
         stype == "GasGainNormalizer" || stype == "ZeroSuppressor" ||
         stype == "DirectChannelMapper" || stype == "MuxStripResolver" ||
         stype == "WaveformPeakExtractor";
}

std::string ComputeLayerAlgoConfigSha256(const PipelineConfig& cfg,
                                        const std::vector<bool>& keep_mask,
                                        bool is_l1) {
  nlohmann::json j = nlohmann::json::object();
  j["layer"] = is_l1 ? "L1_preprocess" : "L2_recon";
  j["tuning"] = {
      {"signal_polarity", static_cast<int>(cfg.tuning.signal_polarity)},
      {"seed_sn", cfg.tuning.seed_sn},
      {"neighbor_sn", cfg.tuning.neighbor_sn},
      {"min_signal_adc", cfg.tuning.min_signal_adc},
      {"max_track_rmse_mm", cfg.tuning.max_track_rmse_mm},
      {"scorer_mode", cfg.tuning.scorer_mode},
      {"scorer_threshold", cfg.tuning.scorer_threshold},
  };
  nlohmann::json stages_arr = nlohmann::json::array();
  for (std::size_t i = 0U; i < cfg.stages.size(); ++i) {
    if (i < keep_mask.size() && !keep_mask[i]) {
      continue;
    }
    const bool st_is_l1 = IsL1PreprocessStageType(cfg.stages[i].type);
    if (st_is_l1 != is_l1) {
      continue;
    }
    nlohmann::json sj = nlohmann::json::object();
    sj["id"] = cfg.stages[i].id;
    sj["type"] = cfg.stages[i].type;
    std::map<std::string, std::string> sorted_params;
    for (const auto& [k, v] : cfg.stages[i].params.raw()) {
      sorted_params[k] = v;
    }
    sj["params"] = sorted_params;
    stages_arr.push_back(std::move(sj));
  }
  j["stages"] = std::move(stages_arr);
  return muon::edm::ComputeSha256Hex(j.dump());
}

nlohmann::json ReceiptToProvenanceJson(const muon::conditions::v3::ConditionsReceipt& rec) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& e : rec.entries) {
    std::string tier = "P1";
    if (e.authority_status == muon::conditions::v3::AuthorityStatus::kCandidateOverlay) {
      tier = "P2";
    } else if (e.authority_status == muon::conditions::v3::AuthorityStatus::kEphemeralOverride) {
      tier = "P3";
    }
    nlohmann::json item = {
        {"condition_type", e.condition_type},
        {"tier", tier},
        {"authority_status", muon::conditions::v3::ToString(e.authority_status)},
        {"eval_mode", muon::conditions::v3::ToString(e.eval_mode)},
        {"window_count", e.window_count},
        {"payload_sha256s", e.payload_sha256s},
    };
    if (!e.source_alias.empty()) {
      item["source_alias"] = e.source_alias;
    }
    if (!e.condition_set_or_timeline.empty()) {
      if (e.condition_set_or_timeline == muon::conditions::v3::kConditionSetLiveOnline ||
          e.condition_set_or_timeline == muon::conditions::v3::kConditionSetLatestReconciled) {
        item["condition_set"] = e.condition_set_or_timeline;
      } else {
        item["timeline"] = e.condition_set_or_timeline;
      }
    }
    if (e.overridden_store_window.has_value() &&
        e.overridden_store_window->payload_sha256.size() == 64U) {
      item["overridden_store_window_sha256"] = e.overridden_store_window->payload_sha256;
    }
    arr.push_back(std::move(item));
  }
  return arr;
}

bool IsReceiptReproducible(const muon::conditions::v3::ConditionsReceipt& rec,
                           bool has_pre_iov_clamp) noexcept {
  if (has_pre_iov_clamp || rec.entries.empty()) {
    return false;
  }
  for (const auto& e : rec.entries) {
    if (e.authority_status != muon::conditions::v3::AuthorityStatus::kAuthoritativeStore) {
      return false;
    }
  }
  return true;
}

nlohmann::json BuildProcessingLayerJson(const muon::conditions::v3::ConditionsReceipt& rec,
                                        bool has_pre_iov_clamp,
                                        const std::string& algo_sha) {
  return nlohmann::json{
      {"receipts", ReceiptToProvenanceJson(rec)},
      {"pre_iov_clamp_status", has_pre_iov_clamp ? "CLAMPED_FORWARD" : "NONE"},
      {"reproducible_grade", IsReceiptReproducible(rec, has_pre_iov_clamp)},
      {"algo_config_sha256",
       algo_sha.size() == 64U ? algo_sha : muon::edm::ComputeSha256Hex("default")},
  };
}

bool CheckEdmFromProvenanceContinuity(const std::string& upstream_prov_json,
                                      const muon::conditions::v3::ConditionsReceipt& cur_rec,
                                      std::string& error_out) {
  if (upstream_prov_json.empty()) {
    return true;
  }
  try {
    const auto up = nlohmann::json::parse(upstream_prov_json);
    if (!up.contains("layers") || !up["layers"].is_object()) {
      return true;
    }
    const auto& layers = up["layers"];
    std::vector<const nlohmann::json*> up_layers;
    if (layers.contains("L1_preprocess") && layers["L1_preprocess"].is_object()) {
      up_layers.push_back(&layers["L1_preprocess"]);
    }
    if (layers.contains("L2_recon") && layers["L2_recon"].is_object()) {
      up_layers.push_back(&layers["L2_recon"]);
    }
    if (up_layers.empty()) {
      return true;
    }
    std::map<std::string, const muon::conditions::v3::ConditionResolutionEntry*> cur_by_type;
    for (const auto& ce : cur_rec.entries) {
      cur_by_type[ce.condition_type] = &ce;
    }
    for (const nlohmann::json* up_layer : up_layers) {
      if (!up_layer->contains("receipts") || !(*up_layer)["receipts"].is_array()) {
        continue;
      }
      for (const auto& ur : (*up_layer)["receipts"]) {
        if (!ur.is_object() || !ur.contains("condition_type")) {
          continue;
        }
        const std::string ctype = ur["condition_type"].get<std::string>();
        const auto it = cur_by_type.find(ctype);
        if (it == cur_by_type.end()) {
          error_out = "--from provenance continuity mismatch: upstream .edm used condition_type '" +
                      ctype + "' which is missing from active conditions";
          return false;
        }
        const auto* ce = it->second;
        if (ur.contains("authority_status") &&
            ur["authority_status"].get<std::string>() !=
                muon::conditions::v3::ToString(ce->authority_status)) {
          error_out = "--from provenance continuity mismatch on '" + ctype +
                      "': authority_status differs (" +
                      ur["authority_status"].get<std::string>() + " vs " +
                      muon::conditions::v3::ToString(ce->authority_status) + ")";
          return false;
        }
        if (ur.contains("payload_sha256s") && ur["payload_sha256s"].is_array()) {
          const auto up_shas = ur["payload_sha256s"].get<std::vector<std::string>>();
          if (up_shas != ce->payload_sha256s) {
            error_out = "--from provenance continuity mismatch on '" + ctype +
                        "': payload_sha256s differ between upstream .edm and current conditions";
            return false;
          }
        }
      }
    }
    return true;
  } catch (const std::exception& ex) {
    error_out = std::string("--from failed parsing upstream provenance JSON: ") + ex.what();
    return false;
  }
}

std::string FileSha256HexSafe(const std::string& path) {
  if (path.empty()) {
    return {};
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  return muon::edm::ComputeSha256Hex(data);
}

std::string BuildPipelineProvenanceV1Json(
    const PipelineConfig& cfg,
    const std::unordered_map<std::string, std::shared_ptr<IDataSource>>& sources,
    const muon::conditions::v3::ConditionsReceipt& receipt,
    bool has_pre_iov_clamp,
    bool has_l1_stage,
    bool has_l2_stage,
    const std::string& l1_sha,
    const std::string& l2_sha,
    const std::string& upstream_prov_json,
    const std::vector<muon::conditions::v3::ExposureEpochSummary>& epochs) {
  nlohmann::json root = {
      {"schema", muon::conditions::v3::kProvenanceSchemaV1},
      {"layers", nlohmann::json::object()},
  };
  nlohmann::json up_doc;
  bool has_up = false;
  if (!upstream_prov_json.empty()) {
    try {
      up_doc = nlohmann::json::parse(upstream_prov_json);
      has_up = up_doc.is_object();
    } catch (...) {
      has_up = false;
    }
  }

  // L0_acquisition
  if (has_up && up_doc.contains("layers") && up_doc["layers"].contains("L0_acquisition")) {
    nlohmann::json l0 = up_doc["layers"]["L0_acquisition"];
    if (l0.is_object()) {
      if (!l0.contains("segment_files") || !l0["segment_files"].is_array()) {
        l0["segment_files"] = nlohmann::json::array();
      }
      auto& segs = l0["segment_files"];
      auto has_seg_path = [&](const std::string& p) {
        for (const auto& item : segs) {
          if (item.is_string() && item.get<std::string>() == p) return true;
          if (item.is_object() && item.value("path", std::string{}) == p) return true;
        }
        return false;
      };
      // Append newly attached secondary sources (`cfg.sources[1..N]`) during `--from` resume.
      for (std::size_t si = 1U; si < cfg.sources.size(); ++si) {
        const auto& s = cfg.sources[si];
        std::string spath = s.path;
        if (spath.empty()) {
          const auto sit = sources.find(s.id);
          if (sit != sources.end() && sit->second) {
            spath = sit->second->SourcePath();
          }
        }
        if (!spath.empty() && !has_seg_path(spath)) {
          const std::string sha = FileSha256HexSafe(spath);
          if (sha.size() == 64U) {
            segs.push_back(nlohmann::json{{"path", spath}, {"sha256", sha}});
          } else {
            segs.push_back(spath);
          }
        }
      }
    }
    root["layers"]["L0_acquisition"] = std::move(l0);
  } else {
    std::string run_id = cfg.conditions.run_id;
    if (run_id.empty()) {
      run_id = cfg.name.empty() ? "offline-run" : cfg.name;
    }
    nlohmann::json segs = nlohmann::json::array();
    for (const auto& s : cfg.sources) {
      std::string spath = s.path;
      if (spath.empty()) {
        const auto sit = sources.find(s.id);
        if (sit != sources.end() && sit->second) {
          spath = sit->second->SourcePath();
        }
      }
      if (!spath.empty()) {
        const std::string sha = FileSha256HexSafe(spath);
        if (sha.size() == 64U) {
          segs.push_back(nlohmann::json{{"path", spath}, {"sha256", sha}});
        } else {
          segs.push_back(spath);
        }
      }
    }
    root["layers"]["L0_acquisition"] = nlohmann::json{
        {"run_id", run_id},
        {"segment_files", std::move(segs)},
    };
  }

  // L1_preprocess
  if (has_up && !has_l1_stage && up_doc.contains("layers") &&
      up_doc["layers"].contains("L1_preprocess")) {
    root["layers"]["L1_preprocess"] = up_doc["layers"]["L1_preprocess"];
  } else if (has_l1_stage || !has_l2_stage) {
    root["layers"]["L1_preprocess"] = BuildProcessingLayerJson(receipt, has_pre_iov_clamp, l1_sha);
  }

  // L2_recon
  if (has_l2_stage) {
    root["layers"]["L2_recon"] = BuildProcessingLayerJson(receipt, has_pre_iov_clamp, l2_sha);
  }

  // exposure_epochs
  nlohmann::json ep_arr = nlohmann::json::array();
  for (const auto& ep : epochs) {
    nlohmann::json views_arr = nlohmann::json::array();
    for (const auto& vs : ep.acceptance_state.view_states) {
      views_arr.push_back(nlohmann::json{
          {"chamber_id", vs.chamber_id},
          {"view_id", vs.view_id},
          {"view_efficiency", vs.view_efficiency},
          {"relative_gain_scale", vs.relative_gain_scale},
          {"total_channels", vs.total_channels},
          {"active_channels", vs.active_channels},
          {"active_channel_mask", vs.active_channel_mask},
      });
    }
    nlohmann::json acc_state = {
        {"model_id", ep.acceptance_state.model_id.empty() ? ep.acceptance_model
                                                          : ep.acceptance_state.model_id},
        {"view_states", std::move(views_arr)},
    };
    const std::string digest = (ep.slice_digest_sha256.size() == 64U)
                                   ? ep.slice_digest_sha256
                                   : muon::edm::ComputeSha256Hex(ep.slice_digest_sha256);
    ep_arr.push_back(nlohmann::json{
        {"epoch_idx", ep.epoch_idx},
        {"valid_from_utc_ns", std::max<std::int64_t>(0, ep.valid_from_utc_ns)},
        {"valid_to_utc_ns", std::max<std::int64_t>(0, ep.valid_to_utc_ns)},
        {"valid_live_seconds", std::max(0.0, ep.valid_live_seconds)},
        {"daq_deadtime_seconds", std::max(0.0, ep.daq_deadtime_seconds)},
        {"slice_digest_sha256", digest},
        {"T_level_from_det",
         {{"q_xyzw", ep.T_level_from_det.q_xyzw}, {"t_m", ep.T_level_from_det.t_m}}},
        {"T_site_from_det",
         {{"q_xyzw", ep.T_site_from_det.q_xyzw}, {"t_m", ep.T_site_from_det.t_m}}},
        {"acceptance_model",
         ep.acceptance_model.empty() ? "planar.acceptance.v1" : ep.acceptance_model},
        {"acceptance_state", std::move(acc_state)},
    });
  }
  root["exposure_epochs"] = std::move(ep_arr);
  return root.dump(2);
}

}  // namespace

void MergeConditionsReceipt(muon::conditions::v3::ConditionsReceipt& dst,
                            const muon::conditions::v3::ConditionsReceipt& src) {
  auto auth_rank = [](muon::conditions::v3::AuthorityStatus s) noexcept -> int {
    switch (s) {
      case muon::conditions::v3::AuthorityStatus::kAuthoritativeStore:
        return 0;
      case muon::conditions::v3::AuthorityStatus::kCandidateOverlay:
        return 1;
      case muon::conditions::v3::AuthorityStatus::kSyntheticUninitialized:
        return 2;
      case muon::conditions::v3::AuthorityStatus::kEphemeralOverride:
        return 3;
    }
    return 0;
  };

  if (dst.entries.empty() && dst.warnings.empty()) {
    dst = src;
    return;
  }
  if (dst.query_utc_ns == 0 && src.query_utc_ns != 0) {
    dst.query_utc_ns = src.query_utc_ns;
  }
  if (src.pre_iov_clamp_status == muon::conditions::v3::PreIovClampStatus::kClampedForward) {
    dst.pre_iov_clamp_status = muon::conditions::v3::PreIovClampStatus::kClampedForward;
  }
  if (!src.reproducible_grade) {
    dst.reproducible_grade = false;
  }
  for (const auto& w : src.warnings) {
    if (std::find(dst.warnings.begin(), dst.warnings.end(), w) == dst.warnings.end()) {
      dst.warnings.push_back(w);
    }
  }
  for (const auto& se : src.entries) {
    auto it = std::find_if(dst.entries.begin(), dst.entries.end(), [&](const auto& de) {
      return de.condition_type == se.condition_type;
    });
    if (it == dst.entries.end()) {
      dst.entries.push_back(se);
      continue;
    }
    auto& de = *it;
    for (const auto& sha : se.payload_sha256s) {
      if (!sha.empty() &&
          std::find(de.payload_sha256s.begin(), de.payload_sha256s.end(), sha) ==
              de.payload_sha256s.end()) {
        de.payload_sha256s.push_back(sha);
      }
    }
    de.window_count = std::max(
        std::max(de.window_count, se.window_count), de.payload_sha256s.size());
    if (auth_rank(se.authority_status) > auth_rank(de.authority_status)) {
      de.authority_status = se.authority_status;
      de.source_kind = se.source_kind;
      de.source_target = se.source_target;
      de.source_alias = se.source_alias;
      de.condition_set_or_timeline = se.condition_set_or_timeline;
      if (se.overridden_store_window.has_value()) {
        de.overridden_store_window = se.overridden_store_window;
      }
    } else if (!de.overridden_store_window.has_value() && se.overridden_store_window.has_value()) {
      de.overridden_store_window = se.overridden_store_window;
    }
  }
}

std::string BuildReprojectedEdmProvenanceV1Json(
    std::string_view upstream_provenance_json,
    const std::string& input_edm_path,
    const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& first_slice,
    const std::vector<ReprojectedExportEpoch>& export_epochs,
    bool has_pre_iov_clamp,
    bool use_cli_rot_override,
    const std::array<double, 3>& cli_rot_deg,
    bool preserve_upstream_conditions) {
  nlohmann::json root = nlohmann::json::object();
  if (!upstream_provenance_json.empty()) {
    const auto parsed = nlohmann::json::parse(upstream_provenance_json, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
      if (parsed.contains("layers") && parsed["layers"].is_object()) {
        root["layers"] = parsed["layers"];
      }
      if (parsed.contains("exposure_epochs") && parsed["exposure_epochs"].is_array()) {
        root["exposure_epochs"] = parsed["exposure_epochs"];
      }
    }
  }
  root["schema"] = muon::conditions::v3::kProvenanceSchemaV1;
  if (!root.contains("layers") || !root["layers"].is_object()) {
    root["layers"] = nlohmann::json::object();
  }
  if (!root["layers"].contains("L0_acquisition") ||
      !root["layers"]["L0_acquisition"].is_object()) {
    nlohmann::json segs = nlohmann::json::array();
    if (!input_edm_path.empty()) {
      const std::string sha = FileSha256HexSafe(input_edm_path);
      if (sha.size() == 64U) {
        segs.push_back(nlohmann::json{{"path", input_edm_path}, {"sha256", sha}});
      } else {
        segs.push_back(input_edm_path);
      }
    }
    root["layers"]["L0_acquisition"] = nlohmann::json{
        {"run_id", "edm-export"},
        {"segment_files", std::move(segs)},
    };
  }

  std::string l2_sha;
  if (root["layers"].contains("L2_recon") && root["layers"]["L2_recon"].is_object()) {
    const std::string existing =
        root["layers"]["L2_recon"].value("algo_config_sha256", std::string{});
    if (existing.size() == 64U) {
      l2_sha = existing;
    }
  }
  if (l2_sha.size() != 64U) {
    l2_sha = muon::edm::ComputeSha256Hex("site_transform");
  }

  muon::conditions::v3::ConditionsReceipt merged_rec{};
  bool clamped = has_pre_iov_clamp;
  if (first_slice) {
    MergeConditionsReceipt(merged_rec, first_slice->receipt);
    if (first_slice->pre_iov_clamp_status ==
        muon::conditions::v3::PreIovClampStatus::kClampedForward) {
      clamped = true;
    }
  }
  for (const auto& ep : export_epochs) {
    if (ep.slice) {
      MergeConditionsReceipt(merged_rec, ep.slice->receipt);
      if (ep.slice->pre_iov_clamp_status ==
          muon::conditions::v3::PreIovClampStatus::kClampedForward) {
        clamped = true;
      }
    }
  }

  if (preserve_upstream_conditions && root["layers"].contains("L2_recon") &&
      root["layers"]["L2_recon"].is_object() &&
      root["layers"]["L2_recon"].contains("receipts") &&
      root["layers"]["L2_recon"]["receipts"].is_array()) {
    nlohmann::json merged_receipts = root["layers"]["L2_recon"]["receipts"];
    const nlohmann::json exp_receipts = ReceiptToProvenanceJson(merged_rec);
    for (const auto& er : exp_receipts) {
      const std::string ctype = er.value("condition_type", std::string{});
      const std::string auth = er.value("authority_status", std::string{});
      auto found_it = std::find_if(
          merged_receipts.begin(), merged_receipts.end(),
          [&](const nlohmann::json& item) { return item.value("condition_type", "") == ctype; });
      if (found_it != merged_receipts.end()) {
        if (auth != "SYNTHETIC_UNINITIALIZED") {
          *found_it = er;
        }
      } else if (auth != "SYNTHETIC_UNINITIALIZED") {
        merged_receipts.push_back(er);
      }
    }
    bool repro = !clamped && !merged_receipts.empty();
    for (const auto& item : merged_receipts) {
      if (item.value("authority_status", "") != "AUTHORITATIVE_STORE") {
        repro = false;
        break;
      }
    }
    root["layers"]["L2_recon"] = nlohmann::json{
        {"receipts", std::move(merged_receipts)},
        {"pre_iov_clamp_status", clamped ? "CLAMPED_FORWARD" : "NONE"},
        {"reproducible_grade", repro},
        {"algo_config_sha256", l2_sha},
    };
  } else {
    root["layers"]["L2_recon"] = BuildProcessingLayerJson(merged_rec, clamped, l2_sha);
  }

  auto cli_rot_quat = [&]() -> std::array<double, 4> {
    constexpr double kPi = 3.14159265358979323846;
    const double r = cli_rot_deg[0] * (kPi / 180.0) * 0.5;
    const double p = cli_rot_deg[1] * (kPi / 180.0) * 0.5;
    const double y = cli_rot_deg[2] * (kPi / 180.0) * 0.5;
    const double cr = std::cos(r), sr = std::sin(r);
    const double cp = std::cos(p), sp = std::sin(p);
    const double cy = std::cos(y), sy = std::sin(y);
    return {{
        sr * cp * cy - cr * sp * sy,
        cr * sp * cy + sr * cp * sy,
        cr * cp * sy - sr * sp * cy,
        cr * cp * cy + sr * sp * sy,
    }};
  };

  auto fill_epoch_from_slice =
      [&](nlohmann::json& ep_j,
          std::uint32_t idx,
          const ReprojectedExportEpoch* exp_ep,
          const std::shared_ptr<const muon::conditions::v3::ConditionsSlice>& s,
          bool is_new) {
        muon::conditions::v3::Transform3d t_level{};
        muon::conditions::v3::Transform3d t_site{};
        std::string digest = s ? s->slice_digest_sha256 : std::string{};
        if (digest.size() != 64U) {
          digest = muon::edm::ComputeSha256Hex(digest);
        }
        const std::string prev_digest = ep_j.value("slice_digest_sha256", std::string{});
        if (preserve_upstream_conditions && prev_digest.size() == 64U && digest == prev_digest) {
          digest = muon::edm::ComputeSha256Hex(prev_digest + "|" + digest);
        }
        const std::shared_ptr<const muon::conditions::v3::StationFrameChain> fc =
            s ? s->GetDerived<muon::conditions::v3::StationFrameChain>() : nullptr;
        if (fc) {
          t_level = fc->T_level_from_det;
          t_site = fc->T_site_from_det;
          if (use_cli_rot_override && !fc->has_extrinsics) {
            t_site.q_xyzw = cli_rot_quat();
            t_site.t_m = {{0.0, 0.0, 0.0}};
          }
        } else if (use_cli_rot_override) {
          t_site.q_xyzw = cli_rot_quat();
          t_site.t_m = {{0.0, 0.0, 0.0}};
        }

        if (is_new) {
          const std::int64_t t0 =
              exp_ep ? std::max<std::int64_t>(0, exp_ep->min_ts_ns) : 0;
          const std::int64_t t1 =
              exp_ep ? std::max<std::int64_t>(t0, exp_ep->max_ts_ns) : t0;
          const double live_s =
              (t1 > t0) ? static_cast<double>(t1 - t0) * 1e-9 : 0.0;
          ep_j["epoch_idx"] = idx;
          ep_j["valid_from_utc_ns"] = t0;
          ep_j["valid_to_utc_ns"] = t1;
          ep_j["valid_live_seconds"] = live_s;
          ep_j["daq_deadtime_seconds"] = 0.0;
        }
        ep_j["slice_digest_sha256"] = digest;
        if (!preserve_upstream_conditions || !ep_j.contains("T_level_from_det")) {
          ep_j["T_level_from_det"] = {{"q_xyzw", t_level.q_xyzw}, {"t_m", t_level.t_m}};
        }
        if (use_cli_rot_override || (fc && fc->has_extrinsics) ||
            !preserve_upstream_conditions || !ep_j.contains("T_site_from_det")) {
          ep_j["T_site_from_det"] = {{"q_xyzw", t_site.q_xyzw}, {"t_m", t_site.t_m}};
        }

        if (!preserve_upstream_conditions || !ep_j.contains("acceptance_model") ||
            !ep_j.contains("acceptance_state")) {
          muon::conditions::v3::PlanarAcceptanceModel acc_model;
          muon::conditions::v3::AcceptanceSnapshot acc_snap;
          std::string acc_err;
          if (s && acc_model.ComputeAcceptance(*s, acc_snap, acc_err)) {
            nlohmann::json views_arr = nlohmann::json::array();
            for (const auto& vs : acc_snap.view_states) {
              views_arr.push_back(nlohmann::json{
                  {"chamber_id", vs.chamber_id},
                  {"view_id", vs.view_id},
                  {"view_efficiency", vs.view_efficiency},
                  {"relative_gain_scale", vs.relative_gain_scale},
                  {"total_channels", vs.total_channels},
                  {"active_channels", vs.active_channels},
                  {"active_channel_mask", vs.active_channel_mask},
              });
            }
            const std::string model_str =
                acc_snap.model_id.empty() ? std::string(acc_model.ModelId()) : acc_snap.model_id;
            ep_j["acceptance_model"] = model_str;
            ep_j["acceptance_state"] = nlohmann::json{
                {"model_id", model_str},
                {"view_states", std::move(views_arr)},
            };
          } else if (is_new || !ep_j.contains("acceptance_model")) {
            ep_j["acceptance_model"] = "planar.acceptance.v1";
            ep_j["acceptance_state"] = nlohmann::json{
                {"model_id", "planar.acceptance.v1"},
                {"view_states", nlohmann::json::array()},
            };
          }
        }
      };

  const bool has_up_eps =
      root.contains("exposure_epochs") && root["exposure_epochs"].is_array() &&
      !root["exposure_epochs"].empty();
  bool one_to_one = has_up_eps && (root["exposure_epochs"].size() == export_epochs.size());
  if (one_to_one) {
    for (std::size_t idx = 0U; idx < export_epochs.size(); ++idx) {
      if (export_epochs[idx].upstream_epoch_idx != idx) {
        one_to_one = false;
        break;
      }
    }
  }

  if (one_to_one) {
    for (std::size_t idx = 0U; idx < root["exposure_epochs"].size(); ++idx) {
      auto& ep_j = root["exposure_epochs"][idx];
      if (!ep_j.is_object()) continue;
      const auto s = export_epochs[idx].slice ? export_epochs[idx].slice : first_slice;
      fill_epoch_from_slice(ep_j, static_cast<std::uint32_t>(idx), &export_epochs[idx], s, false);
    }
  } else if (!export_epochs.empty() || first_slice) {
    const nlohmann::json up_eps =
        has_up_eps ? root["exposure_epochs"] : nlohmann::json::array();
    nlohmann::json ep_arr = nlohmann::json::array();
    if (!export_epochs.empty()) {
      for (std::size_t idx = 0U; idx < export_epochs.size(); ++idx) {
        nlohmann::json ep_j = nlohmann::json::object();
        const std::uint32_t up_i = export_epochs[idx].upstream_epoch_idx;
        if (up_i < up_eps.size() && up_eps[up_i].is_object()) {
          ep_j = up_eps[up_i];
        }
        const auto s = export_epochs[idx].slice ? export_epochs[idx].slice : first_slice;
        fill_epoch_from_slice(ep_j, static_cast<std::uint32_t>(idx), &export_epochs[idx], s, true);
        ep_arr.push_back(std::move(ep_j));
      }
    } else {
      nlohmann::json ep_j =
          (has_up_eps && up_eps[0].is_object()) ? up_eps[0] : nlohmann::json::object();
      fill_epoch_from_slice(ep_j, 0U, nullptr, first_slice, !has_up_eps);
      ep_arr.push_back(std::move(ep_j));
    }
    root["exposure_epochs"] = std::move(ep_arr);
  }
  return root.dump(2);
}

std::size_t MergePipelineProvenanceV1Json(std::string& accum_provenance_json,
                                          std::string_view next_provenance_json) {
  if (next_provenance_json.empty()) {
    return 0U;
  }
  const auto next = nlohmann::json::parse(next_provenance_json, nullptr, false);
  if (next.is_discarded() || !next.is_object()) {
    return 0U;
  }
  const std::size_t next_ep_count =
      (next.contains("exposure_epochs") && next["exposure_epochs"].is_array())
          ? next["exposure_epochs"].size()
          : 0U;

  if (accum_provenance_json.empty()) {
    nlohmann::json init = nlohmann::json::object();
    init["schema"] = muon::conditions::v3::kProvenanceSchemaV1;
    init["layers"] = (next.contains("layers") && next["layers"].is_object())
                         ? next["layers"]
                         : nlohmann::json::object();
    if (next.contains("exposure_epochs") && next["exposure_epochs"].is_array()) {
      nlohmann::json eps = next["exposure_epochs"];
      for (std::size_t i = 0U; i < eps.size(); ++i) {
        if (eps[i].is_object()) {
          eps[i]["epoch_idx"] = static_cast<std::uint64_t>(i);
        }
      }
      init["exposure_epochs"] = std::move(eps);
    }
    accum_provenance_json = init.dump(2);
    return next_ep_count;
  }

  nlohmann::json accum = nlohmann::json::parse(accum_provenance_json, nullptr, false);
  if (accum.is_discarded() || !accum.is_object()) {
    accum = nlohmann::json{{"schema", muon::conditions::v3::kProvenanceSchemaV1},
                           {"layers", nlohmann::json::object()}};
  }
  accum["schema"] = muon::conditions::v3::kProvenanceSchemaV1;
  if (!accum.contains("layers") || !accum["layers"].is_object()) {
    accum["layers"] = nlohmann::json::object();
  }

  if (next.contains("layers") && next["layers"].is_object()) {
    const auto& nl = next["layers"];
    auto& al = accum["layers"];

    if (nl.contains("L0_acquisition") && nl["L0_acquisition"].is_object()) {
      if (!al.contains("L0_acquisition") || !al["L0_acquisition"].is_object()) {
        al["L0_acquisition"] = nl["L0_acquisition"];
      } else {
        auto& al0 = al["L0_acquisition"];
        if (!al0.contains("segment_files") || !al0["segment_files"].is_array()) {
          al0["segment_files"] = nlohmann::json::array();
        }
        if (nl["L0_acquisition"].contains("segment_files") &&
            nl["L0_acquisition"]["segment_files"].is_array()) {
          for (const auto& sf : nl["L0_acquisition"]["segment_files"]) {
            al0["segment_files"].push_back(sf);
          }
        }
      }
    }

    auto auth_rank = [](const std::string& s) noexcept -> int {
      if (s == "EPHEMERAL_OVERRIDE") return 3;
      if (s == "SYNTHETIC_UNINITIALIZED") return 2;
      if (s == "CANDIDATE_OVERLAY") return 1;
      return 0;
    };
    auto tier_for_auth = [](const std::string& s) noexcept -> const char* {
      if (s == "EPHEMERAL_OVERRIDE") return "P3";
      if (s == "CANDIDATE_OVERLAY") return "P2";
      return "P1";
    };

    for (const char* lname : {"L1_preprocess", "L2_recon"}) {
      if (!nl.contains(lname) || !nl[lname].is_object()) continue;
      if (!al.contains(lname) || !al[lname].is_object()) {
        al[lname] = nl[lname];
        continue;
      }
      auto& alayer = al[lname];
      const auto& nlayer = nl[lname];
      if (!alayer.contains("receipts") || !alayer["receipts"].is_array()) {
        alayer["receipts"] = nlohmann::json::array();
      }
      if (nlayer.contains("receipts") && nlayer["receipts"].is_array()) {
        auto& arecs = alayer["receipts"];
        for (const auto& nr : nlayer["receipts"]) {
          if (!nr.is_object()) continue;
          const std::string ctype = nr.value("condition_type", std::string{});
          auto it = std::find_if(arecs.begin(), arecs.end(), [&](const nlohmann::json& ar) {
            return ar.value("condition_type", std::string{}) == ctype;
          });
          if (it == arecs.end()) {
            arecs.push_back(nr);
            continue;
          }
          auto& ar = *it;
          if (!ar.contains("payload_sha256s") || !ar["payload_sha256s"].is_array()) {
            ar["payload_sha256s"] = nlohmann::json::array();
          }
          if (nr.contains("payload_sha256s") && nr["payload_sha256s"].is_array()) {
            for (const auto& sha_v : nr["payload_sha256s"]) {
              if (!sha_v.is_string()) continue;
              bool dup = false;
              for (const auto& ex : ar["payload_sha256s"]) {
                if (ex == sha_v) {
                  dup = true;
                  break;
                }
              }
              if (!dup) ar["payload_sha256s"].push_back(sha_v);
            }
          }
          const std::size_t wc = std::max<std::size_t>(
              {ar.value("window_count", std::size_t{0}),
               nr.value("window_count", std::size_t{0}),
               ar["payload_sha256s"].size()});
          ar["window_count"] = wc;
          const std::string a_auth = ar.value("authority_status", std::string{});
          const std::string n_auth = nr.value("authority_status", std::string{});
          if (auth_rank(n_auth) > auth_rank(a_auth)) {
            ar["authority_status"] = n_auth;
            ar["tier"] = tier_for_auth(n_auth);
            if (nr.contains("source_alias")) ar["source_alias"] = nr["source_alias"];
            if (nr.contains("condition_set")) ar["condition_set"] = nr["condition_set"];
            if (nr.contains("timeline")) ar["timeline"] = nr["timeline"];
            if (nr.contains("overridden_store_window_sha256")) {
              ar["overridden_store_window_sha256"] = nr["overridden_store_window_sha256"];
            }
          } else if (!ar.contains("overridden_store_window_sha256") &&
                     nr.contains("overridden_store_window_sha256")) {
            ar["overridden_store_window_sha256"] = nr["overridden_store_window_sha256"];
          }
        }
      }
      const bool clamped =
          (alayer.value("pre_iov_clamp_status", std::string{}) == "CLAMPED_FORWARD") ||
          (nlayer.value("pre_iov_clamp_status", std::string{}) == "CLAMPED_FORWARD");
      alayer["pre_iov_clamp_status"] = clamped ? "CLAMPED_FORWARD" : "NONE";
      bool repro = !clamped && !alayer["receipts"].empty() &&
                   alayer.value("reproducible_grade", true) &&
                   nlayer.value("reproducible_grade", true);
      for (const auto& ar : alayer["receipts"]) {
        if (ar.value("authority_status", std::string{}) != "AUTHORITATIVE_STORE") {
          repro = false;
          break;
        }
      }
      alayer["reproducible_grade"] = repro;
      const std::string asha = alayer.value("algo_config_sha256", std::string{});
      if (asha.size() != 64U) {
        const std::string nsha = nlayer.value("algo_config_sha256", std::string{});
        alayer["algo_config_sha256"] =
            (nsha.size() == 64U) ? nsha : muon::edm::ComputeSha256Hex("default");
      }
    }
  }

  if (next.contains("exposure_epochs") && next["exposure_epochs"].is_array() &&
      !next["exposure_epochs"].empty()) {
    if (!accum.contains("exposure_epochs") || !accum["exposure_epochs"].is_array()) {
      accum["exposure_epochs"] = nlohmann::json::array();
    }
    for (const auto& ep : next["exposure_epochs"]) {
      if (!ep.is_object()) continue;
      nlohmann::json ep_copy = ep;
      ep_copy["epoch_idx"] = static_cast<std::uint64_t>(accum["exposure_epochs"].size());
      accum["exposure_epochs"].push_back(std::move(ep_copy));
    }
  }

  accum_provenance_json = accum.dump(2);
  return next_ep_count;
}

bool CompiledPipeline::Run(std::string& error_out) {
  if (impl_->config.sources.empty()) {
    error_out = "Pipeline has no configured sources";
    return false;
  }

  // Reset exposure epochs and receipt cleanly per Run().
  {
    std::lock_guard<std::mutex> rlk(impl_->receipt_mu);
    impl_->latest_receipt = muon::conditions::v3::ConditionsReceipt{};
  }
  {
    std::lock_guard<std::mutex> elk(impl_->epoch_mu);
    impl_->exposure_epochs.clear();
    impl_->last_regime_key.clear();
    impl_->has_pre_iov_clamp = false;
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

  if (!impl_->provider) {
    error_out = "CompiledPipeline has no ConditionsProvider";
    return false;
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
    muon::edm::FrameDepot* depot{nullptr};
    std::atomic<bool>* stop_flag{nullptr};
    std::unique_ptr<tbb::flow::input_node<muon::edm::FrameLease>> input;
    std::unique_ptr<tbb::flow::limiter_node<muon::edm::FrameLease>> limiter;
    std::unique_ptr<tbb::flow::broadcast_node<muon::edm::FrameLease>> bcast;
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
    std::shared_ptr<const void> last_slice_opaque;
    std::uint32_t last_epoch_idx{0U};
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

  std::vector<std::unique_ptr<muon::edm::FrameDepot>> readout_depots;
  std::vector<std::unique_ptr<std::atomic<bool>>> source_stop_flags;
  readout_depots.reserve(impl_->config.sources.size());
  source_stop_flags.reserve(impl_->config.sources.size());
  for (const auto& src_spec : impl_->config.sources) {
    const bool join_paced = join_paced_loop_sources.count(src_spec.id) > 0U;
    const std::size_t src_cap = join_paced ? std::max(readout_cap, event_cap + 8U) : readout_cap;
    readout_depots.push_back(std::make_unique<muon::edm::FrameDepot>(
        src_cap, impl_->schema, muon::edm::DepotKind::kReadout));
    source_stop_flags.push_back(std::make_unique<std::atomic<bool>>(false));
  }

  auto record_error = [&](const std::string& msg) {
    if (!failed.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard<std::mutex> lock(err_mu);
      runtime_err = msg;
    }
    for (auto& sf : source_stop_flags) {
      if (sf) {
        sf->store(true, std::memory_order_release);
      }
    }
    for (auto& rd : readout_depots) {
      if (rd) {
        rd->NotifyWaiters();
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

    void Attach(const std::vector<std::unique_ptr<muon::edm::FrameDepot>>& rdepots,
                const muon::edm::FrameDepot* ev_depot,
                const muon::edm::FrameDepot* j_depot) {
      if (impl == nullptr) {
        return;
      }
      std::lock_guard<std::mutex> lock(impl->depot_mu);
      impl->active_readout_depots.clear();
      impl->active_readout_depots.reserve(rdepots.size());
      for (const auto& rd : rdepots) {
        if (rd) {
          impl->active_readout_depots.push_back(rd.get());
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

  depots_guard.Attach(readout_depots, event_depot.get(), join_depot.get());

  // CRITICAL: Declare `tbb::flow::graph graph;` BEFORE `src_runtimes`, `stage_runtimes`,
  // `sink_runtimes`, and `producers` so all `graph_node`s destruct before `graph` (~graph_node
  // ASan stack-use-after-scope fix), while depots outlive the entire graph block.
  {
    tbb::flow::graph graph;
    std::vector<std::unique_ptr<SourceRuntime>> src_runtimes;
    std::unordered_map<std::string, SourceRuntime*> src_by_id;
    std::unordered_map<std::string, tbb::flow::broadcast_node<muon::edm::FrameLease>*> producers;

    // 1. Build sources (input_node -> limiter_node -> broadcast_node; join-paced loops omit input_node).
    src_runtimes.reserve(impl_->config.sources.size());
    for (std::size_t sidx = 0; sidx < impl_->config.sources.size(); ++sidx) {
      const auto& src_spec = impl_->config.sources[sidx];
      auto sr = std::make_unique<SourceRuntime>();
      sr->id = src_spec.id;
      sr->loop = src_spec.loop;
      sr->source = impl_->sources[src_spec.id];
      const bool join_paced = join_paced_loop_sources.count(src_spec.id) > 0U;
      sr->depot = readout_depots[sidx].get();
      sr->stop_flag = source_stop_flags[sidx].get();
      sr->bcast = std::make_unique<tbb::flow::broadcast_node<muon::edm::FrameLease>>(graph);

      if (!join_paced) {
        sr->limiter =
            std::make_unique<tbb::flow::limiter_node<muon::edm::FrameLease>>(graph, max_inflight);
        tbb::flow::limiter_node<muon::edm::FrameLease>* lim_ptr = sr->limiter.get();
        tbb::task_arena* arena_ptr = &arena;
        sr->depot->SetOnRecycle([lim_ptr, arena_ptr]() {
          arena_ptr->execute([lim_ptr]() {
            lim_ptr->decrementer().try_put(tbb::flow::continue_msg{});
          });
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
              muon::edm::FrameLease lease = sr_raw->depot->AcquireBlocking(sr_raw->stop_flag);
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
              if (lease->run_id().empty() && !impl_->conditions.run_id.empty()) {
                lease->set_run_id(impl_->conditions.run_id);
              }
              if (HasConfiguredConditionsSource(impl_->conditions.binding) ||
                  impl_->conditions.binding.spec.defaults.missing_policy ==
                      muon::conditions::v3::MissingPolicy::kAllowSyntheticDefaults) {
                const std::int64_t frame_ts_ns =
                    static_cast<std::int64_t>(lease->timestamp_ns());
                std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice;
                std::string cond_err;
                if (!impl_->provider->AcquireSlice(
                        frame_ts_ns, slice, cond_err, impl_->conditions.tuning.pre_iov_grace_s)) {
                  record_error("Conditions AcquireSlice failed at timestamp_ns=" +
                               std::to_string(frame_ts_ns) + ": " + cond_err);
                  fc.stop();
                  return {};
                }
                lease->SetConditionsSliceOpaque(slice);
                lease->set_exposure_epoch_idx(
                    impl_->RegisterOrUpdateEpochLocked(slice, frame_ts_ns, frame_ts_ns));
                if (slice) {
                  std::lock_guard<std::mutex> rlk(impl_->receipt_mu);
                  MergeConditionsReceipt(impl_->latest_receipt, slice->receipt);
                }
              } else {
                const std::int64_t frame_ts_ns =
                    static_cast<std::int64_t>(lease->timestamp_ns());
                lease->set_exposure_epoch_idx(
                    impl_->RegisterOrUpdateEpochLocked(nullptr, frame_ts_ns, frame_ts_ns));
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
              if (in_lease->conditions_slice_opaque()) {
                stage_runtimes[idx].last_slice_opaque = in_lease->conditions_slice_opaque();
              }
              stage_runtimes[idx].last_epoch_idx = in_lease->exposure_epoch_idx();
              const auto slice_ref =
                  std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
                      in_lease->conditions_slice_opaque());
              const auto t0 = std::chrono::steady_clock::now();
              StageExecContext ctx;
              ctx.conditions = &impl_->conditions;
              ctx.slice = slice_ref.get();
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
                if (!out_l->conditions_slice_opaque()) {
                  out_l->SetConditionsSliceOpaque(stage_runtimes[idx].last_slice_opaque);
                  out_l->set_exposure_epoch_idx(stage_runtimes[idx].last_epoch_idx);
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
                    if (!out_l->conditions_slice_opaque()) {
                      out_l->SetConditionsSliceOpaque(stage_runtimes[idx].last_slice_opaque);
                      out_l->set_exposure_epoch_idx(stage_runtimes[idx].last_epoch_idx);
                    }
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
              if (in_lease->conditions_slice_opaque()) {
                stage_runtimes[idx].last_slice_opaque = in_lease->conditions_slice_opaque();
              }
              stage_runtimes[idx].last_epoch_idx = in_lease->exposure_epoch_idx();
              const auto slice_ref =
                  std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
                      in_lease->conditions_slice_opaque());
              const auto t0 = std::chrono::steady_clock::now();
              StageExecContext ctx;
              ctx.conditions = &impl_->conditions;
              ctx.slice = slice_ref.get();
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
          std::shared_ptr<const muon::conditions::v3::ConditionsSlice> join_slice;
          if (!inputs.empty() && inputs[0].valid()) {
            join_slice = std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
                inputs[0]->conditions_slice_opaque());
          }
          const auto t0 = std::chrono::steady_clock::now();
          StageExecContext ctx;
          ctx.conditions = &impl_->conditions;
          ctx.slice = join_slice.get();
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
              if (!out_lease->conditions_slice_opaque() && !inputs.empty() && inputs[0].valid()) {
                out_lease->SetConditionsSliceOpaque(inputs[0]->conditions_slice_opaque());
                out_lease->set_exposure_epoch_idx(inputs[0]->exposure_epoch_idx());
              }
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
                      aux_sr->depot->AcquireBlocking(aux_sr->stop_flag);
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
                  if (aux_lease->run_id().empty()) {
                    aux_lease->set_run_id(!f0->run_id().empty() ? f0->run_id()
                                                                : impl_->conditions.run_id);
                  }
                  if (HasConfiguredConditionsSource(impl_->conditions.binding) ||
                      impl_->conditions.binding.spec.defaults.missing_policy ==
                          muon::conditions::v3::MissingPolicy::kAllowSyntheticDefaults) {
                    const std::int64_t aux_ts_ns =
                        static_cast<std::int64_t>(aux_lease->timestamp_ns());
                    std::shared_ptr<const muon::conditions::v3::ConditionsSlice> slice;
                    std::string cond_err;
                    if (!impl_->provider->AcquireSlice(
                            aux_ts_ns, slice, cond_err,
                            impl_->conditions.tuning.pre_iov_grace_s)) {
                      record_error("Conditions AcquireSlice failed on aux source at timestamp_ns=" +
                                   std::to_string(aux_ts_ns) + ": " + cond_err);
                      return {};
                    }
                    aux_lease->SetConditionsSliceOpaque(slice);
                  }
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
                  const auto slice_ref =
                      std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
                          lease->conditions_slice_opaque());
                  const auto t0 = std::chrono::steady_clock::now();
                  StageExecContext ctx;
                  ctx.conditions = &impl_->conditions;
                  ctx.slice = slice_ref.get();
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
            const auto ev_slot = impl_->schema.FindSlot("events");
            if (ev_slot != muon::edm::kInvalidSlotId && lease->SlotWritten(ev_slot)) {
              const auto& evs = lease->ConstColumn<muon::edm::EventHeader>(ev_slot);
              constexpr std::int64_t kUtcEpochFloorNs = 1000000000000000000LL;
              const std::int64_t frame_ts = static_cast<std::int64_t>(lease->timestamp_ns());
              std::int64_t tmin = frame_ts;
              std::int64_t tmax = tmin;
              for (const auto& ev : evs.rows()) {
                if (ev.t0_ns > 0U) {
                  const auto ets = static_cast<std::int64_t>(ev.t0_ns);
                  if (frame_ts == 0 || frame_ts < kUtcEpochFloorNs || ets >= kUtcEpochFloorNs) {
                    if (tmin == 0 || ets < tmin) tmin = ets;
                    if (ets > tmax) tmax = ets;
                  }
                }
              }
              impl_->UpdateEpochBoundsLocked(lease->exposure_epoch_idx(), tmin, tmax);
            }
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
    // Note: External `TapDispatcher` consumer threads may hold up to `max_inflight` ReadoutDepot
    // FrameLeases across multiple tapped stages simultaneously. At `workers = 1`, `sr->limiter`
    // temporarily pauses `sr->input` until a tap thread drops a lease and pulses `decrementer()`,
    // causing `graph.wait_for_all()` to observe 0 active TBB tasks before `sr->input` reaches EOF.
    // Loop until all non-loop sources reach `eof` (or `failed` is set) before entering Phase 2.
    arena.execute([&]() {
      for (auto& sr : src_runtimes) {
        if (sr->input) {
          sr->input->activate();
        }
      }
      while (active_non_loop_sources.load(std::memory_order_acquire) > 0U &&
             !failed.load(std::memory_order_acquire)) {
        graph.wait_for_all();
        if (active_non_loop_sources.load(std::memory_order_acquire) > 0U &&
            !failed.load(std::memory_order_acquire)) {
          std::this_thread::sleep_for(std::chrono::microseconds(250));
        }
      }
      graph.wait_for_all();

      for (std::size_t idx = 0; idx < impl_->stages.size() && !failed.load(); ++idx) {
        auto& cs = *impl_->stages[idx];
        auto& rt = stage_runtimes[idx];
        const auto phase2_slice =
            rt.last_slice_opaque
                ? std::static_pointer_cast<const muon::conditions::v3::ConditionsSlice>(
                      rt.last_slice_opaque)
                : impl_->initial_slice;
        StageExecContext ctx;
        ctx.conditions = &impl_->conditions;
        ctx.slice = phase2_slice.get();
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
            if (!fl->conditions_slice_opaque()) {
              fl->SetConditionsSliceOpaque(
                  rt.last_slice_opaque ? rt.last_slice_opaque : impl_->initial_slice);
              fl->set_exposure_epoch_idx(rt.last_epoch_idx);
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
              if (!fl->conditions_slice_opaque()) {
                fl->SetConditionsSliceOpaque(
                    rt.last_slice_opaque ? rt.last_slice_opaque : impl_->initial_slice);
                fl->set_exposure_epoch_idx(rt.last_epoch_idx);
              }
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
            if (!final_lease->conditions_slice_opaque()) {
              final_lease->SetConditionsSliceOpaque(
                  rt.last_slice_opaque ? rt.last_slice_opaque : impl_->initial_slice);
              final_lease->set_exposure_epoch_idx(rt.last_epoch_idx);
            }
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

    // Detach depot recycle hooks before stopping tap consumer threads or tearing down limiter_node.
    for (auto& rd : readout_depots) {
      if (rd) {
        rd->SetOnRecycle(nullptr);
      }
    }

    // Stop any running tap consumer threads cleanly so 100% of FrameLeases recycle before exit.
    for (auto& cs_ptr : impl_->stages) {
      cs_ptr->tap_hook.store(nullptr, std::memory_order_release);
      if (cs_ptr->tap_dispatcher) {
        cs_ptr->tap_dispatcher->Disable();
      }
    }

    // Clear recycle callbacks before stack graph nodes go out of scope.
    for (auto& sr : src_runtimes) {
      if (sr && sr->depot) {
        sr->depot->SetOnRecycle(nullptr);
      }
    }
  }  // nodes destruct before `graph` destructs, and depots outlive all nodes.

  // Synchronize final depot statistics (readout depots + event depot) & detach active pointers
  // before local runtime depots destruct, then emit telemetry snapshots.
  depots_guard.FinalizeAndDetach();

  if (impl_->telemetry_sink != nullptr) {
    for (const auto& snap : MetricsSnapshots()) {
      impl_->telemetry_sink->OnStageMetrics(snap);
    }
  }

  for (const auto& src_spec : impl_->config.sources) {
    auto it = impl_->sources.find(src_spec.id);
    if (it != impl_->sources.end() && it->second) {
      it->second->Close();
    }
  }

  {
    std::lock_guard<std::mutex> rlk(impl_->receipt_mu);
    std::lock_guard<std::mutex> elk(impl_->epoch_mu);
    if (impl_->latest_receipt.entries.empty() && impl_->initial_slice) {
      impl_->latest_receipt = impl_->initial_slice->receipt;
    }
    impl_->provenance_json = BuildPipelineProvenanceV1Json(
        impl_->config, impl_->sources, impl_->latest_receipt, impl_->has_pre_iov_clamp,
        impl_->has_l1_stage, impl_->has_l2_stage, impl_->algo_config_l1_sha,
        impl_->algo_config_l2_sha, impl_->upstream_provenance_json, impl_->exposure_epochs);
  }
  for (auto& kv : impl_->sinks) {
    if (kv.second) {
      kv.second->SetProvenanceJson(impl_->provenance_json);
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
  const std::string abs_base = fs::absolute(p).lexically_normal().parent_path().string();
  return LoadPipelineConfigFromTomlString(oss.str(), abs_base, out, error_out);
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
      if (auto v = (*pipe)["run_id"].value<std::string>()) {
        cfg.conditions.run_id = *v;
        cfg.conditions.binding.run_id = *v;
      }

      if (const auto* tun = (*pipe)["tuning"].as_table()) {
        auto& t = cfg.tuning;
        auto read_double = [](const toml::table& tb, std::string_view k, double& dst) {
          if (auto dv = tb[k].value<double>()) {
            dst = *dv;
          } else if (auto iv = tb[k].value<std::int64_t>()) {
            dst = static_cast<double>(*iv);
          }
        };
        auto read_chambers = [](const toml::table& tb, std::string_view k,
                                std::vector<std::int32_t>& dst) {
          if (const auto* arr = tb[k].as_array()) {
            dst.clear();
            for (const auto& elem : *arr) {
              if (auto iv = elem.value<std::int64_t>()) {
                if (*iv >= 0) {
                  dst.push_back(static_cast<std::int32_t>(*iv));
                }
              }
            }
          }
        };
        read_chambers(*tun, "dut_chambers", t.dut_chambers);
        read_chambers(*tun, "dut_layers", t.dut_chambers);
        read_chambers(*tun, "disabled_chambers", t.disabled_chambers);
        read_chambers(*tun, "disabled_layers", t.disabled_chambers);
        if (auto v = (*tun)["signal_polarity"].value<std::string>()) {
          if (!ParseSignalPolarity(*v, t.signal_polarity)) {
            error_out = "Unknown pipeline.tuning.signal_polarity '" + *v + "'";
            return false;
          }
        }
        read_double(*tun, "seed_sn", t.seed_sn);
        read_double(*tun, "neighbor_sn", t.neighbor_sn);
        read_double(*tun, "zero_suppress_sigma", t.zero_suppress_sigma);
        read_double(*tun, "min_signal_adc", t.min_signal_adc);
        read_double(*tun, "event_window_ns", t.event_window_ns);
        read_double(*tun, "max_track_rmse_mm", t.max_track_rmse_mm);
        read_double(*tun, "mcs_momentum_prior_gev", t.mcs_momentum_prior_gev);
        if (auto v = (*tun)["scorer_mode"].value<std::string>()) t.scorer_mode = *v;
        read_double(*tun, "scorer_threshold", t.scorer_threshold);
        if (auto v = (*tun)["hot_mask_spec"].value<std::string>()) t.hot_mask_spec = *v;
        if (auto v = (*tun)["hot_mask"].value<std::string>()) t.hot_mask_spec = *v;
        read_double(*tun, "hot_strip_occupancy_limit", t.hot_strip_occupancy_limit);
        t.hot_strip_occupancy_limit = std::max(0.0, t.hot_strip_occupancy_limit);
        if (auto v = (*tun)["clip_box"].value<std::string>()) t.clip_box = *v;
        read_double(*tun, "pre_iov_grace_s", t.pre_iov_grace_s);
        t.pre_iov_grace_s = std::max(0.0, t.pre_iov_grace_s);
        if (const auto* op = (*tun)["override_pose_deg"].as_array()) {
          if (op->size() != 3U) {
            error_out =
                "pipeline.tuning.override_pose_deg must have exactly 3 numeric elements "
                "[roll, pitch, yaw]";
            return false;
          }
          for (std::size_t i = 0U; i < 3U; ++i) {
            if (auto dv = (*op)[i].value<double>()) {
              t.override_pose_deg[i] = *dv;
            } else if (auto iv = (*op)[i].value<std::int64_t>()) {
              t.override_pose_deg[i] = static_cast<double>(*iv);
            } else {
              error_out = "pipeline.tuning.override_pose_deg elements must be numeric";
              return false;
            }
          }
          t.has_override_pose_deg = true;
        }
      }
    }

    if (const auto* cond = tbl["conditions"].as_table()) {
      auto& c = cfg.conditions;
      if (auto v = (*cond)["run_id"].value<std::string>()) {
        c.run_id = *v;
        c.binding.run_id = *v;
      }
      if (auto v = (*cond)["mode"].value<std::string>()) {
        if (*v == "live_wal" || *v == "kLiveWalWatch") {
          c.binding.mode = muon::conditions::v3::ConditionsRuntimeMode::kLiveWalWatch;
        }
      }
      if (auto v = (*cond)["station_id"].value<std::string>()) {
        c.binding.station_id = *v;
      }

      const bool has_v3_binding = cond->contains("sources") || cond->contains("defaults") ||
                                  cond->contains("bindings") || cond->contains("overrides");
      if (has_v3_binding) {
        toml::table clean_cond;
        for (const char* k : {"sources", "defaults", "bindings", "overrides"}) {
          if (const auto* n = cond->get(k)) {
            clean_cond.insert_or_assign(k, *n);
          }
        }
        toml::table wrapper;
        wrapper.insert_or_assign("conditions", std::move(clean_cond));
        std::ostringstream cond_oss;
        cond_oss << wrapper;
        const std::string saved_run_id = c.binding.run_id;
        const std::string saved_station_id = c.binding.station_id;
        const auto saved_mode = c.binding.mode;
        if (!muon::conditions::v3::ParseConditionsBindingToml(
                cond_oss.str(), c.binding, error_out)) {
          return false;
        }
        if (c.binding.run_id.empty()) c.binding.run_id = saved_run_id;
        if (c.binding.station_id.empty()) c.binding.station_id = saved_station_id;
        if (saved_mode == muon::conditions::v3::ConditionsRuntimeMode::kLiveWalWatch) {
          c.binding.mode = saved_mode;
        }
        ResolveBindingPaths(base_dir, c.binding);
      } else {
        if (auto v = (*cond)["conditions_db"].value<std::string>()) {
          c.binding.db_path = ResolveConfigPath(base_dir, *v);
        }
        if (auto v = (*cond)["overlay_db"].value<std::string>()) {
          c.binding.candidate_overlay_paths.push_back(ResolveConfigPath(base_dir, *v));
        }
        if (auto v = (*cond)["condition_set"].value<std::string>()) {
          c.binding.spec.defaults.condition_set = *v;
        }
      }
    }
    SyncTuningBundle(cfg);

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
    cfg.tuning = cfg.conditions.tuning;
  }
  if (opts.override_conditions_binding.has_value()) {
    cfg.conditions.binding = *opts.override_conditions_binding;
  }
  if (opts.override_tuning.has_value()) {
    cfg.tuning = *opts.override_tuning;
  }
  SyncTuningBundle(cfg);
  if (cfg.sources.empty()) {
    cfg.sources.push_back(SourceSpec{});
  }

  // Load configured and CLI-specified `.so` plugins (kPipelineStage / kConditionType /
  // kConditionDerivation / kAcceptanceModel) BEFORE ConditionsProvider::Open().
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

  muon::edm::BatchSchema resume_probe_schema;
  if (!opts.from_stage.empty() && opts.resume_source) {
    if (!opts.resume_source->DeclareOutputColumns(resume_probe_schema, cfg.sources[0].id, error_out)) {
      return false;
    }
  }

  std::unordered_set<std::string> pruned_upstream_tags;
  std::vector<bool> pruned_upstream_mask(cfg.stages.size(), false);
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
    std::vector<bool> ancestors_of_from(cfg.stages.size(), false);
    {
      std::queue<std::size_t> rbfs;
      for (const auto& up : resolved_from[it->second]) {
        auto uit = orig_stage_idx.find(up);
        if (uit != orig_stage_idx.end() && keep_mask[uit->second] &&
            !ancestors_of_from[uit->second]) {
          ancestors_of_from[uit->second] = true;
          rbfs.push(uit->second);
        }
      }
      while (!rbfs.empty()) {
        const std::size_t cur = rbfs.front();
        rbfs.pop();
        for (const auto& up : resolved_from[cur]) {
          auto uit = orig_stage_idx.find(up);
          if (uit != orig_stage_idx.end() && keep_mask[uit->second] &&
              !ancestors_of_from[uit->second]) {
            ancestors_of_from[uit->second] = true;
            rbfs.push(uit->second);
          }
        }
      }
    }
    for (std::size_t i = 0; i < cfg.stages.size(); ++i) {
      if (keep_mask[i] && !desc_mask[i]) {
        bool prune_stage = !opts.resume_source || ancestors_of_from[i];
        if (!prune_stage) {
          // Parallel sibling branch: prune ONLY if all of its output columns are already
          // present in opts.resume_source; otherwise keep it active in parallel.
          bool has_output = false;
          bool all_outputs_present = true;
          for (const auto& p : all_descs[i].ports) {
            if (p.is_output && p.required) {
              has_output = true;
              const std::string tag =
                  ResolveEffectivePortTag(cfg.stages[i], all_descs[i], p.port);
              if (resume_probe_schema.FindSlot(tag) == muon::edm::kInvalidSlotId) {
                all_outputs_present = false;
                break;
              }
            }
          }
          prune_stage = has_output && all_outputs_present;
        }
        if (prune_stage) {
          keep_mask[i] = false;
          pruned_upstream_mask[i] = true;
          for (const auto& p : all_descs[i].ports) {
            if (p.is_output) {
              pruned_upstream_tags.insert(
                  ResolveEffectivePortTag(cfg.stages[i], all_descs[i], p.port));
            }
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
  for (std::size_t i = 0U; i < cfg.stages.size(); ++i) {
    if (!keep_mask[i]) {
      continue;
    }
    if (IsL1PreprocessStageType(cfg.stages[i].type)) {
      compiled->impl_->has_l1_stage = true;
    } else {
      compiled->impl_->has_l2_stage = true;
    }
  }
  compiled->impl_->algo_config_l1_sha = ComputeLayerAlgoConfigSha256(cfg, keep_mask, true);
  compiled->impl_->algo_config_l2_sha = ComputeLayerAlgoConfigSha256(cfg, keep_mask, false);
  ResolveBindingPaths(cfg.base_dir, compiled->impl_->conditions.binding);

  if ((!compiled->impl_->conditions.binding.db_path.has_value() ||
       compiled->impl_->conditions.binding.db_path->empty()) &&
      (!compiled->impl_->conditions.binding.package_dir.has_value() ||
       compiled->impl_->conditions.binding.package_dir->empty()) &&
      (!compiled->impl_->conditions.binding.mcap_bundle_zstd_bytes.has_value() ||
       compiled->impl_->conditions.binding.mcap_bundle_zstd_bytes->empty())) {
    for (const auto& kv : opts.preattached_sources) {
      if (kv.second) {
        const auto bundle = kv.second->EmbeddedConditionsBundleZstd();
        if (bundle.has_value() && !bundle->empty()) {
          compiled->impl_->conditions.binding.mcap_bundle_zstd_bytes = *bundle;
          compiled->impl_->conditions.binding.spec.sources.erase("base");
          break;
        }
      }
    }
  }

  if (!muon::conditions::v3::ConditionsProvider::Open(
          compiled->impl_->conditions.binding, compiled->impl_->provider, error_out)) {
    error_out = "ConditionsProvider::Open failed: " + error_out;
    return false;
  }

  if (HasConfiguredConditionsSource(compiled->impl_->conditions.binding) ||
      compiled->impl_->conditions.binding.spec.defaults.missing_policy ==
          muon::conditions::v3::MissingPolicy::kAllowSyntheticDefaults) {
    std::vector<std::int64_t> probe_timestamps;
    if (opts.resume_source) {
      const std::string up_prov = opts.resume_source->SourceProvenanceJson();
      if (!up_prov.empty()) {
        try {
          const auto upj = nlohmann::json::parse(up_prov);
          if (upj.contains("exposure_epochs") && upj["exposure_epochs"].is_array() &&
              !upj["exposure_epochs"].empty()) {
            for (const auto& ep : upj["exposure_epochs"]) {
              if (ep.is_object() && ep.contains("valid_from_utc_ns")) {
                probe_timestamps.push_back(ep["valid_from_utc_ns"].get<std::int64_t>());
              }
            }
          }
        } catch (...) {
        }
      }
    }
    if (probe_timestamps.empty()) {
      constexpr std::int64_t kMinUtcEpochNs = 946'684'800'000'000'000LL;
      for (const auto& s : cfg.sources) {
        const auto pit = opts.preattached_sources.find(s.id);
        if (pit != opts.preattached_sources.end() && pit->second) {
          const auto ts_opt = pit->second->InitialTimestampUtcNs();
          if (ts_opt.has_value() && *ts_opt >= kMinUtcEpochNs) {
            probe_timestamps.push_back(*ts_opt);
          }
        }
      }
      if (probe_timestamps.empty()) {
        for (const auto& [_, src_ptr] : opts.preattached_sources) {
          if (!src_ptr) continue;
          const auto ts_opt = src_ptr->InitialTimestampUtcNs();
          if (ts_opt.has_value() && *ts_opt >= kMinUtcEpochNs) {
            probe_timestamps.push_back(*ts_opt);
          }
        }
      }
    }
    if (probe_timestamps.empty()) {
      probe_timestamps.push_back(0);
    }
    std::shared_ptr<const muon::conditions::v3::ConditionsSlice> init_slice;
    muon::conditions::v3::ConditionsReceipt probe_receipt{};
    for (std::size_t pi = 0U; pi < probe_timestamps.size(); ++pi) {
      std::shared_ptr<const muon::conditions::v3::ConditionsSlice> ep_slice;
      std::string probe_err;
      if (compiled->impl_->provider->AcquireSlice(
              probe_timestamps[pi], ep_slice, probe_err,
              compiled->impl_->conditions.tuning.pre_iov_grace_s)) {
        if (!init_slice) {
          init_slice = ep_slice;
        }
        if (ep_slice) {
          MergeConditionsReceipt(probe_receipt, ep_slice->receipt);
        }
      }
    }
    if (init_slice) {
      compiled->impl_->initial_slice = init_slice;
      compiled->impl_->conditions.initial_slice = init_slice;
      compiled->impl_->latest_receipt = std::move(probe_receipt);
    }
  }

  auto& schema = compiled->impl_->schema;

  // When `--from` is used, bind kept secondary sources (`cfg.sources[1..N]`) first so their
  // columns retain their native owner_stage even if an upstream checkpoint `.edm` carries them,
  // then switch upstream pruned writers into source columns from primary/resume. Unused secondary
  // sources are omitted when `--from` or `--until` prunes all of their consumers.
  auto bind_source_spec = [&](const SourceSpec& s) -> bool {
    auto pre_it = opts.preattached_sources.find(s.id);
    if (pre_it != opts.preattached_sources.end() && pre_it->second) {
      if (!pre_it->second->DeclareOutputColumns(schema, s.id, error_out)) {
        return false;
      }
      compiled->impl_->sources[s.id] = pre_it->second;
      return true;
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
      return true;
    }

    const auto [col_tag, col_type] = DefaultSourceColumn(s);
    if (!col_tag.empty() && !col_type.empty()) {
      if (schema.DeclareColumn(col_tag, col_type, s.id, &error_out) ==
          muon::edm::kInvalidSlotId) {
        return false;
      }
    }
    return true;
  };

  auto secondary_source_used_by_kept = [&](const std::string& src_id) -> bool {
    for (std::size_t k = 0U; k < cfg.stages.size(); ++k) {
      if (!keep_mask[k]) continue;
      for (const auto& up : resolved_from[k]) {
        if (up == src_id) {
          return true;
        }
      }
    }
    return false;
  };

  if (!opts.from_stage.empty()) {
    std::vector<SourceSpec> active_sources;
    if (!cfg.sources.empty()) {
      active_sources.push_back(cfg.sources[0]);
    }
    for (std::size_t si = 1U; si < cfg.sources.size(); ++si) {
      const auto& s = cfg.sources[si];
      if (!secondary_source_used_by_kept(s.id)) {
        continue;
      }
      active_sources.push_back(s);
      if (!bind_source_spec(s)) {
        return false;
      }
    }
    compiled->impl_->config.sources = std::move(active_sources);

    if (opts.resume_source) {
      if (!opts.resume_source->DeclareOutputColumns(schema, cfg.sources[0].id, error_out)) {
        return false;
      }
      const std::string up_prov = opts.resume_source->SourceProvenanceJson();
      if (!up_prov.empty()) {
        compiled->impl_->upstream_provenance_json = up_prov;
        if (!opts.allow_provenance_mismatch) {
          if (!CheckEdmFromProvenanceContinuity(up_prov, compiled->impl_->latest_receipt,
                                                error_out)) {
            return false;
          }
        }
      }
      compiled->impl_->sources[cfg.sources[0].id] = opts.resume_source;
    }
    if (!opts.resume_source) {
      // Synthetic compile without a concrete resume_source: ensure upstream-pruned columns exist.
      for (std::size_t i : topo_all) {
        if (pruned_upstream_mask[i]) {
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
    }
  } else {
    std::vector<SourceSpec> active_sources;
    for (std::size_t si = 0U; si < cfg.sources.size(); ++si) {
      const auto& s = cfg.sources[si];
      if (si >= 1U && !opts.until_stage.empty() && !secondary_source_used_by_kept(s.id)) {
        continue;
      }
      active_sources.push_back(s);
      if (!bind_source_spec(s)) {
        return false;
      }
    }
    compiled->impl_->config.sources = std::move(active_sources);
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

    // Remap any `from` reference targeting a stage pruned by `--from` to the primary resume source,
    // and collect output tags of direct pruned upstream stages so missing checkpoint columns on
    // optional-input join/merger stages fail fast instead of silently dropping an upstream arm.
    std::vector<std::string> eff_from;
    std::unordered_map<std::string, std::string> direct_pruned_upstream_tags;
    for (const auto& up : resolved_from[i]) {
      auto u_it = orig_stage_idx.find(up);
      if (u_it != orig_stage_idx.end() && !keep_mask[u_it->second]) {
        if (std::find(eff_from.begin(), eff_from.end(), cfg.sources[0].id) == eff_from.end()) {
          eff_from.push_back(cfg.sources[0].id);
        }
        if (!opts.from_stage.empty() && opts.resume_source) {
          for (const auto& up_port : all_descs[u_it->second].ports) {
            if (up_port.is_output && up_port.required) {
              direct_pruned_upstream_tags.emplace(
                  ResolveEffectivePortTag(cfg.stages[u_it->second], all_descs[u_it->second],
                                          up_port.port),
                  up);
            }
          }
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
          const auto dp_it = direct_pruned_upstream_tags.find(tag);
          if (p.required || dp_it != direct_pruned_upstream_tags.end()) {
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
