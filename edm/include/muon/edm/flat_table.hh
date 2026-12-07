#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <vector>

#include "muon/edm/reflection.hh"

namespace muon::edm {

template <typename T>
struct RowSlice {
  const T* data{nullptr};
  std::size_t size{0};

  [[nodiscard]] const T* begin() const noexcept { return data; }
  [[nodiscard]] const T* end() const noexcept { return data + size; }
  [[nodiscard]] bool empty() const noexcept { return size == 0U; }
  [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return data[idx]; }
};

// Type-erased column slot stored inside BatchFrame (core:ADR-001).
class ITableColumn {
 public:
  virtual ~ITableColumn() = default;

  [[nodiscard]] virtual std::string_view type_name() const noexcept = 0;
  [[nodiscard]] virtual std::type_index type_id() const noexcept = 0;
  virtual void ClearKeepCapacity() noexcept = 0;
  [[nodiscard]] virtual std::size_t RowCount() const noexcept = 0;
  [[nodiscard]] virtual std::size_t EventCount() const noexcept = 0;
  [[nodiscard]] virtual std::size_t ByteSizeEstimate() const noexcept = 0;
  [[nodiscard]] virtual bool SerializeBinary(std::vector<std::byte>& out) const = 0;
  [[nodiscard]] virtual bool DeserializeBinary(const std::byte* data,
                                               std::size_t size,
                                               std::size_t& consumed) = 0;
  virtual void VisitRows(std::size_t max_rows, ReflectedRowVisitor& visitor) const = 0;
};

namespace detail {

inline void AppendU32(std::vector<std::byte>& out, std::uint32_t v) {
  const std::size_t off = out.size();
  out.resize(off + sizeof(v));
  std::memcpy(out.data() + off, &v, sizeof(v));
}

inline bool ReadU32(const std::byte* data,
                    std::size_t size,
                    std::size_t& pos,
                    std::uint32_t& v) noexcept {
  if (pos + sizeof(v) > size) {
    return false;
  }
  std::memcpy(&v, data + pos, sizeof(v));
  pos += sizeof(v);
  return true;
}

template <typename FieldT>
inline void WriteBinaryField(std::vector<std::byte>& out, const FieldT& val) {
  if constexpr (std::is_same_v<FieldT, std::string>) {
    const std::uint32_t len = static_cast<std::uint32_t>(val.size());
    AppendU32(out, len);
    if (len > 0U) {
      const std::size_t off = out.size();
      out.resize(off + len);
      std::memcpy(out.data() + off, val.data(), len);
    }
  } else {
    static_assert(std::is_trivially_copyable_v<FieldT>,
                  "Reflected EDM field must be trivially copyable or std::string");
    const std::size_t off = out.size();
    out.resize(off + sizeof(FieldT));
    std::memcpy(out.data() + off, &val, sizeof(FieldT));
  }
}

template <typename FieldT>
inline bool ReadBinaryField(const std::byte* data,
                            std::size_t size,
                            std::size_t& pos,
                            FieldT& val) {
  if constexpr (std::is_same_v<FieldT, std::string>) {
    std::uint32_t len = 0;
    if (!ReadU32(data, size, pos, len) || pos + len > size) {
      return false;
    }
    val.assign(reinterpret_cast<const char*>(data + pos), len);
    pos += len;
    return true;
  } else {
    static_assert(std::is_trivially_copyable_v<FieldT>,
                  "Reflected EDM field must be trivially copyable or std::string");
    if (pos + sizeof(FieldT) > size) {
      return false;
    }
    std::memcpy(&val, data + pos, sizeof(FieldT));
    pos += sizeof(FieldT);
    return true;
  }
}

}  // namespace detail

// Contiguous SoA-compatible flat table with CSR event partitioning, relation pool,
// and variable-length byte pool (core:ADR-001). Never shrinks buffers on clear_keep_capacity().
template <typename T>
class FlatTable final : public ITableColumn {
 public:
  using row_type = T;

  FlatTable() { event_offsets_.push_back(0U); }

  static constexpr std::string_view StaticTypeName() noexcept { return T::kTypeName; }

