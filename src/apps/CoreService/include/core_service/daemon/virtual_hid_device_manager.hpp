#pragma once

#include "core_service_daemon_state_manager.hpp"
#include "logger.hpp"
#include "run_loop_thread_utility.hpp"
#include "types/virtual_hid_devices_state.hpp"
#include <IOKit/IOKitLib.h>
#include <memory>
#include <optional>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/dispatcher/extra/debounced_task.hpp>
#include <pqrs/dispatcher/extra/timer.hpp>
#include <pqrs/karabiner/driverkit/virtual_hid_device_service.hpp>
#include <pqrs/osx/iokit_hid_event_system_client.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <pqrs/osx/iokit_types.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <unordered_set>

namespace krbn::core_service::daemon {
// Call from the shared dispatcher. The grabber handles physical input release
// and acknowledges it before this manager replaces the virtual keyboard.
class virtual_hid_device_manager final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

  using client = pqrs::karabiner::driverkit::virtual_hid_device_service::client;
  using keyboard_type = pqrs::osx::iokit_keyboard_type::value_t;

  enum class recreation_state {
    idle,
    waiting_for_input_release,
    waiting_for_unready,
    waiting_for_ready,
    reconnecting,
  };

public:
  pqrs::signal_slot::signal<void()> connected;
  pqrs::signal_slot::signal<void()> state_changed;
  pqrs::signal_slot::signal<void()> keyboard_unavailable;
  pqrs::signal_slot::signal<void()> keyboard_type_changed;
  pqrs::signal_slot::signal<void()> keyboard_recreation_requested;
  pqrs::signal_slot::signal<void()> keyboard_recreation_started;
  pqrs::signal_slot::signal<void()> keyboard_recreation_finished;
  pqrs::signal_slot::signal<void(bool)> pointing_ready_changed;

  explicit virtual_hid_device_manager(std::weak_ptr<core_service_daemon_state_manager> weak_state_manager)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        weak_state_manager_(weak_state_manager),
        client_(std::make_shared<client>()) {
    dispatcher_client_constructor_guard_.initialize([this] {
      client_connection_ = client_->connect({
          .warning_reported = [](const auto& message) {
            logger::get_logger()->warn("virtual HID client: {0}", message);
          },
          .connected = [this] {
            logger::get_logger()->debug("virtual_hid_device_service_client_ connected");
            set_connected(true);

            if (recreation_state_ == recreation_state::reconnecting ||
                recreation_state_ == recreation_state::waiting_for_ready) {
              wait_for_keyboard_ready();
            }

            initialize_keyboard();
            connected();
          },
          .connect_failed = [this](const auto& error_code) {
            logger::get_logger()->debug("virtual_hid_device_service_client_ connect_failed: {0}", error_code.message());
            set_connected(false);
          },
          .closed = [this] {
            logger::get_logger()->debug("virtual_hid_device_service_client_ closed");
            set_connected(false);
          },
          .error_occurred = [](const auto& error_code) {
            logger::get_logger()->debug("virtual_hid_device_service_client_ error_occurred: {0}", error_code.message());
          },
          .driver_activated = [this](bool activated) {
            if (auto manager = weak_state_manager_.lock()) {
              manager->set_driver_activated(activated);
            }
          },
          .driver_connected = [this](bool driver_connected) {
            if (auto manager = weak_state_manager_.lock()) {
              manager->set_driver_connected(driver_connected);
            }
          },
          .driver_version_mismatched = [this](bool mismatched) {
            if (auto manager = weak_state_manager_.lock()) {
              manager->set_driver_version_mismatched(mismatched);
            }
          },
          .virtual_hid_keyboard_ready = [this](bool ready) {
            handle_keyboard_ready(ready);
          },
          .virtual_hid_pointing_ready = [this](bool ready) {
            if (ready && recreation_state_ == recreation_state::reconnecting) {
              return;
            }

            if (state_.get_virtual_hid_pointing_ready() != ready) {
              logger::get_logger()->info("virtual_hid_device_service_client_ virtual_hid_pointing_ready_response: {0}", ready);
              state_.set_virtual_hid_pointing_ready(ready);
              pointing_ready_changed(ready);

              if (!ready && recreation_state_ != recreation_state::reconnecting) {
                client_->async_virtual_hid_pointing_terminate();
                update_pointing(pointing_needed_);
              }

              state_changed();
            }
          },
      });
    });
  }

