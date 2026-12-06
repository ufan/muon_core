#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "muon/edm/flat_table.hh"

namespace muon::edm {

using SlotId = std::uint32_t;
inline constexpr SlotId kInvalidSlotId = std::numeric_limits<SlotId>::max();

struct ColumnSpec {
  SlotId slot{kInvalidSlotId};
  std::string tag{};
  std::string type_name{};
  std::string owner_stage{};
};

// Registry mapping column type names (built-in + plugin-defined) to table factories.
class ColumnSchemaRegistry {
 public:
  using ColumnFactory = std::function<std::unique_ptr<ITableColumn>()>;

  static ColumnSchemaRegistry& Instance();

  template <typename RowT>
  void Register(std::string_view type_name = RowT::kTypeName) {
    RegisterFactory(std::string(type_name), []() {
      return std::make_unique<FlatTable<RowT>>();
    });
  }

  void RegisterFactory(std::string type_name, ColumnFactory factory);
  [[nodiscard]] bool HasType(std::string_view type_name) const;
  [[nodiscard]] std::unique_ptr<ITableColumn> CreateColumn(std::string_view type_name) const;
  [[nodiscard]] std::vector<std::string> RegisteredTypes() const;

 private:
  ColumnSchemaRegistry() = default;

  mutable std::mutex mu_;
  std::unordered_map<std::string, ColumnFactory> factories_;
};

// Fixed startup-resolved schema mapping named collection tags ("raw.bytes", "digis.raw", ...)
// to integer SlotIds before graph execution (0 runtime string lookups).
class BatchSchema {
 public:
  BatchSchema() = default;

  // Declares or validates a named column tag -> type_name mapping.
  // Returns the assigned integer SlotId or kInvalidSlotId on type mismatch.
  [[nodiscard]] SlotId DeclareColumn(std::string_view tag,
                                     std::string_view type_name,
                                     std::string_view owner_stage = {},
                                     std::string* error_out = nullptr);

  // Assigns or verifies the single writer stage owning `tag`.
  [[nodiscard]] bool ClaimWriter(std::string_view tag,
                                 std::string_view writer_stage,
                                 std::string* error_out = nullptr);

  [[nodiscard]] SlotId FindSlot(std::string_view tag) const noexcept;
  [[nodiscard]] const ColumnSpec* Spec(SlotId id) const noexcept;
  [[nodiscard]] std::size_t size() const noexcept { return specs_.size(); }
  [[nodiscard]] const std::vector<ColumnSpec>& specs() const noexcept { return specs_; }

 private:
  std::vector<ColumnSpec> specs_{};
  std::unordered_map<std::string, SlotId> tag_to_slot_{};
};

// Ensures all built-in EDM column types are registered in ColumnSchemaRegistry.
void RegisterBuiltinEdmColumns();

}  // namespace muon::edm
