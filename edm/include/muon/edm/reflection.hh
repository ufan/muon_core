#pragma once

#include <cstdint>
#include <limits>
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

template <typename T, typename Fn>
constexpr void ForEachReflectedField(Fn&& fn) {
  constexpr auto fields = T::reflect();
  constexpr std::size_t n = std::tuple_size_v<std::decay_t<decltype(fields)>>;
  detail::ForEachTupleImpl(fields, std::forward<Fn>(fn), std::make_index_sequence<n>{});
}

}  // namespace muon::edm
