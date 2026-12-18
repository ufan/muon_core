#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/component/types.hh"
#include "muon/conditions/campaign_config.hh"
#include "muon/conditions/channel_map.hh"
#include "muon/conditions/conditions_store.hh"
#include "muon/conditions/detector_geometry.hh"
#include "muon/conditions/layer_tuning_profile.hh"
#include "muon/edm/batch_frame.hh"
#include "muon/edm/column_schema.hh"

namespace muon::pipeline {

class NodeMetrics;
class ITelemetrySink;

enum class NodeKind : std::uint8_t {
  kParallelTransform = 0,
  kOrderedWindow = 1,
  kStreamJoin = 2,
  kRunReducer = 3,
};

[[nodiscard]] inline const char* NodeKindName(NodeKind kind) noexcept {
  switch (kind) {
    case NodeKind::kParallelTransform:
      return "parallel_transform";
    case NodeKind::kOrderedWindow:
      return "ordered_window";
    case NodeKind::kStreamJoin:
      return "stream_join";
    case NodeKind::kRunReducer:
      return "run_reducer";
  }
  return "parallel_transform";
}

enum class StageConcurrency : std::uint8_t {
  kParallel = 0,
  kSerial = 1,
};

enum class SignalPolarity : std::uint8_t {
  kNegative = 0,
  kPositive = 1,
  kAbs = 2,
};

struct StagePortSpec {
  std::string port{};
  std::string default_tag{};
  std::string type_name{};
  bool required{true};
  bool is_output{false};
};

struct StageDescriptor {
  std::string type{};
  NodeKind kind{NodeKind::kParallelTransform};
  StageConcurrency concurrency{StageConcurrency::kParallel};
  std::string description{};
  std::vector<StagePortSpec> ports{};
  muon::component::ParamSchemaSpec param_schema{};
};

class StageParamMap {
 public:
  void Set(std::string key, std::string val) { values_[std::move(key)] = std::move(val); }
  [[nodiscard]] bool Has(std::string_view key) const;
  [[nodiscard]] std::string GetString(std::string_view key,
                                      std::string_view fallback = {}) const;
  [[nodiscard]] double GetDouble(std::string_view key, double fallback) const;
  [[nodiscard]] std::int64_t GetInt(std::string_view key, std::int64_t fallback) const;
  [[nodiscard]] bool GetBool(std::string_view key, bool fallback) const;
  [[nodiscard]] const std::unordered_map<std::string, std::string>& raw() const noexcept {
    return values_;
  }

 private:
  std::unordered_map<std::string, std::string> values_{};
};

struct StageConfig {
  std::string id{};
  std::string type{};
  std::vector<std::string> from{};
  // Optional overrides mapping StagePortSpec::port -> BatchSchema column tag.
  std::unordered_map<std::string, std::string> port_tags{};
  StageParamMap params{};
};

struct ConditionsBundle {
  std::string detector_model{"shentie"};
  std::string site_config_dir{};
  std::string conditions_db_path{};
  std::string campaign_json_path{};
  std::string channel_map_dir{};
  std::string pedestal_csv_path{};
  std::string gain_csv_path{};
  std::string layer_tuning_json_path{};
  std::string geometry_json_path{};
  std::string run_id{"offline-run"};
  std::vector<std::int8_t> dut_layers{};
  std::vector<std::int8_t> disabled_layers{};
  // Optional explicit hot-strip mask (CSV file path or inline comma-separated
  // `layer:axis:strip`, `layer:axis:s0-s1`, or `adm:chip:ch` entries).
  std::string hot_mask_spec{};
  // Dynamic hot-strip occupancy quarantine limit (0.0 = disabled by default for
  // deterministic offline/forensic runs; >0.0 e.g. 0.05 for 24x7 headless operation).
  double hot_strip_occupancy_limit{0.0};
  // Optional spatial clipping box override for PlanarSpacePointBuilder
  // ("readout" | "fiducial" | "calib_core"; empty uses stage default "readout").
  std::string clip_box{};
  // Optional physical mounting rotation override [roll_deg, pitch_deg, yaw_deg]
  // overriding legacy system.json [0,0,0]; station_extrinsics IOV still takes highest precedence.
  bool has_mount_rotation_deg{false};
  std::array<double, 3> mount_rotation_deg{{0.0, 0.0, 0.0}};

  SignalPolarity signal_polarity{SignalPolarity::kNegative};
  double seed_sn{5.0};
  double neighbor_sn{3.0};
  double zero_suppress_sigma{3.0};
  double min_signal_adc{10.0};
  double event_window_ns{1000.0};
  double max_track_rmse_mm{10.0};