  [[nodiscard]] std::string_view type_name() const noexcept override { return T::kTypeName; }
  [[nodiscard]] std::type_index type_id() const noexcept override {
    return std::type_index(typeid(T));
  }

  void clear_keep_capacity() noexcept {
    rows_.clear();
    event_offsets_.clear();
    event_offsets_.push_back(0U);
    relation_pool_.clear();
    byte_pool_.clear();
    in_event_ = false;
  }

  void ClearKeepCapacity() noexcept override { clear_keep_capacity(); }

  void reserve(std::size_t n_rows, std::size_t n_events = 0) {
    rows_.reserve(n_rows);
    if (n_events > 0U) {
      event_offsets_.reserve(n_events + 1U);
    }
  }

  std::size_t push_back(const T& row) {
    const std::size_t idx = rows_.size();
    rows_.push_back(row);
    if (!in_event_) {
      event_offsets_.back() = static_cast<std::uint32_t>(rows_.size());
    }
    return idx;
  }

  std::size_t push_back(T&& row) {
    const std::size_t idx = rows_.size();
    rows_.push_back(std::move(row));
    if (!in_event_) {
      event_offsets_.back() = static_cast<std::uint32_t>(rows_.size());
    }
    return idx;
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    rows_.emplace_back(std::forward<Args>(args)...);
    if (!in_event_) {
      event_offsets_.back() = static_cast<std::uint32_t>(rows_.size());
    }
    return rows_.back();
  }

  // CSR event partitioning helpers.
  void begin_event() {
    if (in_event_) {
      end_event();
    }
    if (event_offsets_.empty()) {
      event_offsets_.push_back(0U);
    }
    in_event_ = true;
  }

