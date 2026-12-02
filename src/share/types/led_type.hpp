#pragma once

#include <array>
#include <cstdint>
#include <pqrs/hid.hpp>

namespace krbn {
enum class led_type : uint32_t {
  caps_lock,
  num_lock,
  scroll_lock,
};

inline constexpr std::array<led_type, 3> all_led_types{
    led_type::caps_lock,
    led_type::num_lock,
    led_type::scroll_lock,
};

inline pqrs::hid::usage::value_t make_led_usage(led_type value) {
  switch (value) {
    case led_type::caps_lock:
      return pqrs::hid::usage::led::caps_lock;
    case led_type::num_lock:
      return pqrs::hid::usage::led::num_lock;
    case led_type::scroll_lock:
      return pqrs::hid::usage::led::scroll_lock;
  }

  return pqrs::hid::usage::led::undefined;
}
} // namespace krbn
