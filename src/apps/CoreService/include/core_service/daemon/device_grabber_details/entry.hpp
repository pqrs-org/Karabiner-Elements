#pragma once

#include "connected_device_capabilities.hpp"
#include "core_configuration/core_configuration.hpp"
#include "device_properties.hpp"
#include "device_utility.hpp"
#include "event_queue.hpp"
#include "game_pad_stick_converter.hpp"
#include "hid_device_events_monitor.hpp"
#include "hid_keyboard_caps_lock_led_state_manager.hpp"
#include "iokit_utility.hpp"
#include "logitech_hidpp_button_manager.hpp"
#include "pressed_keys_manager.hpp"
#include "run_loop_thread_utility.hpp"
#include "types.hpp"
#include <ApplicationServices/ApplicationServices.h>
#include <algorithm>
#include <atomic>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/cg_event.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <ranges>

namespace krbn::core_service::daemon::device_grabber_details {
class entry final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  //
  // Signals (invoked from the shared dispatcher thread)
  //

  pqrs::signal_slot::signal<void(entry&,
                                 event_queue::not_null_entries_ptr_t event_queue_entries,
                                 bool seized)>
      hid_values_arrived;

  // Notify device_grabber that externally visible connected-device data has changed
  // after the initial device connection. device_grabber forwards this notification
  // through connected_devices_changed, which ultimately refreshes consumers such as
  // the device lists in the UI.
  //
  // This signal must be emitted whenever data exposed as connected-device data changes,
  // including device_identifiers and capabilities such as
  // logitech_hidpp.divertable_control_ids.
  pqrs::signal_slot::signal<void()> connected_device_changed;

  //
  // Methods
  //

  entry(const entry&) = delete;

