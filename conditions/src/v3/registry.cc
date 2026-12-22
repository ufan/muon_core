#include "muon/conditions/v3/registry.hh"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace muon::conditions::v3 {
namespace {

class ForwardingCodec final : public IConditionCodec {
 public:
  explicit ForwardingCodec(std::shared_ptr<const IConditionCodec> inner)
      : inner_(std::move(inner)) {}

  const ConditionTypeTraits& Traits() const noexcept override { return inner_->Traits(); }

  bool Validate(const ConditionDocument& doc, std::string& error_out) const override {
    return inner_->Validate(doc, error_out);
  }

  bool Compile(const ConditionDocument& doc,
               CompiledPayloadPtr& out,
               std::string& error_out) const override {
    return inner_->Compile(doc, out, error_out);
  }

  bool Decompile(const void* compiled_payload,
                 const ConditionMeta& meta,
                 ConditionDocument& out,
                 std::string& error_out) const override {
    return inner_->Decompile(compiled_payload, meta, out, error_out);
  }

  bool Interpolate(const void* lhs_compiled,
                   const void* rhs_compiled,
                   double alpha,
                   CompiledPayloadPtr& out,
                   std::string& error_out) const override {
    return inner_->Interpolate(lhs_compiled, rhs_compiled, alpha, out, error_out);
  }

  bool DiscreteStateEqual(const void* lhs_compiled,
                          const void* rhs_compiled) const noexcept override {
    return inner_->DiscreteStateEqual(lhs_compiled, rhs_compiled);
  }

  bool SummarizePayload(const ConditionDocument& doc,
                        ConditionSummary& out,
                        std::string& error_out) const override {
    return inner_->SummarizePayload(doc, out, error_out);
  }

  bool DiffPayloads(const ConditionDocument& lhs,
                    const ConditionDocument& rhs,
                    const DiffQueryOpts& opts,
                    ConditionDiffResult& out,
                    std::string& error_out) const override {
    return inner_->DiffPayloads(lhs, rhs, opts, out, error_out);
  }

 private:
  std::shared_ptr<const IConditionCodec> inner_;
};

class ForwardingDerivation final : public IConditionDerivation {
 public:
  explicit ForwardingDerivation(std::shared_ptr<const IConditionDerivation> inner)
      : inner_(std::move(inner)) {}

  std::string_view Id() const noexcept override { return inner_->Id(); }
  std::vector<std::string_view> InputTypes() const override { return inner_->InputTypes(); }
  bool Derive(const std::vector<const void*>& inputs_in_order,
              CompiledPayloadPtr& out,
              std::string& error_out) const override {
    return inner_->Derive(inputs_in_order, out, error_out);
  }

 private:
  std::shared_ptr<const IConditionDerivation> inner_;
};

using RegisterConditionsPluginFn = void (*)(ConditionTypeRegistry*);

}  // namespace

ConditionTypeRegistry::ConditionTypeRegistry() = default;

ConditionTypeRegistry& ConditionTypeRegistry::Instance() {
  static ConditionTypeRegistry instance;
  return instance;
}

bool ConditionTypeRegistry::RegisterCodec(std::shared_ptr<const IConditionCodec> codec) {
  if (!codec) {
    return false;
  }
  const auto& traits = codec->Traits();
  if (traits.condition_type.empty()) {
    return false;
  }

  muon::component::ComponentMeta meta{};
  meta.kind = muon::component::ComponentKind::kConditionType;
  meta.type_id = traits.condition_type;
  meta.display_name = traits.condition_type;
  meta.category = ToString(traits.lifecycle_class);
  meta.version = traits.schema_version;
  meta.param_schema.json_schema = traits.schema_json;

  if (!codec_components_.Register(
          std::move(meta),
          [codec]() -> std::unique_ptr<IConditionCodec> {
            return std::make_unique<ForwardingCodec>(codec);
          })) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mu_);
  const std::string key = traits.condition_type;
  if (type_to_slot_.find(key) == type_to_slot_.end()) {
    if (slot_to_type_.size() >= static_cast<std::size_t>(kInvalidCondSlotId)) {
      return false;
    }
    const CondSlotId slot = static_cast<CondSlotId>(slot_to_type_.size());
    slot_to_type_.push_back(key);
    type_to_slot_.emplace(key, slot);
  }
  codecs_[key] = std::move(codec);
  return true;
}

