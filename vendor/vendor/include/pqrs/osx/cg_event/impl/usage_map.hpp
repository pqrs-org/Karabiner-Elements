#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <pqrs/hid.hpp>

namespace pqrs::osx::cg_event::impl {
template <typename Value>
struct usage_mapping final {
  hid::usage::value_t usage;
  Value value;
};

template <typename Value, std::size_t N>
consteval auto make_usage_map(const usage_mapping<Value> (&entries)[N]) {
  auto map = std::to_array(entries);
  std::ranges::sort(map, {}, &usage_mapping<Value>::usage);
  return map;
}

template <typename Value, std::size_t N>
[[nodiscard]] constexpr std::optional<Value> find_mapped_value(
    const std::array<usage_mapping<Value>, N>& map,
    hid::usage::value_t usage) noexcept {
  auto it = std::ranges::lower_bound(map, usage, {}, &usage_mapping<Value>::usage);
  if (it != map.end() && it->usage == usage) {
    return it->value;
  }
  return std::nullopt;
}

template <typename Value, std::size_t N>
[[nodiscard]] constexpr std::optional<hid::usage::value_t> find_usage(
    const std::array<usage_mapping<Value>, N>& map,
    Value value) noexcept {
  // Iteration follows HID usage order, so aliases pick the lowest usage.
  auto it = std::ranges::find(map, value, &usage_mapping<Value>::value);
  if (it != map.end()) {
    return it->usage;
  }
  return std::nullopt;
}
} // namespace pqrs::osx::cg_event::impl