  std::shared_ptr<const muon::conditions::ChannelMap> channel_map{};
  std::shared_ptr<const muon::conditions::DetectorGeometry> geometry{};
  std::shared_ptr<const muon::conditions::CampaignConfig> campaign{};
  std::shared_ptr<const muon::conditions::LayerTuningProfilePayload> layer_tuning{};
  std::shared_ptr<muon::conditions::SqliteConditionsStore> conditions_store{};
  std::unordered_map<std::string, std::string> extra{};
};

struct StageExecContext {
  const ConditionsBundle* conditions{nullptr};
  const muon::edm::BatchSchema* schema{nullptr};
  muon::edm::FrameDepot* event_depot{nullptr};
  muon::edm::FrameDepot* join_depot{nullptr};
  NodeMetrics* metrics{nullptr};
  ITelemetrySink* telemetry{nullptr};
  std::string run_id{};
  std::function<void(const std::string&)> log_fn{};
  // Optional streaming emitter for kOrderedWindow stages so each assembled
  // EventDepot batch is released downstream immediately instead of exhausting
  // bounded event_depot_capacity during bursts or EOF FlushWindowed().
  std::function<void(muon::edm::FrameLease)> window_emit{};
};

// Base interface for every built-in and plugin pipeline stage.
class IStage {
 public:
  virtual ~IStage() = default;

  [[nodiscard]] virtual StageDescriptor Describe() const = 0;

  // Resolves column slots into member SlotId fields and loads required conditions.
  [[nodiscard]] virtual bool Configure(const StageConfig& cfg,
                                       const ConditionsBundle& conds,
                                       const muon::edm::BatchSchema& schema,
                                       std::string& error_out) = 0;

  // Optional live conditions refresh hook invoked by CompiledPipeline::ReloadConditions().
  virtual void OnConditionsReloaded(const ConditionsBundle& conds) { (void)conds; }

  // Executed for kParallelTransform stages (single input -> single output frame, 0 string lookups).
  [[nodiscard]] virtual bool Process(muon::edm::BatchFrame& frame,
                                     StageExecContext& ctx,
                                     std::string& error_out);

  // Executed for kOrderedWindow stages (`M:1` aggregation into ctx.event_depot).
  [[nodiscard]] virtual bool ProcessWindowed(const muon::edm::FrameLease& in_lease,
                                             std::vector<muon::edm::FrameLease>& out_leases,
                                             StageExecContext& ctx,
                                             std::string& error_out);
  [[nodiscard]] virtual bool FlushWindowed(std::vector<muon::edm::FrameLease>& out_leases,
                                           StageExecContext& ctx,
                                           std::string& error_out);

  // Executed for kStreamJoin stages (`key_matching` or `timestamp_ns` window join across N upstream ports).
  [[nodiscard]] virtual bool SupportsMultiFrameJoin() const noexcept { return false; }
  [[nodiscard]] virtual std::int64_t JoinTimestampWindowNs() const noexcept { return 0; }
  [[nodiscard]] virtual std::uint64_t ExtractJoinTimestampNs(
      const muon::edm::FrameLease& lease,
      std::size_t input_idx) const {
    (void)input_idx;
    return lease.valid() ? lease->timestamp_ns() : 0U;
  }
  [[nodiscard]] virtual std::uint64_t ExtractJoinKey(const muon::edm::FrameLease& lease,
                                                     std::size_t input_idx) const;
  [[nodiscard]] virtual bool ProcessJoin(const std::vector<muon::edm::FrameLease>& inputs,
                                         muon::edm::FrameLease& out_lease,
                                         StageExecContext& ctx,
                                         std::string& error_out);

  // Executed for kRunReducer stages (accumulate per frame, emit reduced result on EOF).
  [[nodiscard]] virtual bool Accumulate(const muon::edm::BatchFrame& frame,
                                        StageExecContext& ctx,
                                        std::string& error_out);
  [[nodiscard]] virtual bool FinalizeRun(muon::edm::FrameLease& out_lease,
                                         StageExecContext& ctx,
                                         std::string& error_out);
};

// Resolves effective column tag for `port_name` using `cfg.port_tags` fallback to `desc.ports`.
[[nodiscard]] std::string ResolveEffectivePortTag(const StageConfig& cfg,
                                                  const StageDescriptor& desc,
                                                  std::string_view port_name);

// Resolves `port_name` to its startup integer SlotId (`kInvalidSlotId` if optional & absent).
[[nodiscard]] muon::edm::SlotId ResolveConfiguredSlot(const StageConfig& cfg,
                                                      const StageDescriptor& desc,
                                                      std::string_view port_name,
                                                      const muon::edm::BatchSchema& schema,
                                                      bool required,
                                                      std::string& error_out);

}  // namespace muon::pipeline
