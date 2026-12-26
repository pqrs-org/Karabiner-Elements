#pragma once

// Some ELECOM trackballs drive buttons in padding or in bits with no corresponding
// button usage. macOS creates no IOHIDElement for those buttons, so they have to
// be recovered from the raw input report.

#include "hid_report_only_events/report_handler.hpp"
#include "types/device_identifiers.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <pqrs/hid.hpp>
#include <span>
#include <vector>

namespace krbn::hid_report_only_events::elecom::trackball {
struct configuration final {
  uint8_t report_id;
  size_t buttons_bit_offset;
  size_t button_count;
  uint8_t first_button;
};

namespace details {
[[nodiscard]] inline bool same_collection_path(
    const pqrs::hid::report_descriptor::report_field& a,
    const pqrs::hid::report_descriptor::report_field& b) noexcept {
  const auto& a_path = a.get_collection_path();
  const auto& b_path = b.get_collection_path();

  if (a_path.size() != b_path.size()) {
    return false;
  }

  for (size_t i = 0; i < a_path.size(); ++i) {
    if (a_path[i].get_type() != b_path[i].get_type() ||
        a_path[i].get_usage() != b_path[i].get_usage()) {
      return false;
    }
  }

  return true;
}

[[nodiscard]] inline bool in_mouse_pointer_collection(
    const pqrs::hid::report_descriptor::report_field& field) noexcept {
  const auto& path = field.get_collection_path();

  if (path.size() < 2 ||
      !path[0].get_usage() ||
      !path[1].get_usage()) {
    return false;
  }

  return path[0].get_usage()->get_usage_page() == pqrs::hid::usage_page::generic_desktop &&
         path[0].get_usage()->get_usage() == pqrs::hid::usage::generic_desktop::mouse &&
         path[1].get_usage()->get_usage_page() == pqrs::hid::usage_page::generic_desktop &&
         path[1].get_usage()->get_usage() == pqrs::hid::usage::generic_desktop::pointer;
}
} // namespace details

[[nodiscard]] inline bool is_target_device(
    const device_identifiers& identifiers) noexcept {
  auto product_id = identifiers.get_product_id();

  return identifiers.get_is_pointing_device() &&
         identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(0x056e) && // Elecom Co., Ltd.
         (product_id == pqrs::hid::product_id::value_t(0x00fe) ||                // M-DT1URBK or M-DT2URBK DEFT TrackBall
          product_id == pqrs::hid::product_id::value_t(0x010c) ||                // M-HT1URBK HUGE Optical TrackBall
          product_id == pqrs::hid::product_id::value_t(0x010d) ||                // M-HT1DRBK HUGE Wireless Optical TrackBall
          product_id == pqrs::hid::product_id::value_t(0x011c) ||                // M-HT1DRBK HUGE Wireless Optical TrackBall (new)
          product_id == pqrs::hid::product_id::value_t(0x018e) ||                // M-XT4DR EX-G Wireless TrackBall
          product_id == pqrs::hid::product_id::value_t(0x01aa) ||                // M-HT1MRBK HUGE PLUS TrackBall
          product_id == pqrs::hid::product_id::value_t(0x01ab) ||                // M-HT1MRBK HUGE PLUS TrackBall
          product_id == pqrs::hid::product_id::value_t(0x01ac));                 // M-HT1MRBK HUGE PLUS TrackBall
}

// Return the raw-report layout only when both the device id and the descriptor's
// semantic structure match the known quirk. A changed descriptor must fall back to
// macOS rather than risk emitting duplicate or incorrectly numbered buttons.
[[nodiscard]] inline std::optional<configuration> find_configuration(
    const device_identifiers& identifiers,
    std::span<const uint8_t> report_descriptor) {
  if (!is_target_device(identifiers)) {
    return std::nullopt;
  }

  auto parse_result = pqrs::hid::report_descriptor::parse(report_descriptor);
  if (!parse_result) {
    return std::nullopt;
  }

  const auto& fields = parse_result->get_descriptor().get_report_fields();
  using flag = pqrs::hid::report_descriptor::report_field_flag;
  const bool is_xt4dr = identifiers.get_product_id() == pqrs::hid::product_id::value_t(0x018e);

  for (size_t i = 0; i + 1 < fields.size(); ++i) {
    const auto& buttons = fields[i];
    const auto& padding = fields[i + 1];

    // Both layouts declare usages for buttons 1-5 only.
    if (buttons.get_report_type() != pqrs::hid::report_descriptor::report_type::input ||
        buttons.has_flag(flag::constant) ||
        !buttons.has_flag(flag::variable) ||
        buttons.has_flag(flag::relative) ||
        buttons.get_usage_page() != pqrs::hid::usage_page::button ||
        buttons.get_size_bits() != 1 ||
        buttons.get_count() != (is_xt4dr ? 8u : 5u) ||
        buttons.get_logical_minimum() != 0 ||
        buttons.get_logical_maximum() != 1 ||
        !buttons.get_usage_minimum() ||
        !buttons.get_usage_maximum() ||
        buttons.get_usage_minimum()->get_usage_page() != pqrs::hid::usage_page::button ||
        buttons.get_usage_minimum()->get_usage() != pqrs::hid::usage::value_t(1) ||
        buttons.get_usage_maximum()->get_usage_page() != pqrs::hid::usage_page::button ||
        buttons.get_usage_maximum()->get_usage() != pqrs::hid::usage::value_t(5) ||
        buttons.get_bit_offset() % 8 != 0 ||
        !details::in_mouse_pointer_collection(buttons)) {
      continue;
    }

    if (padding.get_report_type() != buttons.get_report_type() ||
        padding.get_report_id() != buttons.get_report_id() ||
        !padding.has_flag(flag::constant) ||
        padding.get_bit_offset() != buttons.get_bit_offset() + buttons.get_count() ||
        !padding.get_usages().empty() ||
        !padding.get_usage_sets().empty() ||
        padding.get_usage_minimum() ||
        padding.get_usage_maximum() ||
        !details::same_collection_path(buttons, padding)) {
      continue;
    }

    auto report_id = type_safe::get(buttons.get_report_id());
    if (is_xt4dr) {
      // EX-G sends eight data bits followed by a zero-width constant field.
      // Only bit 5 of the first payload byte is an additional physical button.
      if (report_id != 1 ||
          buttons.get_bit_offset() != 0 ||
          !buttons.get_usages().empty() ||
          !buttons.get_usage_sets().empty() ||
          padding.get_size_bits() != 0 ||
          padding.get_count() != 1) {
        continue;
      }

      return configuration{
          .report_id = 1,
          .buttons_bit_offset = 8 + 5, // Leading report ID byte, then five standard buttons.
          .button_count = 1,
          .first_button = 6,
      };
    }

    auto padding_size_bits = static_cast<uint64_t>(padding.get_size_bits());
    auto padding_count = static_cast<uint64_t>(padding.get_count());
    if (padding_count != 0 &&
        padding_size_bits > std::numeric_limits<uint64_t>::max() / padding_count) {
      continue;
    }
    auto padding_bit_count = padding_size_bits * padding_count;
    auto first_button = static_cast<uint64_t>(type_safe::get(buttons.get_usage_maximum()->get_usage())) + 1;
    if (report_id < 0 ||
        report_id > 255 ||
        padding_bit_count == 0 ||
        padding_bit_count > std::numeric_limits<size_t>::max() ||
        first_button > std::numeric_limits<uint8_t>::max() ||
        padding_bit_count > std::numeric_limits<uint8_t>::max() - first_button + 1) {
      continue;
    }

    // IOHIDDeviceRegisterInputReportCallback includes a leading report ID byte
    // when the descriptor uses report IDs.
    auto buttons_bit_offset = padding.get_bit_offset();
    if (report_id != 0) {
      if (buttons_bit_offset > std::numeric_limits<size_t>::max() - 8) {
        continue;
      }
      buttons_bit_offset += 8;
    }

    auto button_count = static_cast<size_t>(padding_bit_count);
    if (button_count > std::numeric_limits<size_t>::max() - buttons_bit_offset) {
      continue;
    }

    return configuration{
        .report_id = static_cast<uint8_t>(report_id),
        .buttons_bit_offset = buttons_bit_offset,
        .button_count = button_count,
        .first_button = static_cast<uint8_t>(first_button),
    };
  }

  return std::nullopt;
}

class handler final : public krbn::hid_report_only_events::report_handler {
public:
  explicit handler(const configuration& configuration)
      : configuration_(configuration),
        last_buttons_(configuration.button_count, 0) {
  }