bool ConditionTypeRegistry::RegisterDerivation(
    std::shared_ptr<const IConditionDerivation> derivation) {
  if (!derivation || derivation->Id().empty()) {
    return false;
  }
  const std::string id(derivation->Id());

  muon::component::ComponentMeta meta{};
  meta.kind = muon::component::ComponentKind::kConditionDerivation;
  meta.type_id = id;
  meta.display_name = id;

  if (!derivation_components_.Register(
          std::move(meta),
          [derivation]() -> std::unique_ptr<IConditionDerivation> {
            return std::make_unique<ForwardingDerivation>(derivation);
          })) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mu_);
  derivations_[id] = std::move(derivation);
  return true;
}

bool ConditionTypeRegistry::LoadPlugin(const std::string& so_path, std::string& error_out) {
  error_out.clear();
  muon::component::Diagnostic diag{};
  auto invoke = [this](void* sym) {
    auto fn = reinterpret_cast<RegisterConditionsPluginFn>(sym);
    fn(this);
  };

  if (codec_components_.LoadPlugin(so_path, "MuonRegisterConditions", false, invoke, diag)) {
    return true;
  }
  if (diag.code == "PLUGIN_KIND_MISMATCH") {
    muon::component::Diagnostic diag2{};
    if (derivation_components_.LoadPlugin(so_path, "MuonRegisterConditions", false, invoke,
                                          diag2)) {
      return true;
    }
    error_out = diag2.message;
    return false;
  }
  error_out = diag.message;
  return false;
}

bool ConditionTypeRegistry::HasType(std::string_view condition_type) const {
  std::lock_guard<std::mutex> lock(mu_);
  return codecs_.find(std::string(condition_type)) != codecs_.end();
}

std::shared_ptr<const IConditionCodec> ConditionTypeRegistry::FindCodec(
    std::string_view condition_type) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = codecs_.find(std::string(condition_type));
  if (it == codecs_.end()) {
    return nullptr;
  }
  return it->second;
}

std::shared_ptr<const IConditionDerivation> ConditionTypeRegistry::FindDerivation(
    std::string_view derivation_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = derivations_.find(std::string(derivation_id));
  if (it == derivations_.end()) {
    return nullptr;
  }
  return it->second;
}

std::vector<ConditionTypeTraits> ConditionTypeRegistry::ListTypes() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<ConditionTypeTraits> out;
  out.reserve(codecs_.size());
  for (const auto& kv : codecs_) {
    out.push_back(kv.second->Traits());
  }
  std::sort(out.begin(), out.end(),
            [](const ConditionTypeTraits& a, const ConditionTypeTraits& b) {
              return a.condition_type < b.condition_type;
            });
  return out;
}

std::vector<std::string> ConditionTypeRegistry::ListDerivationIds() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  out.reserve(derivations_.size());
  for (const auto& kv : derivations_) {
    out.push_back(kv.first);
  }
  std::sort(out.begin(), out.end());
  return out;
}

CondSlotId ConditionTypeRegistry::SlotForType(std::string_view condition_type) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = type_to_slot_.find(std::string(condition_type));
  if (it == type_to_slot_.end()) {
    return kInvalidCondSlotId;
  }
  return it->second;
}

std::string ConditionTypeRegistry::TypeForSlot(CondSlotId slot) const {
  std::lock_guard<std::mutex> lock(mu_);
  if (slot == kInvalidCondSlotId || slot >= slot_to_type_.size()) {
    return {};
  }
  return slot_to_type_[slot];
}

bool ConditionTypeRegistry::CheckEpochDependencies(
    std::string_view condition_type,
    const std::map<std::string, std::string>& active_upstream_shas,
    const std::map<std::string, std::string>& recorded_upstream_shas,
    std::string& error_out) const {
  error_out.clear();
  const auto codec = FindCodec(condition_type);
  if (!codec) {
    error_out = "CheckEpochDependencies: unknown condition_type '" +
                std::string(condition_type) + "'";
    return false;
  }
  for (const auto& dep : codec->Traits().epoch_dependencies) {
    const auto rec_it = recorded_upstream_shas.find(dep);
    if (rec_it == recorded_upstream_shas.end() || rec_it->second.empty()) {
      error_out = "epoch dependency '" + dep + "' missing in recorded upstream_conditions for '" +
                  std::string(condition_type) + "'";
      return false;
    }
    const auto act_it = active_upstream_shas.find(dep);
    if (act_it == active_upstream_shas.end() || act_it->second.empty()) {
      error_out = "epoch dependency '" + dep + "' missing in active upstream conditions for '" +
                  std::string(condition_type) + "'";
      return false;
    }
    if (act_it->second != rec_it->second) {
      error_out = "epoch dependency mismatch on '" + dep + "' for '" +
                  std::string(condition_type) + "': active=" + act_it->second +
                  " != recorded=" + rec_it->second;
      return false;
    }
  }
  return true;
}

}  // namespace muon::conditions::v3