  ~virtual_hid_device_manager() override {
    detach_from_dispatcher([this] {
      stop_caps_lock_delay_monitor();
      client_connection_.reset();
      client_.reset();
    });
  }

  void async_start() {
    client_->async_start();
  }

  [[nodiscard]] std::weak_ptr<client> get_client() const {
    return client_;
  }

  [[nodiscard]] const virtual_hid_devices_state& get_state() const {
    return state_;
  }

  [[nodiscard]] bool keyboard_is_iso() const {
    return requested_keyboard_type_.value_or(configured_keyboard_type_) == pqrs::osx::iokit_keyboard_type::iso;
  }

  void configure_keyboard(keyboard_type type, bool disable_caps_lock_delay) {
    configured_keyboard_type_ = type;
    if (disable_caps_lock_delay_ != disable_caps_lock_delay) {
      disable_caps_lock_delay_ = disable_caps_lock_delay;
      caps_lock_delay_restore_pending_ = !disable_caps_lock_delay;
      if (disable_caps_lock_delay) {
        start_caps_lock_delay_monitor();
      } else {
        stop_caps_lock_delay_monitor();
      }
    }

    if (recreation_state_ == recreation_state::waiting_for_input_release && !keyboard_needs_recreation()) {
      finish_keyboard_recreation();
      return;
    }

    if (recreation_state_ != recreation_state::idle) {
      return;
    }

    if (!requested_keyboard_type_) {
      initialize_keyboard();
    } else if (keyboard_needs_recreation()) {
      recreation_state_ = recreation_state::waiting_for_input_release;
      keyboard_recreation_requested();
    }
  }

  // Recheck while releasing input. Recovery may already have applied the
  // requested configuration before the handoff finishes.
  [[nodiscard]] bool prepare_keyboard_recreation() {
    if (recreation_state_ != recreation_state::waiting_for_input_release) {
      return false;
    }

    if (keyboard_needs_recreation()) {
      return true;
    }

    finish_keyboard_recreation();
    return false;
  }

  void keyboard_input_released() {
    if (keyboard_needs_recreation()) {
      terminate_keyboard_for_recreation();
    } else {
      finish_keyboard_recreation();
    }
  }

  void update_pointing(bool needed) {
    pointing_needed_ = needed;
    if (pointing_needed_) {
      client_->async_virtual_hid_pointing_initialize();
    } else {
      client_->async_virtual_hid_pointing_terminate();
    }
  }

private:
  void start_caps_lock_delay_monitor() {
    auto matching_dictionary = pqrs::cf::adopt_cf_ptr(IOServiceNameMatching("AppleHIDKeyboardEventDriver"));
    if (!matching_dictionary) {
      return;
    }

    caps_lock_delay_monitor_ = pqrs::osx::iokit_service_monitor::make(weak_dispatcher_,
                                                                      matching_dictionary.get(),
                                                                      {
                                                                          .service_matched = [this](auto registry_entry_id, const auto& service) {
                                                                            pqrs::osx::iokit_registry_entry entry(service);
                                                                            const auto serial_number = entry.find_string_property(CFSTR("SerialNumber"));
                                                                            if (serial_number != "pqrs.org:Karabiner-DriverKit-VirtualHIDKeyboard") {
                                                                              return;
                                                                            }

                                                                            const auto start_retry = pending_caps_lock_delay_services_.empty();
                                                                            pending_caps_lock_delay_services_.insert(registry_entry_id);
                                                                            if (start_retry) {
                                                                              caps_lock_delay_retry_.start([this] {
                                                                                apply_pending_caps_lock_delay_overrides();
                                                                              },
                                                                                                           std::chrono::seconds(3));
                                                                            }
                                                                          },
                                                                          .service_terminated = [this](auto registry_entry_id) {
                                                                            if (pending_caps_lock_delay_services_.erase(registry_entry_id) != 0 &&
                                                                                pending_caps_lock_delay_services_.empty()) {
                                                                              caps_lock_delay_retry_.stop();
                                                                            }
                                                                          },
                                                                          .error_occurred = [](const auto& message, auto kern_return) {
                                                                            logger::get_logger()->error("hid_event_system_monitor {0} {1}", message, kern_return);
                                                                          },
                                                                      });
    if (!caps_lock_delay_monitor_) {
      logger::get_logger()->error("Failed to create caps lock delay monitor");
    }
  }

