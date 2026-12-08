#pragma once

#include "impl.hpp"
#include <cstdint>
#include <pqrs/osx/iokit_hid_value.hpp>
#include <spdlog/fmt/fmt.h>

namespace krbn::momentary_switch_event_details::apple_vendor_top_case_key_code {
constexpr impl::name_value_pair<pqrs::hid::usage::value_t> name_value_pairs[] = {
    {"keyboard_fn", pqrs::hid::usage::apple_vendor_top_case::keyboard_fn},
    {"brightness_up", pqrs::hid::usage::apple_vendor_top_case::brightness_up},
    {"brightness_down", pqrs::hid::usage::apple_vendor_top_case::brightness_down},
    {"video_mirror", pqrs::hid::usage::apple_vendor_top_case::video_mirror},
    {"illumination_toggle", pqrs::hid::usage::apple_vendor_top_case::illumination_toggle},
    {"illumination_up", pqrs::hid::usage::apple_vendor_top_case::illumination_up},
    {"illumination_down", pqrs::hid::usage::apple_vendor_top_case::illumination_down},
    // pqrs::hid::usage::apple_vendor_top_case::clamshell_latched
    // pqrs::hid::usage::apple_vendor_top_case::reserved_mouse_data
};

constexpr auto name_value_map = impl::make_name_value_map(name_value_pairs);

inline bool target(pqrs::hid::usage_page::value_t usage_page,
                   pqrs::hid::usage::value_t usage) {
  if (usage_page == pqrs::hid::usage_page::apple_vendor_top_case) {
    return impl::find_pair(name_value_pairs, usage) != std::end(name_value_pairs);
  }

  return false;
}

inline std::string make_name(pqrs::hid::usage::value_t usage) {
  return impl::make_name(name_value_pairs, usage);
}

inline pqrs::hid::usage_pair make_usage_pair(const std::string& key,
                                             const nlohmann::json& json) {
  return impl::make_usage_pair(name_value_map,
                               pqrs::hid::usage_page::apple_vendor_top_case,
                               key,
                               json);
}
} // namespace krbn::momentary_switch_event_details::apple_vendor_top_case_key_code
