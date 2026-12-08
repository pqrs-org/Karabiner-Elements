#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <nlohmann/json.hpp>
#include <optional>
#include <pqrs/hid.hpp>
#include <pqrs/hid/extra/nlohmann_json.hpp>
#include <pqrs/json.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace krbn::momentary_switch_event_details::impl {
//
// name and value pairs
//

template <typename Value>
using name_value_pair = std::pair<std::string_view, Value>;

template <typename Value, std::size_t N>
consteval auto make_name_value_map(const name_value_pair<Value> (&pairs)[N]) {
  // Sort a copy so reverse lookup still prefers the first name declared.
  auto map = std::to_array(pairs);
  std::ranges::sort(map, {}, &name_value_pair<Value>::first);
  return map;
}

template <typename T>
[[nodiscard]] inline auto find_pair(const T& name_value_pairs,
                                    pqrs::hid::usage::value_t usage) {
  return std::find_if(std::begin(name_value_pairs),
                      std::end(name_value_pairs),
                      [&](const auto& pair) {
                        return pair.second == usage;
                      });
}

template <typename T>
inline std::string make_name(const T& name_value_pairs,
                             pqrs::hid::usage::value_t usage) {
  auto it = find_pair(name_value_pairs, usage);
  if (it != std::end(name_value_pairs)) {
    return std::string(it->first);
  }

  return "unsupported";
}

template <typename Value, std::size_t N>
[[nodiscard]] constexpr std::optional<Value> find_value(
    const std::array<name_value_pair<Value>, N>& map,
    const std::string& name) noexcept {
  // Preserve the legacy C-string lookup for names containing a NUL.
  const std::string_view key(name.c_str());
  auto it = std::ranges::lower_bound(map, key, {}, &name_value_pair<Value>::first);
  if (it != map.end() && it->first == key) {
    return it->second;
  }

  return std::nullopt;
}

//
// json
//

template <typename T>
inline pqrs::hid::usage_pair make_usage_pair(const T& name_value_map,
                                             pqrs::hid::usage_page::value_t usage_page,
                                             const std::string& key,
                                             const nlohmann::json& json) {
  if (json.is_string()) {
    if (auto usage = find_value(name_value_map, json.get_ref<const std::string&>())) {
      return pqrs::hid::usage_pair(usage_page, *usage);
    } else {
      std::stringstream ss;
      ss << "unknown " << key << ": `" << pqrs::json::dump_for_error_message(json) << "`";
      throw pqrs::json::unmarshal_error(ss.str());
    }

  } else if (json.is_number()) {
    return pqrs::hid::usage_pair(usage_page, json.get<pqrs::hid::usage::value_t>());

  } else {
    std::stringstream ss;
    ss << "`" << key << "` must be string or number, but is `" << pqrs::json::dump_for_error_message(json) << "`";
    throw pqrs::json::unmarshal_error(ss.str());
  }
}
} // namespace krbn::momentary_switch_event_details::impl
