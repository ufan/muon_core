#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

namespace muon::edm {

inline constexpr std::uint32_t kInvalidIndex = std::numeric_limits<std::uint32_t>::max();

// Strongly-typed pointer-free relation into another FlatTable<Target> (core:ADR-001).
template <typename TargetTag>
struct OneToOne {
  std::uint32_t index{kInvalidIndex};

  [[nodiscard]] constexpr bool valid() const noexcept { return index != kInvalidIndex; }
};

// Non-intrusive 1-to-many slice into an owning table's relation pool (core:ADR-001).
template <typename TargetTag>
struct OneToMany {
  std::uint32_t offset{0};
  std::uint32_t count{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return count == 0U; }
};

template <typename Class, typename MemberT>
struct Field {
  const char* name;
  MemberT Class::*ptr;
  bool is_relation{false};
};

template <typename Class, typename MemberT>
[[nodiscard]] constexpr Field<Class, MemberT> MakeField(const char* name,
                                                        MemberT Class::*ptr) noexcept {
  return Field<Class, MemberT>{name, ptr, false};
}

template <typename Class, typename MemberT>
[[nodiscard]] constexpr Field<Class, MemberT> MakeRelField(const char* name,
                                                           MemberT Class::*ptr) noexcept {
  return Field<Class, MemberT>{name, ptr, true};
}

namespace detail {

template <typename Tuple, typename Fn, std::size_t... Is>
constexpr void ForEachTupleImpl(const Tuple& tup, Fn&& fn, std::index_sequence<Is...>) {
  (fn(std::get<Is>(tup)), ...);
}

}  // namespace detail

template <typename T>
struct IsOneToOne : std::false_type {};

template <typename TargetTag>
struct IsOneToOne<OneToOne<TargetTag>> : std::true_type {};

template <typename T>
struct IsOneToMany : std::false_type {};

template <typename TargetTag>
struct IsOneToMany<OneToMany<TargetTag>> : std::true_type {};

// Visitor interface for zero-dependency reflective column inspection (JSON, MCAP, DQM).
class ReflectedRowVisitor {
 public:
  virtual ~ReflectedRowVisitor() = default;

  virtual void BeginRow(std::size_t row_index) = 0;
  virtual void VisitBool(const char* name, bool value) = 0;
  virtual void VisitChar(const char* name, char value) = 0;
  virtual void VisitInt64(const char* name, std::int64_t value) = 0;
  virtual void VisitUint64(const char* name, std::uint64_t value) = 0;
  virtual void VisitDouble(const char* name, double value) = 0;
  virtual void VisitString(const char* name, std::string_view value) = 0;
  virtual void VisitOneToOne(const char* name, std::uint32_t index) = 0;
  virtual void VisitOneToMany(const char* name, std::uint32_t offset, std::uint32_t count) = 0;
  virtual void EndRow(std::size_t row_index) = 0;
};

template <typename MemberT>
inline void VisitReflectedValue(const char* name,
                                const MemberT& value,
                                ReflectedRowVisitor& visitor) {
  using T = std::decay_t<MemberT>;
  if constexpr (std::is_same_v<T, bool>) {
    visitor.VisitBool(name, value);
  } else if constexpr (std::is_same_v<T, char>) {
    visitor.VisitChar(name, value);
  } else if constexpr (std::is_same_v<T, std::string>) {
    visitor.VisitString(name, value);
  } else if constexpr (std::is_same_v<T, std::string_view>) {
    visitor.VisitString(name, value);
  } else if constexpr (IsOneToOne<T>::value) {
    visitor.VisitOneToOne(name, value.index);
  } else if constexpr (IsOneToMany<T>::value) {
    visitor.VisitOneToMany(name, value.offset, value.count);
  } else if constexpr (std::is_floating_point_v<T>) {
    visitor.VisitDouble(name, static_cast<double>(value));
  } else if constexpr (std::is_signed_v<T>) {
    visitor.VisitInt64(name, static_cast<std::int64_t>(value));
  } else if constexpr (std::is_unsigned_v<T>) {
    visitor.VisitUint64(name, static_cast<std::uint64_t>(value));
  } else if constexpr (std::is_enum_v<T>) {
    using Under = std::underlying_type_t<T>;
    if constexpr (std::is_signed_v<Under>) {
      visitor.VisitInt64(name, static_cast<std::int64_t>(value));
    } else {
      visitor.VisitUint64(name, static_cast<std::uint64_t>(value));
    }
  }
}

template <typename T, typename Fn>
constexpr void ForEachReflectedField(Fn&& fn) {
  constexpr auto fields = T::reflect();
  constexpr std::size_t n = std::tuple_size_v<std::decay_t<decltype(fields)>>;
  detail::ForEachTupleImpl(fields, std::forward<Fn>(fn), std::make_index_sequence<n>{});
}

}  // namespace muon::edm