  [[nodiscard]] bool should_accept_report(
      uint32_t report_id,
      std::span<const uint8_t> report) override {
    if (report_id != configuration_.report_id ||
        configuration_.button_count == 0 ||
        configuration_.button_count - 1 >
            std::numeric_limits<size_t>::max() - configuration_.buttons_bit_offset) {
      return false;
    }

    auto last_bit_offset = configuration_.buttons_bit_offset +
                           configuration_.button_count - 1;
    return last_bit_offset / 8 < report.size();
  }

  [[nodiscard]] std::vector<pqrs::osx::iokit_hid_value> handle(
      uint32_t report_id,
      std::span<const uint8_t> report,
      pqrs::osx::chrono::absolute_time_point time_stamp) override {
    std::vector<pqrs::osx::iokit_hid_value> result;

    for (size_t i = 0; i < configuration_.button_count; ++i) {
      auto bit_offset = configuration_.buttons_bit_offset + i;
      auto mask = static_cast<uint8_t>(1u << (bit_offset % 8));
      auto pressed = (report[bit_offset / 8] & mask) != 0;

      if (pressed != (last_buttons_[i] != 0)) {
        result.emplace_back(
            time_stamp,
            pressed ? 1 : 0,
            pqrs::hid::usage_page::button,
            pqrs::hid::usage::value_t(
                static_cast<uint8_t>(configuration_.first_button + i)),
            1,
            0);
      }

      last_buttons_[i] = pressed ? 1 : 0;
    }

    return result;
  }

  void reset() override {
    std::fill(last_buttons_.begin(), last_buttons_.end(), 0);
  }

private:
  const configuration configuration_;
  std::vector<uint8_t> last_buttons_;
};

[[nodiscard]] inline std::shared_ptr<krbn::hid_report_only_events::report_handler>
make_report_handler(
    const device_identifiers& identifiers,
    std::span<const uint8_t> report_descriptor) {
  if (auto configuration = find_configuration(identifiers,
                                              report_descriptor)) {
    return std::make_shared<handler>(*configuration);
  }

  return nullptr;
}
} // namespace krbn::hid_report_only_events::elecom::trackball