  void end_event() {
    if (in_event_) {
      event_offsets_.push_back(static_cast<std::uint32_t>(rows_.size()));
      in_event_ = false;
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return rows_.size(); }
  [[nodiscard]] bool empty() const noexcept { return rows_.empty(); }
  [[nodiscard]] std::size_t RowCount() const noexcept override { return rows_.size(); }
  [[nodiscard]] std::size_t EventCount() const noexcept override {
    return (event_offsets_.size() > 1U) ? (event_offsets_.size() - 1U) : 0U;
  }

  [[nodiscard]] RowSlice<T> event_slice(std::size_t event_idx) const noexcept {
    if (event_idx + 1U >= event_offsets_.size()) {
      return {};
    }
    const std::uint32_t begin_i = event_offsets_[event_idx];
    const std::uint32_t end_i = event_offsets_[event_idx + 1U];
    if (end_i <= begin_i || end_i > rows_.size()) {
      return {};
    }
    return RowSlice<T>{rows_.data() + begin_i, static_cast<std::size_t>(end_i - begin_i)};
  }

  [[nodiscard]] std::vector<T>& rows() noexcept { return rows_; }
  [[nodiscard]] const std::vector<T>& rows() const noexcept { return rows_; }
  [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return rows_[idx]; }
  [[nodiscard]] T& operator[](std::size_t idx) noexcept { return rows_[idx]; }

  [[nodiscard]] std::vector<std::uint32_t>& relation_pool() noexcept { return relation_pool_; }
  [[nodiscard]] const std::vector<std::uint32_t>& relation_pool() const noexcept {
    return relation_pool_;
  }

  [[nodiscard]] std::vector<std::byte>& byte_pool() noexcept { return byte_pool_; }
  [[nodiscard]] const std::vector<std::byte>& byte_pool() const noexcept { return byte_pool_; }

  std::pair<std::uint32_t, std::uint32_t> append_bytes(const std::byte* data, std::size_t len) {
    const std::uint32_t off = static_cast<std::uint32_t>(byte_pool_.size());
    if (data != nullptr && len > 0U) {
      byte_pool_.insert(byte_pool_.end(), data, data + len);
    }
    return {off, static_cast<std::uint32_t>(len)};
  }

  [[nodiscard]] const std::byte* bytes_at(std::uint32_t offset, std::uint32_t len) const noexcept {
    if (static_cast<std::size_t>(offset) + static_cast<std::size_t>(len) > byte_pool_.size()) {
      return nullptr;
    }
    return byte_pool_.data() + offset;
  }

  [[nodiscard]] std::size_t ByteSizeEstimate() const noexcept override {
    return rows_.size() * sizeof(T) + event_offsets_.size() * sizeof(std::uint32_t) +
           relation_pool_.size() * sizeof(std::uint32_t) + byte_pool_.size();
  }

  bool SerializeBinary(std::vector<std::byte>& out) const override {
    detail::AppendU32(out, static_cast<std::uint32_t>(rows_.size()));
    detail::AppendU32(out, static_cast<std::uint32_t>(event_offsets_.size()));
    detail::AppendU32(out, static_cast<std::uint32_t>(relation_pool_.size()));
    detail::AppendU32(out, static_cast<std::uint32_t>(byte_pool_.size()));

    for (std::uint32_t v : event_offsets_) {
      detail::AppendU32(out, v);
    }
    for (std::uint32_t v : relation_pool_) {
      detail::AppendU32(out, v);
    }
    if (!byte_pool_.empty()) {
      const std::size_t off = out.size();
      out.resize(off + byte_pool_.size());
      std::memcpy(out.data() + off, byte_pool_.data(), byte_pool_.size());
    }
    for (const auto& row : rows_) {
      ForEachReflectedField<T>([&](const auto& field) {
        detail::WriteBinaryField(out, row.*(field.ptr));
      });
    }
    return true;
  }

  bool DeserializeBinary(const std::byte* data,
                         std::size_t size,
                         std::size_t& consumed) override {
    clear_keep_capacity();
    std::size_t pos = 0;
    std::uint32_t n_rows = 0;
    std::uint32_t n_offs = 0;
    std::uint32_t n_rels = 0;
    std::uint32_t n_bytes = 0;
    if (!detail::ReadU32(data, size, pos, n_rows) ||
        !detail::ReadU32(data, size, pos, n_offs) ||
        !detail::ReadU32(data, size, pos, n_rels) ||
        !detail::ReadU32(data, size, pos, n_bytes)) {
      return false;
    }

    if (n_offs == 0U ||
        pos + static_cast<std::size_t>(n_offs) * sizeof(std::uint32_t) > size) {
      return false;
    }
    event_offsets_.resize(n_offs);
    for (std::uint32_t i = 0; i < n_offs; ++i) {
      if (!detail::ReadU32(data, size, pos, event_offsets_[i])) {
        return false;
      }
    }

    if (pos + static_cast<std::size_t>(n_rels) * sizeof(std::uint32_t) > size) {
      return false;
    }
    relation_pool_.resize(n_rels);
    for (std::uint32_t i = 0; i < n_rels; ++i) {
      if (!detail::ReadU32(data, size, pos, relation_pool_[i])) {
        return false;
      }
    }

    if (pos + static_cast<std::size_t>(n_bytes) > size) {
      return false;
    }
    byte_pool_.resize(n_bytes);
    if (n_bytes > 0U) {
      std::memcpy(byte_pool_.data(), data + pos, n_bytes);
      pos += n_bytes;
    }

    rows_.resize(n_rows);
    for (std::uint32_t r = 0; r < n_rows; ++r) {
      bool ok = true;
      ForEachReflectedField<T>([&](const auto& field) {
        if (ok) {
          ok = detail::ReadBinaryField(data, size, pos, rows_[r].*(field.ptr));
        }
      });
      if (!ok) {
        clear_keep_capacity();
        return false;
      }
    }
    consumed = pos;
    return true;
  }

  void VisitRows(std::size_t max_rows, ReflectedRowVisitor& visitor) const override {
    const std::size_t count = std::min(rows_.size(), max_rows);
    for (std::size_t r = 0; r < count; ++r) {
      visitor.BeginRow(r);
      ForEachReflectedField<T>([&](const auto& field) {
        VisitReflectedValue(field.name, rows_[r].*(field.ptr), visitor);
      });
      visitor.EndRow(r);
    }
  }

 private:
  std::vector<T> rows_{};
  std::vector<std::uint32_t> event_offsets_{};
  std::vector<std::uint32_t> relation_pool_{};
  std::vector<std::byte> byte_pool_{};
  bool in_event_{false};
};

}  // namespace muon::edm
