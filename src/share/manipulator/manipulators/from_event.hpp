#pragma once

#include "event_queue.hpp"
#include <pqrs/hash.hpp>
#include <utility>

namespace krbn::manipulator::manipulators {
class from_event final {
public:
  from_event() = default;

  from_event(device_id device_id,
             const event_queue::event& event,
             const event_queue::output_press_id& output_press_id = {},
             event_queue::press_source_devices source_devices = {})
      : device_id_(device_id),
        event_(event),
        output_press_id_(output_press_id),
        source_devices_(std::move(source_devices)) {
  }

  explicit from_event(const event_queue::entry& entry)
      : from_event(entry.get_device_id(),
                   entry.get_event(),
                   entry.get_output_press_id(),
                   entry.get_press_tracking().get_source_devices()) {
  }

  [[nodiscard]] device_id get_device_id() const {
    return device_id_;
  }

  [[nodiscard]] const event_queue::event& get_event() const {
    return event_;
  }

  [[nodiscard]] const event_queue::output_press_id& get_output_press_id() const {
    return output_press_id_;
  }

  [[nodiscard]] const event_queue::press_source_devices& get_source_devices() const {
    return source_devices_;
  }

  [[nodiscard]] bool has_source_device(device_id device) const {
    return source_devices_ ? source_devices_->contains(device) : device_id_ == device;
  }

  // Generated presses can share the device and key code.
  // Include their identities so each key_up matches its own key_down.
  bool operator==(const from_event& other) const {
    return device_id_ == other.device_id_ &&
           event_ == other.event_ &&
           output_press_id_ == other.output_press_id_;
  }

private:
  device_id device_id_{0};
  event_queue::event event_;
  event_queue::output_press_id output_press_id_;
  event_queue::press_source_devices source_devices_;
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
    pqrs::hash::combine(h, value.get_output_press_id());

    return h;
  }
};
} // namespace std
