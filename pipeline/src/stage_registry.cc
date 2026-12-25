#include "muon/pipeline/stage.hh"
#include "muon/pipeline/stage_registry.hh"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <string>

#include "muon/conditions/v3/exposure.hh"
#include "muon/conditions/v3/registry.hh"

namespace muon::pipeline {

bool StageParamMap::Has(std::string_view key) const {
  return values_.find(std::string(key)) != values_.end();
}

std::string StageParamMap::GetString(std::string_view key,
                                     std::string_view fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end()) {
    return std::string(fallback);
  }
  return it->second;
}

double StageParamMap::GetDouble(std::string_view key, double fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const double v = std::strtod(it->second.c_str(), &endp);
  if (endp == it->second.c_str() || *endp != '\0') {
    return fallback;
  }
  return v;
}

std::int64_t StageParamMap::GetInt(std::string_view key, std::int64_t fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end() || it->second.empty()) {
    return fallback;
  }
  char* endp = nullptr;
  const long long v = std::strtoll(it->second.c_str(), &endp, 10);
  if (endp == it->second.c_str() || *endp != '\0') {
    return fallback;
  }
  return static_cast<std::int64_t>(v);
}

bool StageParamMap::GetBool(std::string_view key, bool fallback) const {
  const auto it = values_.find(std::string(key));
  if (it == values_.end()) {
    return fallback;
  }
  if (it->second == "true" || it->second == "1" || it->second == "yes") {
    return true;
  }
  if (it->second == "false" || it->second == "0" || it->second == "no") {
    return false;
  }
  return fallback;
}

bool IStage::Process(muon::edm::BatchFrame& /*frame*/,
                     StageExecContext& /*ctx*/,
                     std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support Process()";
  return false;
}

bool IStage::ProcessWindowed(const muon::edm::FrameLease& /*in_lease*/,
                             std::vector<muon::edm::FrameLease>& /*out_leases*/,
                             StageExecContext& /*ctx*/,
                             std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support ProcessWindowed()";
  return false;
}

bool IStage::FlushWindowed(std::vector<muon::edm::FrameLease>& /*out_leases*/,
                           StageExecContext& /*ctx*/,
                           std::string& /*error_out*/) {
  return true;
}

std::uint64_t IStage::ExtractJoinKey(const muon::edm::FrameLease& lease,
                                     std::size_t /*input_idx*/) const {
  return lease.batch_id();
}

bool IStage::ProcessJoin(const std::vector<muon::edm::FrameLease>& /*inputs*/,
                         muon::edm::FrameLease& /*out_lease*/,
                         StageExecContext& /*ctx*/,
                         std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support ProcessJoin()";
  return false;
}

bool IStage::Accumulate(const muon::edm::BatchFrame& /*frame*/,
                        StageExecContext& /*ctx*/,
                        std::string& error_out) {
  error_out = "Stage '" + Describe().type + "' does not support Accumulate()";
  return false;
}

bool IStage::FinalizeRun(muon::edm::FrameLease& /*out_lease*/,
                         StageExecContext& /*ctx*/,
                         std::string& /*error_out*/) {
  return true;
}

std::string ResolveEffectivePortTag(const StageConfig& cfg,
                                    const StageDescriptor& desc,
                                    std::string_view port_name) {
  const auto cfg_it = cfg.port_tags.find(std::string(port_name));
  if (cfg_it != cfg.port_tags.end() && !cfg_it->second.empty()) {
    return cfg_it->second;
  }
  for (const auto& p : desc.ports) {
    if (p.port == port_name) {
      return p.default_tag;
    }
  }
  return std::string(port_name);
}

muon::edm::SlotId ResolveConfiguredSlot(const StageConfig& cfg,
                                        const StageDescriptor& desc,
                                        std::string_view port_name,
                                        const muon::edm::BatchSchema& schema,
                                        bool required,
                                        std::string& error_out) {
  const std::string tag = ResolveEffectivePortTag(cfg, desc, port_name);
  const auto slot = schema.FindSlot(tag);
  if (slot == muon::edm::kInvalidSlotId) {
    if (required) {
      error_out = "Stage '" + cfg.id + "' (" + desc.type + ") missing column tag '" + tag +
                  "' for port '" + std::string(port_name) + "'";
    }
    return muon::edm::kInvalidSlotId;
  }
  for (const auto& p : desc.ports) {
    if (p.port == port_name && !p.type_name.empty()) {
      const auto* spec = schema.Spec(slot);
      if (spec != nullptr && spec->type_name != p.type_name) {
        error_out = "Stage '" + cfg.id + "' port '" + std::string(port_name) + "' expects '" +
                    p.type_name + "', got '" + spec->type_name + "' on tag '" + tag + "'";
        return muon::edm::kInvalidSlotId;
      }
    }
  }
  return slot;
}