  void apply_pending_caps_lock_delay_overrides() {
    if (pending_caps_lock_delay_services_.empty()) {
      return;
    }

    pqrs::osx::iokit_hid_event_system_client event_system_client;
    std::erase_if(pending_caps_lock_delay_services_, [&](auto registry_entry_id) {
      logger::get_logger()->debug("hid_event_system_monitor set_caps_lock_delay_override for registry entry {0}", type_safe::get(registry_entry_id));
      event_system_client.set_caps_lock_delay_override(registry_entry_id, 0);
      return event_system_client.get_caps_lock_delay_override(registry_entry_id) == 0;
    });
    if (pending_caps_lock_delay_services_.empty()) {
      caps_lock_delay_retry_.stop();
    }
  }

  void stop_caps_lock_delay_monitor() {
    pending_caps_lock_delay_services_.clear();
    caps_lock_delay_retry_.stop();
    caps_lock_delay_monitor_.reset();
  }

  void set_connected(bool value) {
    if (auto manager = weak_state_manager_.lock()) {
      manager->set_virtual_hid_device_service_client_connected(value);
    }
  }

  [[nodiscard]] bool keyboard_needs_recreation() const {
    return caps_lock_delay_restore_pending_ ||
           (requested_keyboard_type_ && *requested_keyboard_type_ != configured_keyboard_type_);
  }

  void handle_keyboard_ready(bool ready) {
    if ((ready && recreation_state_ == recreation_state::reconnecting) ||
        state_.get_virtual_hid_keyboard_ready() == ready) {
      return;
    }

    logger::get_logger()->info("virtual_hid_device_service_client_ virtual_hid_keyboard_ready_response: {0}", ready);
    state_.set_virtual_hid_keyboard_ready(ready);

    if (auto manager = weak_state_manager_.lock()) {
      manager->set_virtual_hid_keyboard_ready(ready);
    }

    if (!ready) {
      keyboard_unavailable();

      if (recreation_state_ != recreation_state::reconnecting) {
        if (recreation_state_ == recreation_state::waiting_for_unready) {
          wait_for_keyboard_ready();
        } else {
          // Recover from an unexpected loss of the keyboard.
          client_->async_virtual_hid_keyboard_terminate();
        }
        initialize_keyboard();
      }
    } else if (recreation_state_ == recreation_state::waiting_for_ready) {
      if (keyboard_needs_recreation()) {
        terminate_keyboard_for_recreation();
      } else {
        finish_keyboard_recreation();
      }
    }

    state_changed();
  }

  void terminate_keyboard_for_recreation() {
    recreation_state_ = recreation_state::waiting_for_unready;
    keyboard_recreation_started();
    client_->async_virtual_hid_keyboard_terminate();
    schedule_recreation_recovery(recreation_state::waiting_for_unready, std::chrono::seconds(5));
  }

