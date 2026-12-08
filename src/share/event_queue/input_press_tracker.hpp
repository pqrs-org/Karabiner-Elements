#pragma once

#include "queue.hpp"
#include <algorithm>
#include <optional>
#include <unordered_map>
#include <vector>

namespace krbn::event_queue {
class input_press_tracker final {
public:
  // A disengaged result rejects an unbalanced transition. An engaged result
  // with no ID passes an event that does not start or end a press.
  [[nodiscard]] std::optional<output_press_id> track(device_id device,
                                                     const event& input,
                                                     event_type type,
                                                     bool release_only = false) {
    const auto* key = input.get_if<momentary_switch_event>();
    if (release_only && (!key || !key->valid() || type != event_type::key_up)) {
      return std::nullopt;
    }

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

  void push_cgeventtap_fallback_secure_input_started(queue& output,
                                                     entry::parameters boundary) {
    auto device_presses = presses_.extract(boundary.device_id);
    if (device_presses) {
      boundary.event = event::make_cgeventtap_fallback_secure_input_started_event(true);
      // Use a stable order when several releases have the same timestamp.
      std::vector<std::pair<momentary_switch_event, output_press_id>> releases(
          device_presses.mapped().begin(), device_presses.mapped().end());
      std::ranges::sort(releases, {}, &std::pair<momentary_switch_event, output_press_id>::first);
      for (const auto& [key, id] : releases) {
        output.emplace_back_entry({
            .device_id = boundary.device_id,
            .event_time_stamp = boundary.event_time_stamp,
            .event = event(key),
            .event_type = event_type::key_up,
            .interrupted = true,
            .press_tracking = id,
        });
      }
    }
    output.emplace_back_entry(std::move(boundary));
  }

  void erase_device(device_id device) {
    presses_.erase(device);
  }

  [[nodiscard]] bool empty() const {
    return presses_.empty();
  }

  [[nodiscard]] bool has_press_other_than(device_id device, const momentary_switch_event& key) const {
    return std::ranges::any_of(presses_, [&](const auto& entry) {
      return entry.first != device || entry.second.size() != 1 || !entry.second.contains(key);
    });
  }

private:
  std::unordered_map<device_id, std::unordered_map<momentary_switch_event, output_press_id>> presses_;
};
} // namespace krbn::event_queue