  entry(device_id device_id,
        IOHIDDeviceRef device,
        pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        device_id_(device_id),
        device_(device),
        core_configuration_(core_configuration),
        device_properties_(device_properties::make_device_properties(
            device_id,
            device,
            core_configuration->get_global_configuration().get_additional_device_identifier_fields())),
        pressed_keys_manager_(std::make_shared<pressed_keys_manager>()) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          caps_lock_led_state_manager_ = std::make_shared<krbn::hid_keyboard_caps_lock_led_state_manager>(device);

          device_name_ = iokit_utility::make_device_name_for_log(device_id,
                                                                 device);
          device_short_name_ = iokit_utility::make_device_name(device);

          auto input_report_handler = hid_device_events_monitor::make_input_report_handler(
              device,
              device_properties_->get_device_identifiers());
          initialize_logitech_hidpp_button_manager(device,
                                                   input_report_handler);

          // Only observe raw HID++ input reports when logitech_hidpp is enabled
          // for this device, avoiding IOKit callback contention with Logi Options+.
          auto initial_input_report_handler =
              logitech_hidpp_report_handler_
                  ? (is_logitech_hidpp_enabled()
                         ? std::static_pointer_cast<hid_report_only_events::report_handler>(logitech_hidpp_report_handler_)
                         : nullptr)
                  : input_report_handler;

          hid_device_events_monitor_ = std::make_shared<hid_device_events_monitor>(
              pqrs::dispatcher::extra::get_shared_dispatcher(),
              pqrs::cf::run_loop_thread::extra::get_shared_run_loop_thread(),
              device,
              hid_device_events_monitor::configuration{
                  .input_report_handler = initial_input_report_handler,
                  .can_open = [wait = wait_for_native_input_before_seize_](auto options) {
                    return !(options & kIOHIDOptionsTypeSeizeDevice) ||
                           !wait->load() ||
                           !native_input_is_down();
                  },
              });
          hid_monitor_connections_.add(hid_device_events_monitor_->started.connect([this](bool opened_seized) {
            control_caps_lock_led_state_manager();

            // IOHIDDeviceOpen has succeeded when `started` is emitted, but a
            // Bluetooth device may still reject an output report issued from
            // the same startup turn with kIOReturnNotOpen. Start the HID++
            // session after the monitor and its other started handlers have
            // finished settling.
            if (logitech_hidpp_button_manager_) {
              logitech_hidpp_button_manager_->async_update(core_configuration_,
                                                           device_properties_->get_device_identifiers(),
                                                           opened_seized);
            }

            if (opened_seized) {
              if (device_properties_->get_device_identifiers().get_is_game_pad()) {
                pointing_motion_connection_.reset();
                game_pad_stick_converter_ = std::make_unique<game_pad_stick_converter>(device_properties_,
                                                                                       core_configuration_);
                pointing_motion_connection_ = game_pad_stick_converter_->pointing_motion_arrived.connect([this](auto&& event_queue_entry) {
                  auto event_queue_entries = std::make_shared<std::vector<event_queue::not_null_const_entry_ptr_t>>();
                  event_queue_entries->push_back(event_queue_entry);

                  hid_values_arrived(*this,
                                     event_queue_entries,
                                     seized());
                });
              }
            }
          }));
          hid_monitor_connections_.add(hid_device_events_monitor_->stopped.connect([this] {
            control_caps_lock_led_state_manager();

            pointing_motion_connection_.reset();
            game_pad_stick_converter_ = nullptr;
            pressed_keys_manager_->clear();

            // The device is already closed, so the control cannot be restored here.
            // The device resets temporary diversion when it reconnects, and a held button is released by device_ungrabbed.
            // If the device has already been opened again, this signal is stale; the diversion is still in effect, so the
            // current session is kept.
            if (!seized()) {
              abandon_logitech_hidpp_button();
            }
          }));
          hid_monitor_connections_.add(hid_device_events_monitor_->values_arrived.connect([this](auto&& values_ptr, bool seized) {
            auto d = core_configuration_->get_selected_profile().get_device(device_properties_->get_device_identifiers());

            auto hid_values = *values_ptr;

            //
            // Eliminated the entries that needed to be removed from hid_values
            //

            std::erase_if(hid_values,
                          [this, &d](const auto& v) {
                            // A filter changed while a key was down must still
                            // let that key's release reach both press trackers.
                            if (v.get_integer_value() == 0) {
                              const auto page = v.get_usage_page();
                              const auto usage = v.get_usage();
                              if (page && usage && pressed_keys_manager_->contains(momentary_switch_event(*page, *usage))) {
                                return false;
                              }
                            }

                            //
                            // Handle ignore_vendor_events
                            //

                            // For Apple devices, process vendor events regardless of the "ignore_vendor_events" setting.
                            // Even if karabiner.json is manually edited to set "ignore_vendor_events": true,
                            // ignore that setting and handle vendor events.
                            if (d->get_ignore_vendor_events() &&
                                !device_properties_->get_is_apple()) {
                              // 0xff
                              if (v.get_usage_page() == pqrs::hid::usage_page::apple_vendor_top_case) {
                                return true;
                              }

                              // Vendor-defined (0xff00-0xffff)
                              if (v.get_usage_page() >= pqrs::hid::usage_page::value_t(0xff00) &&
                                  v.get_usage_page() <= pqrs::hid::usage_page::value_t(0xffff)) {
                                return true;
                              }
                            }

                            //
                            // Filter useless events
                            //

                            if (core_configuration_->get_global_configuration().get_filter_useless_events_from_specific_devices()) {
                              if (device_properties_->get_device_identifiers().is_nintendo_pro_controller_0x057e_0x2009() &&
                                  device_properties_->get_transport() == "USB") {
                                // Nintendo's Pro Controller, when connected via USB, generates a high frequency of events even when no input is made.
                                // As these events contain no meaningful information, they should be ignored.

                                // Since button on/off events keep firing endlessly, they must be ignored.
                                if (v.get_usage_page() == pqrs::hid::usage_page::button) {
                                  return true;
                                }

                                // The sticks continuously move randomly, they must be ignored.
                                if (v.get_usage_page() == pqrs::hid::usage_page::generic_desktop &&
                                    (v.get_usage() == pqrs::hid::usage::generic_desktop::x ||
                                     v.get_usage() == pqrs::hid::usage::generic_desktop::y ||
                                     v.get_usage() == pqrs::hid::usage::generic_desktop::z ||
                                     v.get_usage() == pqrs::hid::usage::generic_desktop::rz)) {
                                  return true;
                                }
                              }
                            }

                            return false;
                          });

            //
            // Make event queue
            //

            auto event_queue_entries = event_queue::utility::make_entries(device_properties_,
                                                                          hid_values,
                                                                          {
                                                                              .pointing_motion_xy_multiplier = d->get_pointing_motion_xy_multiplier(),
                                                                              .pointing_motion_wheels_multiplier = d->get_pointing_motion_wheels_multiplier(),
                                                                          });

            event_queue_entries = event_queue::utility::insert_device_keys_and_pointing_buttons_are_released_event(event_queue_entries,
                                                                                                                   device_id_,
                                                                                                                   pressed_keys_manager_);
            hid_values_arrived(*this,
                               event_queue_entries,
                               seized);

            //
            // game pad stick to pointing motion
            //

            if (game_pad_stick_converter_) {
              game_pad_stick_converter_->convert(hid_values);
            }
          }));
          hid_monitor_connections_.add(hid_device_events_monitor_->physical_input_values_arrived.connect([this] {
            notify_logitech_hidpp_button_of_physical_activity();
          }));
        });
  }

  ~entry() {
    detach_from_dispatcher([this] {
      hid_monitor_connections_.reset();
      pointing_motion_connection_.reset();
      logitech_hidpp_connections_.reset();
      // Restore the control before hid_device_events_monitor_ closes the device.
      logitech_hidpp_button_manager_ = nullptr;
      hid_device_events_monitor_ = nullptr;
      game_pad_stick_converter_ = nullptr;
      caps_lock_led_state_manager_ = nullptr;
    });
  }

  [[nodiscard]] device_id get_device_id() const {
    return device_id_;
  }

  // This method should be called in the shared dispatcher thread.
  void set_core_configuration(pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration) {
    core_configuration_ = core_configuration;

    const auto previous_device_identifiers = device_properties_->get_device_identifiers();
    device_properties_->set_additional_device_identifier_fields(
        core_configuration->get_global_configuration().get_additional_device_identifier_fields());
    if (previous_device_identifiers != device_properties_->get_device_identifiers()) {
      connected_device_changed();
    }

    control_caps_lock_led_state_manager();

    if (game_pad_stick_converter_) {
      game_pad_stick_converter_->set_core_configuration(core_configuration);
    }

    if (logitech_hidpp_button_manager_) {
      auto desired_handler = is_logitech_hidpp_enabled()
                                 ? std::static_pointer_cast<hid_report_only_events::report_handler>(logitech_hidpp_report_handler_)
                                 : nullptr;
      if (desired_handler != hid_device_events_monitor_->get_input_report_handler()) {
        if (!desired_handler) {
          stop_logitech_hidpp_button();
        }
        hid_device_events_monitor_->set_input_report_handler(desired_handler);
      } else if (hid_device_events_monitor_->is_started()) {
        logitech_hidpp_button_manager_->async_update(core_configuration_,
                                                     device_properties_->get_device_identifiers(),
                                                     seized());
      }
    }
  }

  [[nodiscard]] pqrs::not_null_shared_ptr_t<device_properties> get_device_properties() const {
    return device_properties_;
  }

  [[nodiscard]] const connected_device_capabilities& get_connected_device_capabilities() const {
    return connected_device_capabilities_;
  }

  [[nodiscard]] pqrs::not_null_shared_ptr_t<pressed_keys_manager> get_pressed_keys_manager() const {
    return pressed_keys_manager_;
  }

  [[nodiscard]] std::shared_ptr<hid_device_events_monitor> get_hid_device_events_monitor() const {
    return hid_device_events_monitor_;
  }

  void set_caps_lock_led_state(std::optional<led_state> state) {
    caps_lock_led_state_manager_->set_state(state);
  }

  [[nodiscard]] const std::string& get_device_name() const {
    return device_name_;
  }

  [[nodiscard]] const std::string& get_device_short_name() const {
    return device_short_name_;
  }

  [[nodiscard]] bool get_disabled() const {
    return disabled_;
  }

  void set_disabled(bool value) {
    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      return;
    }

    disabled_ = value;
  }

  [[nodiscard]] bool get_temporarily_ignore() const {
    return temporarily_ignore_;
  }

  void set_temporarily_ignore(bool value) {
    temporarily_ignore_ = value;
  }

  [[nodiscard]] bool is_disable_built_in_keyboard_if_exists() const {
    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      return false;
    }

    if (device_properties_->get_is_built_in_keyboard() ||
        device_properties_->get_is_built_in_pointing_device() ||
        device_properties_->get_is_built_in_touch_bar()) {
      return false;
    }

    auto d = core_configuration_->get_selected_profile().get_device(device_properties_->get_device_identifiers());
    return d->get_disable_built_in_keyboard_if_exists();
  }

  [[nodiscard]] bool determine_is_built_in_keyboard() const {
    auto device = core_configuration_->get_selected_profile().get_device(device_properties_->get_device_identifiers());
    return device_utility::determine_is_built_in_keyboard(*device, *device_properties_);
  }

  void async_start_hid_device_events_monitor(grabbable_state::state state) {
    if (logitech_hidpp_button_manager_) {
      logitech_hidpp_button_manager_->cancel_pending_update();
    }

    auto options = kIOHIDOptionsTypeNone;

    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      options = kIOHIDOptionsTypeNone;
    } else {
      switch (state) {
        case grabbable_state::state::grabbable:
          if (needs_to_seize_device()) {
            options = kIOHIDOptionsTypeSeizeDevice;
          }
          break;

        case grabbable_state::state::ungrabbable:
        case grabbable_state::state::none:
        case grabbable_state::state::end_:
          // Do not start hid_device_events_monitor_.
          return;
      }
    }

    //
    // Start
    //

    auto was_started = hid_device_events_monitor_->is_started();
    auto was_seized = seized();
    auto requested_seized = (options & kIOHIDOptionsTypeSeizeDevice) != 0;

    // Stop the current HID++ session before a reopen closes the device. This
    // also disables queries which have already been queued on run_loop_thread.
    if (was_started && was_seized != requested_seized) {
      stop_logitech_hidpp_button();
    }

    hid_device_events_monitor_->async_start(options,
                                            std::chrono::milliseconds(1000));

    // No `started` signal is emitted if this start merely cancelled a pending
    // stop request without changing the open mode.
    if (logitech_hidpp_button_manager_ &&
        was_started && was_seized == requested_seized) {
      logitech_hidpp_button_manager_->update(core_configuration_,
                                             device_properties_->get_device_identifiers(),
                                             seized());
    }
  }

  void async_stop_hid_device_events_monitor(bool wait_for_input_release = false) {
    // Release a held button while the device is still seized,
    // and restore the control before hid_device_events_monitor_ closes the device.
    stop_logitech_hidpp_button();

    if (wait_for_input_release) {
      hid_device_events_monitor_->async_stop([pressed_keys = pressed_keys_manager_] {
        return pressed_keys->empty();
      });
    } else {
      hid_device_events_monitor_->async_stop();
    }
  }

  [[nodiscard]] bool seized() const {
    return hid_device_events_monitor_->seized();
  }

  void set_wait_for_native_input_before_seize(bool value) {
    wait_for_native_input_before_seize_->store(value);
  }

  [[nodiscard]] static bool native_input_is_down() {
    // Caps Lock's latched state is not a press.
    const auto key_is_down = std::ranges::any_of(std::views::iota(0, 256), [](int key_code) {
      constexpr auto caps_lock = type_safe::get(pqrs::osx::cg_event::key_code::keyboard_caps_lock);
      return key_code != caps_lock &&
             CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, static_cast<CGKeyCode>(key_code));
    });

    return key_is_down || std::ranges::any_of(std::views::iota(0, 32), [](int button) {
             return CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, static_cast<CGMouseButton>(button));
           });
  }

  // The physical device has already disappeared, so forget HID++ state
  // without trying to restore controls through the closed IOHIDDevice.
  // This method should be called in the shared dispatcher thread.
  void handle_device_terminated() {
    abandon_logitech_hidpp_button();
  }

  [[nodiscard]] bool needs_to_observe_device() const {
    // We must monitor the {pqrs::hid::usage_page::leds, pqrs::hid::usage::led::caps_lock} event from the virtual HID keyboard to manage the caps lock LED on physical keyboards.
    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      return true;
    }

    return false;
  }

  // Return whether the device is a target for modifying input events.
  [[nodiscard]] bool needs_to_seize_device() const {
    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      return false;
    }

    if (temporarily_ignore_) {
      return false;
    }

    // We have to seize the device in order to discard all input events.
    if (disabled_) {
      return true;
    }

    auto device = core_configuration_->get_selected_profile().get_device(device_properties_->get_device_identifiers());
    return !device_utility::determine_should_ignore_device(*device,
                                                           *device_properties_);
  }