  void wait_for_keyboard_ready() {
    recreation_state_ = recreation_state::waiting_for_ready;
    // The service retries device initialization every five seconds. Leave time
    // for those attempts and their ready notification before dropping the peer.
    schedule_recreation_recovery(recreation_state::waiting_for_ready, std::chrono::seconds(15));
  }

  void finish_keyboard_recreation() {
    recreation_state_ = recreation_state::idle;
    recreation_timeout_.cancel();
    keyboard_recreation_finished();
  }

  void schedule_recreation_recovery(recreation_state expected_state, std::chrono::seconds timeout) {
    recreation_timeout_.debounce_after(
        [this, expected_state] {
          if (recreation_state_ != expected_state) {
            return;
          }

          // Drop any outstanding requests and let the new peer initialize its devices.
          logger::get_logger()->warn("Virtual keyboard recreation timed out; reconnecting to the virtual HID device service");
          recreation_state_ = recreation_state::reconnecting;
          // The new connection owns a new pointing device as well.
          pointing_ready_changed(false);
          set_connected(false);
          client_->async_stop();
          client_->async_start();
        },
        timeout);
  }

  void initialize_keyboard() {
    pqrs::karabiner::driverkit::virtual_hid_device_service::virtual_hid_keyboard_parameters parameters;

    const auto previous_type = requested_keyboard_type_;
    const auto type = configured_keyboard_type_;
    requested_keyboard_type_ = type;
    caps_lock_delay_restore_pending_ = false;
    if (previous_type != type) {
      keyboard_type_changed();
    }

    // Apple Aluminum USB Keyboard (A1243).
    if (type == pqrs::osx::iokit_keyboard_type::ansi) {
      parameters.set_vendor_id(pqrs::hid::vendor_id::value_t(0x05ac));
      parameters.set_product_id(pqrs::hid::product_id::value_t(0x024f));
    } else if (type == pqrs::osx::iokit_keyboard_type::iso) {
      // AppleHIDKeyboard assigns alt_handler_id 47 (kgestM89ISOKbd) to these IDs.
      // See event_tap_utility::make_event_for_virtual_hid_matching for the resulting macOS ISO key exchange.
      parameters.set_vendor_id(pqrs::hid::vendor_id::value_t(0x05ac));
      parameters.set_product_id(pqrs::hid::product_id::value_t(0x0250));
    } else if (type == pqrs::osx::iokit_keyboard_type::jis) {
      parameters.set_vendor_id(pqrs::hid::vendor_id::value_t(0x05ac));
      parameters.set_product_id(pqrs::hid::product_id::value_t(0x0251));
    } else {
      logger::get_logger()->warn("unknown virtual_hid_keyboard keyboard_type: {0}", type_safe::get(type));
    }

    client_->async_virtual_hid_keyboard_initialize(parameters);
  }

  std::weak_ptr<core_service_daemon_state_manager> weak_state_manager_;
  std::shared_ptr<client> client_;
  pqrs::signal_slot::scoped_connection client_connection_;
  virtual_hid_devices_state state_;
  bool pointing_needed_ = false;
  keyboard_type configured_keyboard_type_ = pqrs::osx::iokit_keyboard_type::ansi;
  std::optional<keyboard_type> requested_keyboard_type_;
  std::unique_ptr<pqrs::osx::iokit_service_monitor> caps_lock_delay_monitor_;
  std::unordered_set<pqrs::osx::iokit_registry_entry_id::value_t> pending_caps_lock_delay_services_;
  bool disable_caps_lock_delay_ = false;
  bool caps_lock_delay_restore_pending_ = false;
  recreation_state recreation_state_ = recreation_state::idle;

  // Destruction requires detach, including when construction throws.
  pqrs::dispatcher::extra::timer caps_lock_delay_retry_{*this};
  pqrs::dispatcher::extra::debounced_task recreation_timeout_{*this};
};
} // namespace krbn::core_service::daemon
