#pragma once

#include "event_queue.hpp"
#include <pqrs/hash.hpp>

namespace krbn::manipulator::manipulators::basic::manipulated_original_event {
class from_event final {
public:
  from_event() = default;

  from_event(device_id device_id,
             const event_queue::event& event,
             const event_queue::event& original_event,
             const event_queue::deferred_modifier_release_id& deferred_modifier_release_id = {})
      : device_id_(device_id),
        event_(event),
        original_event_(original_event),
        deferred_modifier_release_id_(deferred_modifier_release_id) {
  }

  explicit from_event(const event_queue::entry& entry)
      : from_event(entry.get_device_id(),
                   entry.get_event(),
                   entry.get_original_event(),
                   entry.get_deferred_modifier_release_id()) {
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

  [[nodiscard]] const event_queue::deferred_modifier_release_id& get_deferred_modifier_release_id() const {
    return deferred_modifier_release_id_;
  }

  // Generated modifiers may share both the key code and the original event.
  // Include the release ID so each key_up matches only its own key_down.
  bool operator==(const from_event&) const = default;

private:
  device_id device_id_{0};
  event_queue::event event_;
  event_queue::event original_event_;
  event_queue::deferred_modifier_release_id deferred_modifier_release_id_;
};
} // namespace krbn::manipulator::manipulators::basic::manipulated_original_event

namespace std {
using krbn::manipulator::manipulators::basic::manipulated_original_event::from_event;

template <>
struct hash<from_event> final {
  std::size_t operator()(const from_event& value) const {
    std::size_t h = 0;

    pqrs::hash::combine(h, value.get_device_id());
    pqrs::hash::combine(h, value.get_event());
    pqrs::hash::combine(h, value.get_original_event());
    pqrs::hash::combine(h, value.get_deferred_modifier_release_id());

    return h;
  }
};
} // namespace std
