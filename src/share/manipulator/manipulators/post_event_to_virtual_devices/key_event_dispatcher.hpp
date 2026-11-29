#pragma once

#include "../from_event.hpp"
#include "queue.hpp"

namespace krbn::manipulator::manipulators::post_event_to_virtual_devices {
class key_event_dispatcher final {
public:
  void dispatch_key_down_event(const event_queue::entry& entry,
                               queue& queue,
                               absolute_time_point time_stamp) {
    const from_event source(entry);
    const auto already_held = key_event_exists(source.get_event());

    if (!std::ranges::contains(pressed_keys_, source)) {
      pressed_keys_.push_back(source);
    }
    if (!already_held) {
      enqueue_key_event(entry.get_event().get_if<momentary_switch_event>()->get_usage_pair(),
                        event_type::key_down,
                        queue,
                        time_stamp);
    }
  }

  void dispatch_key_up_event(const event_queue::entry& entry,
                             queue& queue,
                             absolute_time_point time_stamp) {
    if (std::erase(pressed_keys_, from_event(entry)) && !key_event_exists(entry.get_event())) {
      enqueue_key_event(entry.get_event().get_if<momentary_switch_event>()->get_usage_pair(),
                        event_type::key_up,
                        queue,
                        time_stamp);
    }
  }

  // Stopping repeat or toggling Caps Lock deliberately ends all holds of this key.
  void release_key(const momentary_switch_event& key,
                   queue& queue,
                   absolute_time_point time_stamp) {
    const event_queue::event event(key);
    if (std::erase_if(pressed_keys_, [&](const auto& source) {
          return source.get_event() == event;
        })) {
      enqueue_key_event(key.get_usage_pair(),
                        event_type::key_up,
                        queue,
                        time_stamp);
    }
  }

  void dispatch_modifier_key_event(const modifier_flag_manager& modifier_flag_manager,
                                   queue& queue,
                                   absolute_time_point time_stamp) {
    auto modifier_flags = {
        // General modifier keys
        modifier_flag::left_control,
        modifier_flag::left_shift,
        modifier_flag::left_option,
        modifier_flag::left_command,
        modifier_flag::right_control,
        modifier_flag::right_shift,
        modifier_flag::right_option,
        modifier_flag::right_command,
        modifier_flag::fn,
        // Lock keys
        modifier_flag::caps_lock,
    };
    for (const auto& m : modifier_flags) {
      bool pressed = pressed_modifier_flags_.find(m) != std::end(pressed_modifier_flags_);
      bool send_caps_lock = false;

      if (modifier_flag_manager.is_pressed(m)) {
        if (!pressed) {
          if (m == modifier_flag::caps_lock) {
            send_caps_lock = true;
          } else {
            momentary_switch_event e(m);
            if (e.valid()) {
              enqueue_key_event(e.get_usage_pair(),
                                event_type::key_down,
                                queue,
                                time_stamp);
            }
          }
          pressed_modifier_flags_.insert(m);
        }

      } else {
        if (pressed) {
          if (m == modifier_flag::caps_lock) {
            send_caps_lock = true;
          } else {
            momentary_switch_event e(m);
            if (e.valid()) {
              enqueue_key_event(e.get_usage_pair(),
                                event_type::key_up,
                                queue,
                                time_stamp);
            }
          }
          pressed_modifier_flags_.erase(m);
        }
      }

      //
      // caps_lock handling
      //

      if (send_caps_lock) {
        momentary_switch_event e(modifier_flag::caps_lock);

        release_key(e,
                    queue,
                    time_stamp);

        enqueue_key_event(e.get_usage_pair(),
                          event_type::key_down,
                          queue,
                          time_stamp);
        enqueue_key_event(e.get_usage_pair(),
                          event_type::key_up,
                          queue,
                          time_stamp);
      }
    }
  }

  void dispatch_key_up_events_by_device_id(device_id device_id,
                                           queue& queue,
                                           absolute_time_point time_stamp) {
    for (auto it = pressed_keys_.begin(); it != pressed_keys_.end();) {
      if (it->get_device_id() != device_id) {
        ++it;
        continue;
      }
      const auto event = it->get_event();
      it = pressed_keys_.erase(it);
      if (!key_event_exists(event)) {
        enqueue_key_event(event.get_if<momentary_switch_event>()->get_usage_pair(),
                          event_type::key_up,
                          queue,
                          time_stamp);
      }
    }
  }

  void insert_pressed_modifier_flag(modifier_flag modifier_flag) {
    pressed_modifier_flags_.insert(modifier_flag);
  }

  void erase_pressed_modifier_flag(modifier_flag modifier_flag) {
    pressed_modifier_flags_.erase(modifier_flag);
  }

private:
  [[nodiscard]] bool key_event_exists(const event_queue::event& event) const {
    return std::ranges::contains(pressed_keys_, event, &from_event::get_event);
  }

  void enqueue_key_event(const pqrs::hid::usage_pair& usage_pair,
                         event_type event_type,
                         queue& queue,
                         absolute_time_point time_stamp) const {
    queue.emplace_back_key_event(usage_pair, event_type, time_stamp);
  }

  std::vector<from_event> pressed_keys_;
  std::unordered_set<modifier_flag> pressed_modifier_flags_;
};
} // namespace krbn::manipulator::manipulators::post_event_to_virtual_devices
