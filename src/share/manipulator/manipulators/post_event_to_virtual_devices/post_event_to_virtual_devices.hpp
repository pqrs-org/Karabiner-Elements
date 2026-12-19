#pragma once

#include "../../types.hpp"
#include "../base.hpp"
#include "caps_lock_led_override_manager.hpp"
#include "console_user_server_peer.hpp"
#include "key_event_dispatcher.hpp"
#include "keyboard_repeat_detector.hpp"
#include "krbn_notification_center.hpp"
#include "mouse_key_handler.hpp"
#include "notification_message_manager.hpp"
#include "queue.hpp"
#include "types.hpp"
#include <algorithm>
#include <pqrs/dispatcher.hpp>
#include <pqrs/karabiner/driverkit/virtual_hid_device_service.hpp>

namespace krbn::manipulator::manipulators::post_event_to_virtual_devices {
class post_event_to_virtual_devices final : public base, public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  post_event_to_virtual_devices(std::weak_ptr<console_user_server_peer> weak_console_user_server_peer,
                                std::weak_ptr<notification_message_manager> weak_notification_message_manager,
                                std::weak_ptr<caps_lock_led_override_manager> weak_caps_lock_led_override_manager,
                                std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher),
        weak_console_user_server_peer_(weak_console_user_server_peer),
        weak_notification_message_manager_(weak_notification_message_manager),
        weak_caps_lock_led_override_manager_(weak_caps_lock_led_override_manager),
        virtual_hid_keyboard_pressed_keys_manager_(std::make_shared<pressed_keys_manager>()),
        keyboard_suppression_(std::make_shared<keyboard_suppression>()),
        queue_(virtual_hid_keyboard_pressed_keys_manager_,
               keyboard_suppression_,
               weak_dispatcher) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          mouse_key_handler_ = std::make_unique<mouse_key_handler>(queue_, weak_dispatcher);
        });
  }

  post_event_to_virtual_devices(std::weak_ptr<console_user_server_peer> weak_console_user_server_peer,
                                std::weak_ptr<notification_message_manager> weak_notification_message_manager,
                                std::weak_ptr<caps_lock_led_override_manager> weak_caps_lock_led_override_manager)
      : post_event_to_virtual_devices(weak_console_user_server_peer,
                                      weak_notification_message_manager,
                                      weak_caps_lock_led_override_manager,
                                      pqrs::dispatcher::extra::get_shared_dispatcher()) {}

  ~post_event_to_virtual_devices() override {
    detach_from_dispatcher([this] {
      mouse_key_handler_ = nullptr;
    });
  }

  manipulate_result manipulate(event_queue::entry& front_input_event,
                               const event_queue::queue& input_event_queue,
                               std::shared_ptr<event_queue::queue> output_event_queue,
                               absolute_time_point now,
                               pipeline_output_state&,
                               std::shared_ptr<const pipeline_output_router> output_router = nullptr) override {
    if (output_event_queue) {
      if (front_input_event.get_validity() == validity::invalid) {
        return manipulate_result::passed;
      }

      // Sync HID with the LED reported by macOS. An explicit sticky Caps Lock
      // can override the LED until the sticky modifier is consumed.
      if (front_input_event.get_event().get_type() == event_queue::event::type::caps_lock_state_changed &&
          output_event_queue->get_output_modifier_flag_manager().sticky_size(modifier_flag::caps_lock) == 0) {
        if (auto state = front_input_event.get_event().get_integer_value()) {
          if (*state) {
            key_event_dispatcher_.insert_pressed_modifier_flag(modifier_flag::caps_lock);
          } else {
            key_event_dispatcher_.erase_pressed_modifier_flag(modifier_flag::caps_lock);
          }
        }
      }

      const auto modifier_sync = modifier_sync_for_event(front_input_event);
      if (modifier_sync == hid_modifier_sync::before_event) {
        key_event_dispatcher_.dispatch_modifier_key_event(output_event_queue->get_output_modifier_flag_manager(),
                                                          queue_,
                                                          front_input_event.get_event_time_stamp().get_time_stamp());
      }

      const auto* key = front_input_event.get_event().get_if<momentary_switch_event>();
      const auto modifier = key ? key->make_modifier_flag() : std::nullopt;
      const auto& modifier_flags = output_event_queue->get_output_modifier_flag_manager();

      // Note: output_event_queue::modifier_flag_manager_ will be changed by push_back_entry.
      output_event_queue->push_back_entry(front_input_event);
      front_input_event.set_validity(validity::invalid);
      if (modifier) {
        key_event_dispatcher_.update_lazy_modifier_release(*modifier, modifier_flags, front_input_event);
      }

      update_sticky_modifiers_notification_message(*output_event_queue);

      switch (front_input_event.get_event().get_type()) {
        case event_queue::event::type::momentary_switch_event:
          if (auto e = front_input_event.get_event().get_if<momentary_switch_event>()) {
            // logitech_hidpp_button is an input-only logical event and has no virtual HID representation.
            if (e->logitech_hidpp_button()) {
              break;
            }

            if (e->valid()) {
              if (e->pointing_button()) {
                post_pointing_input_report(front_input_event,
                                           output_event_queue);

              } else if (!e->modifier_flag()) {
                switch (front_input_event.get_event_type()) {
                  case event_type::key_down: {
                    const auto time_stamp = make_time_stamp_with_sleep_shortcut_delay_if_needed(
                        *e,
                        *output_event_queue,
                        front_input_event.get_event_time_stamp().get_time_stamp());

                    key_event_dispatcher_.dispatch_key_down_event(front_input_event,
                                                                  queue_,
                                                                  time_stamp);
                  } break;

                  case event_type::key_up:
                    key_event_dispatcher_.dispatch_key_up_event(front_input_event,
                                                                queue_,
                                                                front_input_event.get_event_time_stamp().get_time_stamp());
                    break;

                  case event_type::single:
                    break;
                }
              }
            }
          }
          break;

        case event_queue::event::type::pointing_motion:
          post_pointing_input_report(front_input_event,
                                     output_event_queue);
          break;

        case event_queue::event::type::shell_command:
          if (auto shell_command = front_input_event.get_event().get_shell_command()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              queue_.push_back_shell_command_event(*shell_command,
                                                   front_input_event.get_event_time_stamp().get_time_stamp());
            }
          }
          break;

        case event_queue::event::type::send_user_command:
          if (auto user_command = front_input_event.get_event().get_user_command()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              queue_.push_back_send_user_command_event(*user_command,
                                                       front_input_event.get_event_time_stamp().get_time_stamp());
            }
          }
          break;

        case event_queue::event::type::select_input_source:
          if (auto input_source_specifiers = front_input_event.get_event().get_input_source_specifiers()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              queue_.push_back_select_input_source_event(*input_source_specifiers,
                                                         front_input_event.get_event_time_stamp().get_time_stamp());
            }
          }
          break;

        case event_queue::event::type::set_notification_message:
          if (auto message = front_input_event.get_event().get_if<notification_message>()) {
            if (auto notification_message_manager = weak_notification_message_manager_.lock()) {
              notification_message_manager->async_set_notification_message(*message);
            }
          }
          break;

        case event_queue::event::type::set_caps_lock_led:
          if (auto value = front_input_event.get_event().get_if<set_caps_lock_led_value>()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              if (auto m = weak_caps_lock_led_override_manager_.lock()) {
                m->async_set_override(*value);
              }
            }
          }
          break;

        case event_queue::event::type::mouse_key:
          if (auto mouse_key = front_input_event.get_event().get_mouse_key()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              mouse_key_handler_->push_back_mouse_key(front_input_event.get_device_id(),
                                                      *mouse_key,
                                                      front_input_event.get_output_press_id(),
                                                      output_event_queue,
                                                      front_input_event.get_event_time_stamp().get_time_stamp());
            } else if (front_input_event.get_event_type() == event_type::key_up) {
              mouse_key_handler_->erase_mouse_key(front_input_event.get_device_id(),
                                                  *mouse_key,
                                                  front_input_event.get_output_press_id(),
                                                  output_event_queue,
                                                  front_input_event.get_event_time_stamp().get_time_stamp());
            }
          }
          break;

        case event_queue::event::type::software_function:
          if (auto e = front_input_event.get_event().get_if<software_function>()) {
            if (front_input_event.get_event_type() == event_type::key_down) {
              queue_.push_back_software_function_event(*e,
                                                       front_input_event.get_event_time_stamp().get_time_stamp());
            }
          }
          break;

        case event_queue::event::type::stop_keyboard_repeat:
          if (auto e = queue_.get_keyboard_repeat_detector().get_repeating_key()) {
            key_event_dispatcher_.release_key(*e,
                                              queue_,
                                              front_input_event.get_event_time_stamp().get_time_stamp());
          }
          break;

        case event_queue::event::type::system_preferences_properties_changed:
          if (auto properties = front_input_event.get_event().get_if<pqrs::osx::system_preferences::properties>()) {
            mouse_key_handler_->set_system_preferences_properties(*properties);
          }
          break;

        case event_queue::event::type::none:
        case event_queue::event::type::set_variable:
        case event_queue::event::type::sticky_modifier:
        case event_queue::event::type::caps_lock_matching_modifier:
        case event_queue::event::type::device_keys_and_pointing_buttons_are_released:
        case event_queue::event::type::cgeventtap_fallback_secure_input_started:
        case event_queue::event::type::device_grabbed:
        case event_queue::event::type::device_ungrabbed:
        case event_queue::event::type::caps_lock_state_changed:
        case event_queue::event::type::pointing_device_event_from_event_tap:
        case event_queue::event::type::scroll_event_from_event_tap:
        case event_queue::event::type::frontmost_application_changed:
        case event_queue::event::type::input_source_changed:
        case event_queue::event::type::virtual_hid_devices_state_changed:
          // Do nothing
          break;
      }

      if (modifier_sync == hid_modifier_sync::interrupted_release) {
        key_event_dispatcher_.dispatch_interrupted_modifier_release(*modifier,
                                                                    modifier_flags,
                                                                    queue_,
                                                                    front_input_event.get_event_time_stamp().get_time_stamp());
      } else if (modifier_sync == hid_modifier_sync::after_event) {
        key_event_dispatcher_.dispatch_modifier_key_event(modifier_flags,
                                                          queue_,
                                                          front_input_event.get_event_time_stamp().get_time_stamp());
      }
    }

    return manipulate_result::passed;
  }

  bool active() const override {
    return !queue_.empty();
  }

  bool needs_virtual_hid_pointing() const override {
    return false;
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const override {
    return false;
  }

  [[nodiscard]] bool has_input_to_interrupt(device_id device, const event_queue::queue& output) const override {
    return key_event_dispatcher_.has_lazy_modifier_release_for_device(device, output.get_output_modifier_flag_manager());
  }

  void handle_cgeventtap_fallback_secure_input_started_event(const event_queue::entry& input,
                                                             event_queue::queue& output) override {
    // A source key can be up already while its lazy modifier release still
    // waits for a HID report. Flush that release without syncing other devices.
    key_event_dispatcher_.dispatch_lazy_modifier_releases_for_device(
        input.get_device_id(),
        output.get_output_modifier_flag_manager(),
        queue_,
        input.get_event_time_stamp().get_time_stamp());
  }

  void handle_device_keys_and_pointing_buttons_are_released_event(const event_queue::entry& front_input_event,
                                                                  event_queue::queue& output_event_queue) override {
    // modifier flags

    key_event_dispatcher_.dispatch_modifier_key_event(output_event_queue.get_output_modifier_flag_manager(),
                                                      queue_,
                                                      front_input_event.get_event_time_stamp().get_time_stamp());

    // We have to keep sticky modifiers state except the caps lock
    // in order to keep the sticky modifiers state after all keys are released.
    //
    // About the exception of caps lock:
    // The caps lock will be handled as "toggle" in above dispatch_modifier_key_event.
    // In the following case, unless erasing sticky modifiers,
    // the caps lock sticky modifier will be erased at (3) and
    // caps lock event is not sent at (4).
    //
    // (1) sticky_modifier caps_lock true
    // (2) device_keys_and_pointing_buttons_are_released
    //     - usage::caps_lock is sent to turn caps lock on.
    // (3) sticky_modifier caps_lock false
    // (4) Another key is pressed
    //     - We need to send usage::caps_lock at here.

    output_event_queue.consume_output_sticky_caps_lock();

    update_sticky_modifiers_notification_message(output_event_queue);

    // pointing buttons

    {
      auto buttons = output_event_queue.get_pointing_button_manager().make_hid_report_buttons();
      if (pressed_buttons_ != buttons) {
        pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input report;
        report.buttons = buttons;
        queue_.emplace_back_pointing_input(report,
                                           event_type::key_up,
                                           front_input_event.get_event_time_stamp().get_time_stamp());

        // Save buttons for `handle_device_ungrabbed_event`.
        pressed_buttons_ = buttons;
      }
    }

    // mouse keys

    mouse_key_handler_->erase_mouse_keys_by_device_id(front_input_event.get_device_id(),
                                                      front_input_event.get_event_time_stamp().get_time_stamp());
  }

  void handle_device_ungrabbed_event(device_id device_id,
                                     const event_queue::queue& output_event_queue,
                                     absolute_time_point time_stamp) override {
    // Release pressed keys

    key_event_dispatcher_.dispatch_key_up_events_by_device_id(device_id,
                                                              queue_,
                                                              time_stamp);

    // Release buttons
    {
      auto buttons = output_event_queue.get_pointing_button_manager().make_hid_report_buttons();
      if (pressed_buttons_ != buttons) {
        pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input report;
        report.buttons = buttons;
        queue_.emplace_back_pointing_input(report,
                                           event_type::key_up,
                                           time_stamp);

        pressed_buttons_ = buttons;
      }
    }

    // Release modifiers

    key_event_dispatcher_.dispatch_modifier_key_event(output_event_queue.get_output_modifier_flag_manager(),
                                                      queue_,
                                                      time_stamp);

    // Release mouse_key_handler_

    mouse_key_handler_->erase_mouse_keys_by_device_id(device_id,
                                                      time_stamp);
  }

  void handle_pointing_device_event_from_event_tap(const event_queue::entry& front_input_event,
                                                   event_queue::queue& output_event_queue) override {
    if (front_input_event.get_event_type() != event_type::key_up && allows_modifier_sync_for_pointing()) {
      key_event_dispatcher_.dispatch_modifier_key_event(output_event_queue.get_output_modifier_flag_manager(),
                                                        queue_,
                                                        front_input_event.get_event_time_stamp().get_time_stamp());
    }
  }

  void set_validity(validity value) override {
    // This manipulator is always valid.
  }

  void set_cgeventtap_fallback_enabled(bool value) {
    keyboard_suppression_->set_expired_log_enabled(value);
    queue_.set_cgeventtap_fallback_enabled(value);
  }

  void set_sleep_shortcut_delay(std::chrono::milliseconds value) {
    sleep_shortcut_delay_ = value;
  }

  void async_post_events(std::weak_ptr<pqrs::karabiner::driverkit::virtual_hid_device_service::client> weak_virtual_hid_device_service_client) {
    enqueue_to_dispatcher(
        [this, weak_virtual_hid_device_service_client] {
          queue_.async_post_events(weak_virtual_hid_device_service_client,
                                   weak_console_user_server_peer_);
        });
  }

  [[nodiscard]] pqrs::not_null_shared_ptr_t<pressed_keys_manager> get_virtual_hid_keyboard_pressed_keys_manager() const {
    return virtual_hid_keyboard_pressed_keys_manager_;
  }

  [[nodiscard]] pqrs::not_null_shared_ptr_t<keyboard_suppression> get_keyboard_suppression() const {
    return keyboard_suppression_;
  }

  void clear_virtual_hid_keyboard_pressed_keys() {
    virtual_hid_keyboard_pressed_keys_manager_->clear();
  }

  void set_virtual_hid_keyboard_reports_enabled(bool enabled) {
    queue_.set_keyboard_reports_enabled(enabled);
  }

  void set_virtual_hid_pointing_reports_enabled(bool enabled) {
    queue_.set_pointing_reports_enabled(enabled);
  }

  [[nodiscard]] const queue& get_queue() const {
    return queue_;
  }

  void clear_queue() {
    return queue_.clear();
  }

private:
  enum class hid_modifier_sync {
    none,
    before_event,
    after_event,
    interrupted_release,
  };

  [[nodiscard]] bool allows_modifier_sync_for_pointing() const {
    // Syncing on pointer motion can make Control+F -> Right Arrow repeat
    // with Control again, restore Option while a remapped mouse button is
    // held, or interrupt a scroll generated by an active mouse key.
    return !queue_.get_keyboard_repeat_detector().is_repeating() &&
           pressed_buttons_.empty() &&
           !mouse_key_handler_->active();
  }

  [[nodiscard]] hid_modifier_sync modifier_sync_for_event(const event_queue::entry& entry) const {
    if (auto key = entry.get_event().get_if<momentary_switch_event>()) {
      // Plain vk_none only participates in matching. Explicit accompanying
      // modifiers can still use it to request a combined HID report.
      if (!key->valid() && !entry.get_sync_hid_modifiers()) {
        return hid_modifier_sync::none;
      }
      if (key->modifier_flag()) {
        // Flush the affected modifier alone. Restoring other lazy modifier
        // changes here can change a surviving key repeat or mouse drag.
        if (entry.get_interrupted() && entry.get_event_type() == event_type::key_up) {
          return hid_modifier_sync::interrupted_release;
        }
        return entry.get_lazy() ? hid_modifier_sync::none : hid_modifier_sync::after_event;
      }
    }

    if (entry.get_event_type() == event_type::key_down ||
        (entry.get_event().get_type() == event_queue::event::type::pointing_motion &&
         allows_modifier_sync_for_pointing())) {
      return hid_modifier_sync::before_event;
    }
    return hid_modifier_sync::none;
  }

  [[nodiscard]] absolute_time_point make_time_stamp_with_sleep_shortcut_delay_if_needed(
      const momentary_switch_event& event,
      const event_queue::queue& output_event_queue,
      absolute_time_point time_stamp) const {
    const auto usage_pair = event.get_usage_pair();
    const auto usage_page = usage_pair.get_usage_page();
    const auto usage = usage_pair.get_usage();

    //
    // command+option+power or command+option+eject
    //

    const auto power_or_eject =
        (usage_page == pqrs::hid::usage_page::keyboard_or_keypad &&
         usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_power) ||
        (usage_page == pqrs::hid::usage_page::consumer &&
         (usage == pqrs::hid::usage::consumer::power ||
          usage == pqrs::hid::usage::consumer::eject));

    if (power_or_eject) {
      const auto& modifier_flag_manager = output_event_queue.get_output_modifier_flag_manager();
      const auto option_pressed =
          modifier_flag_manager.is_pressed(modifier_flag::left_option) ||
          modifier_flag_manager.is_pressed(modifier_flag::right_option);
      const auto command_pressed =
          modifier_flag_manager.is_pressed(modifier_flag::left_command) ||
          modifier_flag_manager.is_pressed(modifier_flag::right_command);

      if (option_pressed && command_pressed) {
        return make_time_stamp_with_sleep_shortcut_delay(time_stamp);
      }
    }

    //
    // escape at the login window
    //

    if (usage_page == pqrs::hid::usage_page::keyboard_or_keypad &&
        usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_escape) {
      const auto& bundle_identifier =
          output_event_queue.get_manipulator_environment().get_frontmost_application().get_bundle_identifier();

      // Escape puts macOS to sleep at the login window, so delay its key-down event
      // to prevent the following key-up event from waking macOS immediately.
      if (bundle_identifier &&
          *bundle_identifier == "com.apple.loginwindow") {
        return make_time_stamp_with_sleep_shortcut_delay(time_stamp);
      }
    }

    return time_stamp;
  }

  [[nodiscard]] absolute_time_point make_time_stamp_with_sleep_shortcut_delay(absolute_time_point time_stamp) const {
    return time_stamp +
           pqrs::osx::chrono::make_absolute_time_duration(sleep_shortcut_delay_);
  }

  void post_pointing_input_report(event_queue::entry& front_input_event,
                                  std::shared_ptr<event_queue::queue> output_event_queue) {
    pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input report;
    report.buttons = output_event_queue->get_pointing_button_manager().make_hid_report_buttons();

    if (auto pointing_motion = front_input_event.get_event().get_pointing_motion()) {
      report.x = pointing_motion->get_x();
      report.y = pointing_motion->get_y();
      report.vertical_wheel = pointing_motion->get_vertical_wheel();
      report.horizontal_wheel = pointing_motion->get_horizontal_wheel();
    }

    queue_.emplace_back_pointing_input(report,
                                       front_input_event.get_event_type(),
                                       front_input_event.get_event_time_stamp().get_time_stamp());

    // Save buttons for `handle_device_ungrabbed_event`.
    pressed_buttons_ = report.buttons;
  }

  void update_sticky_modifiers_notification_message(const event_queue::queue& output_event_queue) {
    if (auto notification_message_manager = weak_notification_message_manager_.lock()) {
      auto c = output_event_queue.get_manipulator_environment().get_core_configuration();
      if (c->get_selected_profile().get_virtual_hid_keyboard()->get_indicate_sticky_modifier_keys_state()) {
        notification_message_manager->async_update_sticky_modifiers_message(output_event_queue.get_output_modifier_flag_manager());
      } else {
        notification_message_manager->async_clear_sticky_modifiers_message();
      }
    }
  }

  std::weak_ptr<console_user_server_peer> weak_console_user_server_peer_;
  std::weak_ptr<notification_message_manager> weak_notification_message_manager_;
  std::weak_ptr<caps_lock_led_override_manager> weak_caps_lock_led_override_manager_;

  // Manages the list of keys that are currently pressed.
  // This is needed for the following two reasons when enable_cgeventtap_fallback is enabled.
  //
  // - CGEventTap cannot receive key events while secure_event_input is enabled.
  //   For example, if you press the return key in Terminal to run `sudo ls`,
  //   the key_up event for the return key will not be received.
  //   In that case, when a virtual device is being operated via the CGEventTap fallback,
  //   unintended key repeat for the return key can occur.
  //   The pipeline releases CGEventTap output when secure_event_input becomes enabled.
  //
  // - CGEventTap also receives key-repeat events. When processing via the CGEventTap fallback,
  //   CGEventTap receives the following two kinds of key-repeat events:
  //
  //   1. Repeats of the original pre-remapping key events from the physical keyboard.
  //   2. Repeats of the post-remapping key events from the virtual device.
  //
  //   The former must be blocked, while the latter must pass through.
  //   Ideally we would pass through only repeats originating from the virtual device,
  //   but CGEventTap does not provide enough hardware-origin information to distinguish them directly.
  //   Therefore, we use the following approach: allow repeats only for keys that are currently pressed
  //   on the virtual device, which requires remembering the pressed keys.
  //
  //   As a side effect of this approach, unmodified key events can repeat twice as fast because
  //   identical events are generated by both the physical device and the virtual device.
  //   This is unavoidable.
  pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager_;

  pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression_;

  queue queue_;
  std::chrono::milliseconds sleep_shortcut_delay_{500};
  key_event_dispatcher key_event_dispatcher_;
  std::unique_ptr<mouse_key_handler> mouse_key_handler_;
  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::buttons pressed_buttons_;
};
} // namespace krbn::manipulator::manipulators::post_event_to_virtual_devices
