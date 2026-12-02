#pragma once

#include "types/led_state.hpp"
#include "types/led_type.hpp"
#include "types/set_led_value.hpp"
#include <array>
#include <memory>
#include <mutex>
#include <nod/nod.hpp>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <utility>

// `krbn::led_override_manager` can be used safely in a multi-threaded environment.

namespace krbn {
// Holds the LED states requested by the `set_*_led` events (e.g., `set_caps_lock_led`) of complex modifications.
//
// While an override is set, the LED is forced to that state.
// `set_led_value::automatic` removes the override so that the LED returns to its default state
// (e.g., the caps lock LED follows the caps lock state again).
//
// The LEDs are owned by Karabiner-Core-Service (device_grabber), so this manager lives in the daemon
// and `post_event_to_virtual_devices` calls it directly instead of forwarding the event to
// Karabiner-Console-User-Server.
class led_override_manager final : public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  // The LED and its new override. std::nullopt means that no override is set.
  nod::signal<void(led_type, std::optional<led_state>)> override_changed;

  explicit led_override_manager(std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher =
                                    pqrs::dispatcher::extra::get_shared_dispatcher())
      : dispatcher_client(std::move(weak_dispatcher)) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~led_override_manager() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] std::optional<led_state> get_override(led_type type) const {
    std::lock_guard<std::mutex> lock(mutex_);

    return overrides_[index(type)];
  }

  void async_set_override(led_type type,
                          set_led_value value) {
    enqueue_to_dispatcher([this, type, value] {
      switch (value) {
        case set_led_value::on:
          set_override(type, led_state::on);
          break;
        case set_led_value::off:
          set_override(type, led_state::off);
          break;
        case set_led_value::automatic:
          set_override(type, std::nullopt);
          break;
      }
    });
  }

  void async_clear_override(led_type type) {
    enqueue_to_dispatcher([this, type] {
      set_override(type, std::nullopt);
    });
  }

private:
  static std::size_t index(led_type type) {
    return static_cast<std::size_t>(type);
  }

  void set_override(led_type type,
                    std::optional<led_state> value) {
    {
      std::lock_guard<std::mutex> lock(mutex_);

      auto& o = overrides_[index(type)];
      if (o == value) {
        return;
      }

      o = value;
    }

    override_changed(type, value);
  }

  mutable std::mutex mutex_;
  std::array<std::optional<led_state>, all_led_types.size()> overrides_;
};
} // namespace krbn