private:
  void control_caps_lock_led_state_manager() {
    if (device_properties_->get_device_identifiers().get_is_virtual_device()) {
      return;
    }

    if (caps_lock_led_state_manager_) {
      auto d = core_configuration_->get_selected_profile().get_device(device_properties_->get_device_identifiers());
      if (d->get_manipulate_caps_lock_led()) {
        if (seized()) {
          caps_lock_led_state_manager_->async_start();
          return;
        }
      }

      caps_lock_led_state_manager_->async_stop();
    }
  }

  [[nodiscard]] bool is_logitech_hidpp_enabled() const {
    auto device = core_configuration_->get_selected_profile().get_device(
        device_properties_->get_device_identifiers());
    const auto& logitech_hidpp = device->get_logitech_hidpp();
    return logitech_hidpp && logitech_hidpp->get_enabled();
  }

  void initialize_logitech_hidpp_button_manager(
      IOHIDDeviceRef device,
      const std::shared_ptr<hid_report_only_events::report_handler>& input_report_handler) {
    auto report_handler = std::dynamic_pointer_cast<hid_report_only_events::logitech::hidpp::button::handler>(
        input_report_handler);
    if (!report_handler) {
      return;
    }

    logitech_hidpp_report_handler_ = report_handler;
    connected_device_capabilities_.set_logitech_hidpp_supported(true);

    logitech_hidpp_button_manager_ = std::make_shared<logitech_hidpp_button_manager>(
        pqrs::cf::run_loop_thread::extra::get_shared_run_loop_thread(),
        device,
        fmt::format("{0} logitech_hidpp_button:", device_name_));

    report_handler->set_input_report_handler(
        [weak_manager = std::weak_ptr(logitech_hidpp_button_manager_)](auto report) {
          if (auto manager = weak_manager.lock()) {
            return manager->handle_input_report(report);
          }
          return std::vector<logitech::hidpp::session::result::button_event>{};
        });

    logitech_hidpp_connections_.add(logitech_hidpp_button_manager_->divertable_control_ids_changed.connect([this](const auto& control_ids) {
      if (connected_device_capabilities_.get_logitech_hidpp_divertable_control_ids() != control_ids) {
        connected_device_capabilities_.set_logitech_hidpp_divertable_control_ids(control_ids);
        connected_device_changed();
      }
    }));

    logitech_hidpp_connections_.add(logitech_hidpp_button_manager_->hid_values_generated.connect([this](auto&& values) {
      hid_device_events_monitor_->post_input_values(values);
    }));

    logitech_hidpp_connections_.add(logitech_hidpp_button_manager_->control_abandoned.connect([this](auto control_id) {
      pressed_keys_manager_->erase(momentary_switch_event(momentary_switch_event_details::logitech_hidpp_button::usage_page,
                                                          pqrs::hid::usage::value_t(control_id)));
    }));
  }

  // Lets the controller retry after a discovery timeout when the device reports physical input again.
  // Logical HID++ button events generated by logitech_hidpp_session_controller do not reach this method.
  // This method should be called in the shared dispatcher thread.
  void notify_logitech_hidpp_button_of_physical_activity() {
    if (!logitech_hidpp_button_manager_ ||
        !logitech_hidpp_button_manager_->can_recover_on_physical_activity() ||
        !seized() ||
        disabled_ ||
        !needs_to_seize_device()) {
      return;
    }

    // Ignore a pending configuration change which the controller has not applied yet.
    if (!logitech_hidpp_button_manager_->configuration_is_applied(core_configuration_,
                                                                  device_properties_->get_device_identifiers(),
                                                                  seized())) {
      return;
    }

    logitech_hidpp_button_manager_->handle_physical_activity();
  }

  // Releases held buttons and restores the controls.
  // This method should be called in the shared dispatcher thread while the device is still opened.
  void stop_logitech_hidpp_button() {
    if (logitech_hidpp_button_manager_) {
      logitech_hidpp_button_manager_->stop(seized());
    }
  }

  // Forgets the session without writing to the device.
  // This method should be called in the shared dispatcher thread after the device has been closed.
  void abandon_logitech_hidpp_button() {
    if (logitech_hidpp_button_manager_) {
      logitech_hidpp_button_manager_->abandon();
    }
  }

  device_id device_id_;
  pqrs::cf::cf_ptr<IOHIDDeviceRef> device_;
  pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration_;
  pqrs::not_null_shared_ptr_t<device_properties> device_properties_;
  connected_device_capabilities connected_device_capabilities_;
  pqrs::not_null_shared_ptr_t<pressed_keys_manager> pressed_keys_manager_;
  std::shared_ptr<hid_keyboard_caps_lock_led_state_manager> caps_lock_led_state_manager_;
  std::shared_ptr<hid_device_events_monitor> hid_device_events_monitor_;
  std::shared_ptr<std::atomic<bool>> wait_for_native_input_before_seize_ = std::make_shared<std::atomic<bool>>(false);
  std::unique_ptr<game_pad_stick_converter> game_pad_stick_converter_;
  std::shared_ptr<hid_report_only_events::logitech::hidpp::button::handler> logitech_hidpp_report_handler_;
  std::shared_ptr<logitech_hidpp_button_manager> logitech_hidpp_button_manager_;
  std::string device_name_;
  std::string device_short_name_;

  // For disabling the built in keyboard
  bool disabled_{false};

  // For ignoring all devices via EventViewer
  bool temporarily_ignore_{false};
  pqrs::signal_slot::scoped_connections hid_monitor_connections_;
  pqrs::signal_slot::scoped_connection pointing_motion_connection_;
  pqrs::signal_slot::scoped_connections logitech_hidpp_connections_;
};
} // namespace krbn::core_service::daemon::device_grabber_details
