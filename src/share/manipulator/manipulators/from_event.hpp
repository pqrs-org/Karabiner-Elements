#pragma once

#include "event_queue.hpp"
#include <pqrs/hash.hpp>

namespace krbn::manipulator::manipulators {
class from_event final {
public:
  from_event() = default;

  from_event(device_id device_id,
             const event_queue::event& event,
             const event_queue::event& original_event,
             const event_queue::output_press_id& output_press_id = {})
      : device_id_(device_id),
        event_(event),
        original_event_(original_event),
        output_press_id_(output_press_id) {
  }

  explicit from_event(const event_queue::entry& entry)
      : from_event(entry.get_device_id(),
                   entry.get_event(),
                   entry.get_original_event(),
                   entry.get_output_press_id()) {
  }

  [[nodiscard]] device_id get_device_id() const {
    return device_id_;
  }

  [[nodiscard]] const event_queue::event& get_event() const {
    return event_;
  }

  [[nodiscard]] const event_queue::event& get_original_event() const {
    return original_event_;
  }

  [[nodiscard]] const event_queue::output_press_id& get_output_press_id() const {
    return output_press_id_;
  }

  // Generated presses can share the device, key code, and original event.
  // Include their identities so each key_up matches its own key_down.
  bool operator==(const from_event&) const = default;

private:
  device_id device_id_{0};
  event_queue::event event_;
  event_queue::event original_event_;
  event_queue::output_press_id output_press_id_;
};
} // namespace krbn::manipulator::manipulators

namespace std {
using krbn::manipulator::manipulators::from_event;

template <>
struct hash<from_event> final {
  std::size_t operator()(const from_event& value) const {
    std::size_t h = 0;

    pqrs::hash::combine(h, value.get_device_id());
    pqrs::hash::combine(h, value.get_event());
    pqrs::hash::combine(h, value.get_original_event());
    pqrs::hash::combine(h, value.get_output_press_id());

    return h;
  }
};
} // namespace std
