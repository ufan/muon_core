#include "muon/edm/column_schema.hh"

#include <algorithm>
#include <mutex>

#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/tpc_edm.hh"

namespace muon::edm {

ColumnSchemaRegistry& ColumnSchemaRegistry::Instance() {
  static ColumnSchemaRegistry instance;
  return instance;
}

void ColumnSchemaRegistry::RegisterFactory(std::string type_name, ColumnFactory factory) {
  std::lock_guard<std::mutex> lock(mu_);
  factories_[std::move(type_name)] = std::move(factory);
}

bool ColumnSchemaRegistry::HasType(std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  return factories_.find(std::string(type_name)) != factories_.end();
}

std::unique_ptr<ITableColumn> ColumnSchemaRegistry::CreateColumn(
    std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = factories_.find(std::string(type_name));
  if (it == factories_.end() || !it->second) {
    return nullptr;
  }
  return it->second();
}

std::vector<std::string> ColumnSchemaRegistry::RegisteredTypes() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  out.reserve(factories_.size());
  for (const auto& kv : factories_) {
    out.push_back(kv.first);
  }
  std::sort(out.begin(), out.end());
  return out;
}

SlotId BatchSchema::DeclareColumn(std::string_view tag,
                                  std::string_view type_name,
                                  std::string_view owner_stage,
                                  std::string* error_out) {
  const std::string tag_str(tag);
  const auto it = tag_to_slot_.find(tag_str);
  if (it != tag_to_slot_.end()) {
    const auto& existing = specs_[it->second];
    if (!type_name.empty() && existing.type_name != type_name) {
      if (error_out) {
        *error_out = "Column '" + tag_str + "' type conflict: declared '" + existing.type_name +
                     "' vs '" + std::string(type_name) + "'";
      }
      return kInvalidSlotId;
    }
    if (!owner_stage.empty() && !specs_[it->second].owner_stage.empty() &&
        specs_[it->second].owner_stage != owner_stage) {
      if (error_out) {
        *error_out = "Column '" + tag_str + "' already owned by stage '" +
                     specs_[it->second].owner_stage + "', cannot reassign to '" +
                     std::string(owner_stage) + "'";
      }
      return kInvalidSlotId;
    }
    if (specs_[it->second].owner_stage.empty() && !owner_stage.empty()) {
      specs_[it->second].owner_stage = std::string(owner_stage);
    }
    return it->second;
  }

  const SlotId id = static_cast<SlotId>(specs_.size());
  ColumnSpec spec;
  spec.slot = id;
  spec.tag = tag_str;
  spec.type_name = std::string(type_name);
  spec.owner_stage = std::string(owner_stage);
  specs_.push_back(std::move(spec));
  tag_to_slot_.emplace(tag_str, id);
  return id;
}

bool BatchSchema::ClaimWriter(std::string_view tag,
                              std::string_view writer_stage,
                              std::string* error_out) {
  const auto it = tag_to_slot_.find(std::string(tag));
  if (it == tag_to_slot_.end()) {
    if (error_out) {
      *error_out = "Cannot claim undeclared column '" + std::string(tag) + "'";
    }
    return false;
  }
  auto& spec = specs_[it->second];
  if (!spec.owner_stage.empty() && spec.owner_stage != writer_stage) {
    if (error_out) {
      *error_out = "Multiple writers for column '" + spec.tag + "': '" + spec.owner_stage +
                   "' and '" + std::string(writer_stage) + "'";
    }
    return false;
  }
  spec.owner_stage = std::string(writer_stage);
  return true;
}

SlotId BatchSchema::FindSlot(std::string_view tag) const noexcept {
  const auto it = tag_to_slot_.find(std::string(tag));
  if (it == tag_to_slot_.end()) {
    return kInvalidSlotId;
  }
  return it->second;
}

const ColumnSpec* BatchSchema::Spec(SlotId id) const noexcept {
  if (id >= specs_.size()) {
    return nullptr;
  }
  return &specs_[id];
}

void RegisterBuiltinEdmColumns() {
  static std::once_flag once;
  std::call_once(once, []() {
    auto& reg = ColumnSchemaRegistry::Instance();
    reg.Register<RawBytesSlice>();
    reg.Register<Fx3FrameRef>();
    reg.Register<RawDigi>();
    reg.Register<ChipDiag>();
    reg.Register<WaveformDigi>();
    reg.Register<CalibDigi>();
    reg.Register<StripHit>();
    reg.Register<Cluster1D>();
    reg.Register<TpcHit3D>();
    reg.Register<SpacePoint>();
    reg.Register<AuxSensorSample>();
    reg.Register<FusedEvent>();
    reg.Register<VoxelCell>();
    reg.Register<EventHeader>();
    reg.Register<Track>();
    reg.Register<RunExposure>();
  });
}

}  // namespace muon::edm
