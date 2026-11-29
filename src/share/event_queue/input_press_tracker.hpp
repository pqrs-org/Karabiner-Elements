#pragma once

#include "event.hpp"
#include "output_press.hpp"
#include <optional>
#include <unordered_map>

namespace krbn::event_queue {
class input_press_tracker final {
public:
  // A disengaged result rejects an unbalanced transition. An engaged result
  // with no ID passes an event that does not start or end a press.
  [[nodiscard]] std::optional<output_press_id> track(device_id device,
                                                     const event& input,
                                                     event_type type) {
    const auto* key = input.get_if<momentary_switch_event>();
    if (!key || !key->valid() || type == event_type::single) {
      return output_press_id{};
    }

    if (type == event_type::key_down) {
      auto& presses = presses_[device];
      if (presses.contains(*key)) {
        return std::nullopt;
      }
      auto id = std::make_shared<const output_press>();
      presses.emplace(*key, id);
      return id;
    }

    if (auto device_presses = presses_.find(device); device_presses != presses_.end()) {
      auto press = device_presses->second.extract(*key);
      if (device_presses->second.empty()) {
        presses_.erase(device_presses);
      }
      if (press) {
        return std::move(press.mapped());
      }
    }
    return std::nullopt;
  }

  void erase_device(device_id device) {
    presses_.erase(device);
  }

private:
  std::unordered_map<device_id, std::unordered_map<momentary_switch_event, output_press_id>> presses_;
};
} // namespace krbn::event_queue
