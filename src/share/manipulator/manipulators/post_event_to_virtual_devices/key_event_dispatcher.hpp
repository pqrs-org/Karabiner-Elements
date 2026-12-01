#pragma once

#include "../from_event.hpp"
#include "queue.hpp"
#include <algorithm>
#include <map>
#include <unordered_set>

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
      const auto& key = *entry.get_event().get_if<momentary_switch_event>();
      enqueue_key_event(key.get_usage_pair(),
                        event_type::key_down,
                        queue,
                        time_stamp);
    }
  }

  void dispatch_key_up_event(const event_queue::entry& entry,
                             queue& queue,
                             absolute_time_point time_stamp) {
    if (std::erase(pressed_keys_, from_event(entry)) &&
        !key_event_exists(entry.get_event())) {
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
    for (auto modifier : {
             modifier_flag::left_control,
             modifier_flag::left_shift,
             modifier_flag::left_option,
             modifier_flag::left_command,
             modifier_flag::right_control,
             modifier_flag::right_shift,
             modifier_flag::right_option,
             modifier_flag::right_command,
             modifier_flag::fn,
         }) {
      const bool pressed = modifier_flag_manager.is_pressed(modifier);
      if (pressed == pressed_modifier_flags_.contains(modifier)) {
        // A sync also acknowledges the current modifier when no report is needed.
        lazy_modifier_releases_.erase(modifier);
        continue;
      }
      dispatch_regular_modifier(modifier, pressed, queue, time_stamp);
    }
    dispatch_caps_lock(modifier_flag_manager, queue, time_stamp);
  }

  void dispatch_interrupted_modifier_release(modifier_flag modifier,
                                             const modifier_flag_manager& modifier_flags,
                                             queue& queue,
                                             absolute_time_point time_stamp) {
    if (pressed_modifier_flags_.contains(modifier) &&
        !modifier_flags.is_pressed(modifier)) {
      dispatch_regular_modifier(modifier, false, queue, time_stamp);
    }
  }

  void update_lazy_modifier_release(modifier_flag modifier,
                                    const modifier_flag_manager& modifier_flags,
                                    const event_queue::entry& entry) {
    // Keep pending releases through a lazy re-press which may end before HID sync.
    if (!modifier_flags.is_pressed(modifier) &&
        entry.get_lazy() &&
        entry.get_event_type() == event_type::key_up &&
        entry.get_output_press_id() &&
        !entry.get_modifier_suppression() &&
        pressed_modifier_flags_.contains(modifier)) {
      // A temporary suppression can make the logical modifier inactive
      // before its source key is released.
      auto& devices = lazy_modifier_releases_[modifier];
      if (const auto sources = entry.get_press_tracking().get_source_devices()) {
        devices.insert(sources->begin(), sources->end());
      } else {
        devices.insert(entry.get_device_id());
      }
    }
  }

  [[nodiscard]] bool has_lazy_modifier_release_for_device(device_id device,
                                                          const modifier_flag_manager& modifier_flags) const {
    return std::ranges::any_of(lazy_modifier_releases_, [&](const auto& release) {
      return release.second.contains(device) &&
             !modifier_flags.is_pressed(release.first);
    });
  }

  void dispatch_lazy_modifier_releases_for_device(device_id device,
                                                  const modifier_flag_manager& modifier_flags,
                                                  queue& queue,
                                                  absolute_time_point time_stamp) {
    for (auto it = lazy_modifier_releases_.begin(); it != lazy_modifier_releases_.end();) {
      auto current = it++;
      const auto modifier = current->first;
      auto& devices = current->second;
      if (devices.erase(device)) {
        if (devices.empty()) {
          lazy_modifier_releases_.erase(current);
        }
        dispatch_interrupted_modifier_release(modifier, modifier_flags, queue, time_stamp);
      }
    }
  }

  void dispatch_caps_lock(const modifier_flag_manager& modifier_flag_manager,
                          queue& queue,
                          absolute_time_point time_stamp) {
    constexpr auto modifier = modifier_flag::caps_lock;
    const bool pressed = modifier_flag_manager.is_caps_lock_pressed_for_hid();
    if (pressed == pressed_modifier_flags_.contains(modifier)) {
      return;
    }

    if (pressed) {
      pressed_modifier_flags_.insert(modifier);
    } else {
      pressed_modifier_flags_.erase(modifier);
    }

    momentary_switch_event key(modifier);
    release_key(key,
                queue,
                time_stamp);
    enqueue_key_event(key.get_usage_pair(),
                      event_type::key_down,
                      queue,
                      time_stamp);
    enqueue_key_event(key.get_usage_pair(),
                      event_type::key_up,
                      queue,
                      time_stamp);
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
  void dispatch_regular_modifier(modifier_flag modifier,
                                 bool pressed,
                                 queue& queue,
                                 absolute_time_point time_stamp) {
    lazy_modifier_releases_.erase(modifier);
    momentary_switch_event key(modifier);
    if (key.valid()) {
      enqueue_key_event(key.get_usage_pair(),
                        pressed ? event_type::key_down : event_type::key_up,
                        queue,
                        time_stamp);
    }
    if (pressed) {
      pressed_modifier_flags_.insert(modifier);
    } else {
      pressed_modifier_flags_.erase(modifier);
    }
  }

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
  std::map<modifier_flag, std::unordered_set<device_id>> lazy_modifier_releases_;
};
} // namespace krbn::manipulator::manipulators::post_event_to_virtual_devices
