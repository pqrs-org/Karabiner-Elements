#pragma once

#include "iokit_utility.hpp"
#include "logger.hpp"
#include "types.hpp"
#include <mach/mach_time.h>
#include <optional>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/iokit_hid_device.hpp>
#include <pqrs/osx/iokit_hid_element.hpp>
#include <pqrs/osx/iokit_return.hpp>

namespace krbn {
class hid_keyboard_caps_lock_led_state_manager final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  hid_keyboard_caps_lock_led_state_manager(IOHIDDeviceRef device)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        device_(device) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          if (device_) {
            pqrs::osx::iokit_hid_device hid_device(*device_);
            for (const auto& element : hid_device.make_elements()) {
              pqrs::osx::iokit_hid_element e(*element);

              if (e.get_usage_page() == pqrs::hid::usage_page::leds &&
                  e.get_usage() == pqrs::hid::usage::led::caps_lock &&
                  e.get_type() == pqrs::osx::iokit_hid_element_type::output) {
                logger::get_logger()->debug(
                    "caps lock is found on {0}",
                    iokit_utility::make_device_name(*device_));

                element_ = e;
              }
            }
          }
        });
  }

  ~hid_keyboard_caps_lock_led_state_manager() {
    detach_from_dispatcher([this] {
      timer_.stop();
    });
  }

  void set_state(std::optional<led_state> value) {
    std::lock_guard<std::mutex> lock(state_mutex_);

    // Skip if new state is same as the last state in order to avoid a possibility of infinite calling of set_state.
    if (state_ == value) {
      return;
    }

    state_ = value;

    enqueue_to_dispatcher([this] {
      update_caps_lock_led();
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (!started_) {
        started_ = true;

        timer_.start(
            [this] {
              update_caps_lock_led();
            },
            std::chrono::milliseconds(3000));

        logger::get_logger()->debug(
            "caps_lock_led_state_manager is started: {0}",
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
            "caps_lock_led_state_manager is stopped: {0}",
            iokit_utility::make_device_name(*device_));
      }
    });
  }

private:
  void update_caps_lock_led() const {
    if (!started_) {
      return;
    }

    // macOS 10.12 sometimes synchronize caps lock LED to internal keyboard caps lock state.
    // The behavior causes LED state mismatch because
    // the caps lock state of Karabiner-Core-Service is independent from the hardware caps lock state.
    // Thus, we monitor the LED state and update it if needed.

    if (auto integer_value = make_integer_value()) {
      if (device_ && element_) {
        if (auto value = pqrs::cf::adopt_cf_ptr(IOHIDValueCreateWithIntegerValue(kCFAllocatorDefault,
                                                                                 element_.get_raw_ptr(),
                                                                                 mach_absolute_time(),
                                                                                 *integer_value))) {
          // We have to use asynchronous method in order to prevent deadlock due to macOS issue.
          IOHIDDeviceSetValueWithCallback(
              *device_,
              element_.get_raw_ptr(),
              value.get(),
              0.1,
              [](void* context, IOReturn result, void* sender, IOHIDValueRef value) {
                pqrs::osx::iokit_return r(result);
                if (!r) {
                  logger::get_logger()->warn("update_caps_lock_led is failed: {0}", r.to_string());
                }
              },
              nullptr);
        }
      }
    }
  }

  [[nodiscard]] std::optional<CFIndex> make_integer_value() const {
    std::lock_guard<std::mutex> lock(state_mutex_);

    if (state_ && element_) {
      if (*state_ == led_state::on) {
        return element_.get_logical_max();
      } else {
        return element_.get_logical_min();
      }
    }

    return std::nullopt;
  }

  pqrs::cf::cf_ptr<IOHIDDeviceRef> device_;
  pqrs::osx::iokit_hid_element element_;
  std::optional<led_state> state_;
  mutable std::mutex state_mutex_;
  bool started_{false};

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer timer_{*this};
};
} // namespace krbn
