#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/component/component_registry.hh"
#include "muon/conditions/v3/document.hh"
#include "muon/conditions/v3/types.hh"

namespace muon::conditions::v3 {

struct StreamGateSpec {
  double ema_alpha{1.0};
  std::map<std::string, double> ema_alpha_map{};
  std::map<std::string, double> deadband_map{};
  double min_emit_interval_s{30.0};
  std::map<std::string, double> large_step_bypass_map{};
  double heartbeat_s{1800.0};
  double hard_min_interval_s{1.0};
  std::vector<std::string> discrete_bypass_fields{};
};

struct ConditionTypeTraits {
  std::string condition_type{};
  std::string schema_version{"v1"};
  ConditionLifecycleClass lifecycle_class{ConditionLifecycleClass::kStaticBaseline};
  ConditionUpgradeClass upgrade_class{ConditionUpgradeClass::kHotOverlay};
  ConditionReprKind repr_kind{ConditionReprKind::kJsonTree};
  bool supports_interp{false};
  InterpSemantics interp_semantics{InterpSemantics::kDiscreteStep};
  std::int64_t default_max_interp_gap_ns{0};
  std::int64_t recommended_max_age_s{0};
  std::vector<std::string> epoch_dependencies{};
  StreamGateSpec stream_gate_spec{};
  std::string schema_json{};
};

struct DiffQueryOpts {
  static constexpr std::size_t kMaxDiffRows = 500U;
  std::size_t limit{kMaxDiffRows};
  std::size_t offset{0U};
  std::optional<std::int32_t> chamber{};
  std::string view{};
  double numeric_epsilon{1e-12};
};

struct ConditionSummary {
  std::string condition_type{};
  std::string schema_id{};
  std::string canonical_sha256{};
  std::string headline{};
  std::string metrics_json{"{}"};
};

struct DiffChangeEntry {
  std::string key{};
  std::string field{};
  std::string lhs_value{};
  std::string rhs_value{};
  double delta_numeric{0.0};
  bool has_delta_numeric{false};
};

struct ConditionDiffResult {
  std::string condition_type{};
  std::string lhs_sha256{};
  std::string rhs_sha256{};
  std::size_t total_changes{0U};
  bool truncated{false};
  std::string summary_json{"{}"};
  std::string calibration_diff_json{"{}"};
  std::vector<DiffChangeEntry> rows{};
};

using CompiledPayloadPtr = std::shared_ptr<const void>;

// Open-set codec contract for built-in and `.so` plugin condition types.
class IConditionCodec {
 public:
  virtual ~IConditionCodec() = default;

  [[nodiscard]] virtual const ConditionTypeTraits& Traits() const noexcept = 0;

  [[nodiscard]] virtual bool Validate(const ConditionDocument& doc,
                                      std::string& error_out) const = 0;

  [[nodiscard]] virtual bool Compile(const ConditionDocument& doc,
                                     CompiledPayloadPtr& out,
                                     std::string& error_out) const = 0;

  [[nodiscard]] virtual bool Decompile(const void* compiled_payload,
                                       const ConditionMeta& meta,
                                       ConditionDocument& out,
                                       std::string& error_out) const = 0;

  [[nodiscard]] virtual bool Interpolate(const void* lhs_compiled,
                                         const void* rhs_compiled,
                                         double alpha,
                                         CompiledPayloadPtr& out,
                                         std::string& error_out) const = 0;

  // Barrier 4 check for `ResolveBracketed`: returns false when discrete regime/fault fields differ.
  [[nodiscard]] virtual bool DiscreteStateEqual(const void* lhs_compiled,
                                                const void* rhs_compiled) const noexcept {
    (void)lhs_compiled;
    (void)rhs_compiled;
    return true;
  }

  [[nodiscard]] virtual bool SummarizePayload(const ConditionDocument& doc,
                                              ConditionSummary& out,
                                              std::string& error_out) const = 0;

  [[nodiscard]] virtual bool DiffPayloads(const ConditionDocument& lhs,
                                          const ConditionDocument& rhs,
                                          const DiffQueryOpts& opts,
                                          ConditionDiffResult& out,
                                          std::string& error_out) const = 0;
};

// Open-set once-per-bracket derivation contract evaluated inside `ConditionsSlice`.
class IConditionDerivation {
 public:
  virtual ~IConditionDerivation() = default;

  [[nodiscard]] virtual std::string_view Id() const noexcept = 0;
  [[nodiscard]] virtual std::vector<std::string_view> InputTypes() const = 0;
  [[nodiscard]] virtual bool Derive(const std::vector<const void*>& inputs_in_order,
                                    CompiledPayloadPtr& out,
                                    std::string& error_out) const = 0;
};

// Thread-safe open-set registry for Condition Types and Derivations, bridged to
// `muon::component::ComponentRegistry` for dynamic `.so` plugin loading.
class ConditionTypeRegistry {
 public:
  [[nodiscard]] static ConditionTypeRegistry& Instance();

  ConditionTypeRegistry(const ConditionTypeRegistry&) = delete;
  ConditionTypeRegistry& operator=(const ConditionTypeRegistry&) = delete;

  bool RegisterCodec(std::shared_ptr<const IConditionCodec> codec);
  bool RegisterDerivation(std::shared_ptr<const IConditionDerivation> derivation);

  // Loads a dynamic `.so` plugin (`ComponentKind::kConditionType` / `kConditionDerivation`)
  // BEFORE `ConditionsProvider::Open()`.
  [[nodiscard]] bool LoadPlugin(const std::string& so_path, std::string& error_out);

  [[nodiscard]] bool HasType(std::string_view condition_type) const;
  [[nodiscard]] std::shared_ptr<const IConditionCodec> FindCodec(
      std::string_view condition_type) const;
  [[nodiscard]] std::shared_ptr<const IConditionDerivation> FindDerivation(
      std::string_view derivation_id) const;

  [[nodiscard]] std::vector<ConditionTypeTraits> ListTypes() const;
  [[nodiscard]] std::vector<std::string> ListDerivationIds() const;

  // Deterministic O(1) CondSlotId mapping for registered condition types.
  [[nodiscard]] CondSlotId SlotForType(std::string_view condition_type) const;
  [[nodiscard]] std::string TypeForSlot(CondSlotId slot) const;

  // Verifies ADR-029 Gate 2 `epoch_dependencies` SHA-256 consistency against upstream payloads.
  [[nodiscard]] bool CheckEpochDependencies(
      std::string_view condition_type,
      const std::map<std::string, std::string>& active_upstream_shas,
      const std::map<std::string, std::string>& recorded_upstream_shas,
      std::string& error_out) const;

  [[nodiscard]] muon::component::ComponentRegistry<IConditionCodec>& CodecComponentRegistry() {
    return codec_components_;
  }
  [[nodiscard]] muon::component::ComponentRegistry<IConditionDerivation>&
  DerivationComponentRegistry() {
    return derivation_components_;
  }

 private:
  ConditionTypeRegistry();

  mutable std::mutex mu_{};
  std::unordered_map<std::string, std::shared_ptr<const IConditionCodec>> codecs_{};
  std::unordered_map<std::string, std::shared_ptr<const IConditionDerivation>> derivations_{};
  std::unordered_map<std::string, CondSlotId> type_to_slot_{};
  std::vector<std::string> slot_to_type_{};
  muon::component::ComponentRegistry<IConditionCodec> codec_components_{
      muon::component::ComponentKind::kConditionType};
  muon::component::ComponentRegistry<IConditionDerivation> derivation_components_{
      muon::component::ComponentKind::kConditionDerivation};
};

}  // namespace muon::conditions::v3