StageRegistry& StageRegistry::Instance() {
  static StageRegistry instance;
  return instance;
}

void StageRegistry::Register(std::string type_name, StageFactory factory) {
  muon::component::ComponentMeta meta{};
  meta.kind = muon::component::ComponentKind::kPipelineStage;
  meta.type_id = type_name;
  meta.display_name = type_name;
  if (factory) {
    auto probe = factory();
    if (probe) {
      const auto desc = probe->Describe();
      if (meta.type_id.empty() && !desc.type.empty()) {
        meta.type_id = desc.type;
        meta.display_name = desc.type;
      }
      meta.category = NodeKindName(desc.kind);
      meta.description = desc.description;
      meta.param_schema = desc.param_schema;
      meta.ports.reserve(desc.ports.size());
      for (const auto& p : desc.ports) {
        meta.ports.push_back(muon::component::ComponentPortMeta{
            p.port, p.type_name, p.is_output ? "out" : "in", p.required});
      }
    }
  }
  (void)registry_.Register(std::move(meta), std::move(factory));
}

bool StageRegistry::HasStage(std::string_view type_name) const {
  return registry_.Has(type_name);
}

std::unique_ptr<IStage> StageRegistry::Create(std::string_view type_name) const {
  return registry_.Create(type_name);
}

std::vector<StageDescriptor> StageRegistry::ListDescriptors() const {
  const auto metas = registry_.ListMetadata();
  std::vector<StageDescriptor> out;
  out.reserve(metas.size());
  for (const auto& m : metas) {
    auto s = registry_.Create(m.type_id);
    if (s) {
      out.push_back(s->Describe());
    }
  }
  std::sort(out.begin(), out.end(), [](const StageDescriptor& a, const StageDescriptor& b) {
    return a.type < b.type;
  });
  return out;
}

bool StageRegistry::ValidateStageParams(
    std::string_view type_name,
    const StageParamMap& params,
    std::string_view subject_id,
    std::vector<muon::component::Diagnostic>& diagnostics_out) const {
  return registry_.ValidateStringMapParams(type_name, params.raw(), subject_id, diagnostics_out);
}

bool StageRegistry::LoadPlugin(const std::string& so_path, std::string& error_out) {
  muon::component::Diagnostic diag{};
  const bool ok = registry_.LoadPlugin(
      so_path,
      "MuonRegisterStages",
      /*allow_legacy_without_info=*/false,
      [this](void* sym) {
        auto reg_fn = reinterpret_cast<PluginRegisterFn>(sym);
        reg_fn(this);
      },
      diag);
  if (ok) {
    return true;
  }
  if (diag.code == "PLUGIN_KIND_MISMATCH") {
    std::string cond_err;
    if (muon::conditions::v3::ConditionTypeRegistry::Instance().LoadPlugin(so_path, cond_err)) {
      return true;
    }
    muon::component::Diagnostic acc_diag{};
    using RegisterAccFn = void (*)(muon::conditions::v3::AcceptanceModelRegistry*);
    if (muon::conditions::v3::AcceptanceModelRegistry::Instance().ComponentRegistry().LoadPlugin(
            so_path,
            "MuonRegisterAcceptanceModels",
            /*allow_legacy_without_info=*/false,
            [](void* sym) {
              auto fn = reinterpret_cast<RegisterAccFn>(sym);
              fn(&muon::conditions::v3::AcceptanceModelRegistry::Instance());
            },
            acc_diag)) {
      return true;
    }
    if (!cond_err.empty() && acc_diag.code == "PLUGIN_KIND_MISMATCH") {
      error_out = cond_err;
      return false;
    }
    if (!acc_diag.message.empty() && acc_diag.code != "PLUGIN_KIND_MISMATCH") {
      error_out = acc_diag.message;
      return false;
    }
  }
  error_out = diag.message;
  return false;
}

}  // namespace muon::pipeline
