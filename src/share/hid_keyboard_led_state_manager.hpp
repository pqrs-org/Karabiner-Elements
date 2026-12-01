#pragma once

#include "iokit_utility.hpp"
#include "logger.hpp"
#include "types.hpp"
#include <array>
#include <mach/mach_time.h>
#include <optional>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/iokit_hid_device.hpp>
#include <pqrs/osx/iokit_hid_element.hpp>
#include <pqrs/osx/iokit_return.hpp>

namespace krbn {
class hid_keyboard_led_state_manager final : public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  hid_keyboard_led_state_manager(IOHIDDeviceRef device)
      : device_(device) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          if (device_) {
            pqrs::osx::iokit_hid_device hid_device(*device_);
            for (const auto& element : hid_device.make_elements()) {
              pqrs::osx::iokit_hid_element e(*element);

              for (const auto& type : all_led_types) {
                if (e.get_usage_page() == pqrs::hid::usage_page::leds &&
                    e.get_usage() == make_led_usage(type) &&
                    e.get_type() == pqrs::osx::iokit_hid_element_type::output) {
                  logger::get_logger()->debug(
                      "led (usage {0}) is found on {1}",
                      type_safe::get(make_led_usage(type)),
                      iokit_utility::make_device_name(*device_));

                  entries_[index(type)].element = e;
                }
              }
            }
          }
        });
  }

  ~hid_keyboard_led_state_manager() {
    detach_from_dispatcher([this] {
      timer_.stop();
    });
  }

  void set_state(led_type type,
                 std::optional<led_state> value) {
    std::lock_guard<std::mutex> lock(state_mutex_);

    auto& state = entries_[index(type)].state;

    // Skip if new state is same as the last state in order to avoid a possibility of infinite calling of set_state.
    if (state == value) {
      return;
    }

    state = value;

    // Pass the value so that a transient state (e.g., `off` followed by std::nullopt) is still written.
    enqueue_to_dispatcher([this, type, value] {
      update_led(type, value);
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (!started_) {
        started_ = true;

        timer_.start(
            [this] {
              update_leds();
            },
            std::chrono::milliseconds(3000));

        logger::get_logger()->debug(
            "led_state_manager is started: {0}",
            iokit_utility::make_device_name(*device_));
      }
    });
  }

  void async_stop() {
    enqueue_to_dispatcher([this] {
      if (started_) {
        started_ = false;

        timer_.stop();

        logger::get_logger()->debug(
            "led_state_manager is stopped: {0}",
            iokit_utility::make_device_name(*device_));
      }
    });
  }

private:
  struct entry final {
    pqrs::osx::iokit_hid_element element;
    std::optional<led_state> state;
  };

  static std::size_t index(led_type type) {
    return static_cast<std::size_t>(type);
  }

  void update_leds() const {
    for (const auto& type : all_led_types) {
      std::optional<led_state> state;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        state = entries_[index(type)].state;
      }

      update_led(type, state);
    }
  }

  void update_led(led_type type,
                  std::optional<led_state> state) const {
    if (!started_) {
      return;
    }

    // macOS 10.12 sometimes synchronize caps lock LED to internal keyboard caps lock state.
    // The behavior causes LED state mismatch because
    // the caps lock state of Karabiner-Core-Service is independent from the hardware caps lock state.
    // Thus, we monitor the LED state and update it if needed.

    const auto& element = entries_[index(type)].element;

    if (auto integer_value = make_integer_value(element, state)) {
      if (device_ && element) {
        if (auto value = pqrs::cf::adopt_cf_ptr(IOHIDValueCreateWithIntegerValue(kCFAllocatorDefault,
                                                                                 element.get_raw_ptr(),
                                                                                 mach_absolute_time(),
                                                                                 *integer_value))) {
          // We have to use asynchronous method in order to prevent deadlock due to macOS issue.
          IOHIDDeviceSetValueWithCallback(
              *device_,
              element.get_raw_ptr(),
              value.get(),
              0.1,
              [](void* context, IOReturn result, void* sender, IOHIDValueRef value) {
                pqrs::osx::iokit_return r(result);
                if (!r) {
                  logger::get_logger()->warn("update_led is failed: {0}", r.to_string());
                }
              },
              nullptr);
        }
      }
    }
  }

  [[nodiscard]] static std::optional<CFIndex> make_integer_value(const pqrs::osx::iokit_hid_element& element,
                                                                 std::optional<led_state> state) {
    if (state && element) {
      if (*state == led_state::on) {
        return element.get_logical_max();
      } else {
        return element.get_logical_min();
      }
    }

    return std::nullopt;
  }

  pqrs::cf::cf_ptr<IOHIDDeviceRef> device_;
  std::array<entry, all_led_types.size()> entries_;
  mutable std::mutex state_mutex_;
  bool started_{false};

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer timer_{*this};
};
} // namespace krbn
