#pragma once

#include "types/device_id.hpp"
#include <memory>
#include <optional>
#include <unordered_set>
#include <utility>
#include <variant>

namespace krbn::event_queue {

// A press and its matching release share this identity.
struct output_press final {
  // A remapped key refers to the press it was remapped from.
  std::shared_ptr<const output_press> parent;
  std::shared_ptr<const output_press> associated_output;
  bool output_only_modifier{false};
  bool deferred_modifier_release{false};
  // A replacement can emit on a different device from its trigger.
  std::optional<device_id> parent_device_id;
};
using output_press_id = std::shared_ptr<const output_press>;
using output_press_ids = std::unordered_set<output_press_id>;
// A generated press can come from several devices even though its events
// use one device ID. Keep that provenance separate from modifier ancestry.
using press_source_devices = std::shared_ptr<const std::unordered_set<device_id>>;

[[nodiscard]] inline bool is_deferred_modifier_press(const output_press_id& press) {
  return press && press->deferred_modifier_release;
}

[[nodiscard]] inline output_press_id associated_output_press(const output_press_id& press) {
  return press && press->associated_output ? press->associated_output : press;
}

// Modifier lookup can continue through a remap or through the key a modifier accompanies.
[[nodiscard]] inline const output_press_id& previous_associated_output(const output_press& press) {
  return press.parent ? press.parent : press.associated_output;
}

[[nodiscard]] inline output_press_id make_accompanying_modifier_press(
    const output_press_id& associated_output,
    bool output_only_modifier,
    bool deferred_modifier_release = false,
    const output_press_id& source_press = {},
    std::optional<device_id> source_device_id = std::nullopt) {
  return std::make_shared<const output_press>(output_press{
      .parent = source_press,
      .associated_output = associated_output,
      .output_only_modifier = output_only_modifier,
      .deferred_modifier_release = deferred_modifier_release,
      .parent_device_id = source_device_id,
  });
}

[[nodiscard]] inline bool has_output_press_origin(const output_press_id& press,
                                                  const output_press_id& origin) {
  for (auto current = press.get(); current; current = current->parent.get()) {
    if (current == origin.get()) {
      return true;
    }
  }
  return false;
}

// A temporary key_up and its restoring key_down share this identity.
// Several rules can suppress a single generated press at the same time.
struct modifier_suppression final {
  press_source_devices source_devices;
};
using modifier_suppression_id = std::shared_ptr<const modifier_suppression>;

struct modifier_suppression_event final {
  event_queue::output_press_id output_press_id;
  modifier_suppression_id suppression_id;
  // Whether this transition changed the press in the queue that received it.
  bool changes_press{true};
  // Snapshot changes affect existing presses without becoming rule input.
  bool state_only{false};
};

class press_tracking_data final {
private:
  struct press_transition final {
    output_press_id id;
    press_source_devices source_devices;
  };

  struct modifier_adjustment final {
    output_press_id associated_output;
    press_source_devices source_devices;
    bool output_only;
  };

public:
  press_tracking_data() = default;

  press_tracking_data(output_press_id id, press_source_devices source_devices = {})
      : transition_(press_transition{std::move(id), std::move(source_devices)}) {
  }

  press_tracking_data(modifier_suppression_event suppression)
      : transition_(std::move(suppression)) {
  }

  [[nodiscard]] static press_tracking_data make_output_only_modifier_adjustment(
      output_press_id associated_output = {},
      press_source_devices source_devices = {}) {
    return press_tracking_data(modifier_adjustment{
        .associated_output = std::move(associated_output),
        .source_devices = std::move(source_devices),
        .output_only = true,
    });
  }

  [[nodiscard]] static press_tracking_data make_regular_modifier_adjustment() {
    return press_tracking_data(modifier_adjustment{
        .output_only = false,
    });
  }

  [[nodiscard]] bool is_modifier_adjustment() const {
    return std::holds_alternative<modifier_adjustment>(transition_);
  }

  [[nodiscard]] const output_press_id& get_output_press_id() const {
    if (const auto* press = std::get_if<press_transition>(&transition_)) {
      return press->id;
    }
    if (const auto* suppression = get_modifier_suppression()) {
      return suppression->output_press_id;
    }
    static const output_press_id no_press;
    return no_press;
  }

  [[nodiscard]] output_press_id get_associated_output_press_id() const {
    if (const auto* adjustment = std::get_if<modifier_adjustment>(&transition_)) {
      return adjustment->associated_output;
    }
    return associated_output_press(get_output_press_id());
  }

  // An empty snapshot means the event's device is its only source.
  [[nodiscard]] press_source_devices get_source_devices() const {
    if (const auto* press = std::get_if<press_transition>(&transition_)) {
      return press->source_devices;
    }
    if (const auto* adjustment = std::get_if<modifier_adjustment>(&transition_)) {
      return adjustment->source_devices;
    }
    const auto& suppression = std::get<modifier_suppression_event>(transition_).suppression_id;
    return suppression ? suppression->source_devices : press_source_devices{};
  }

  [[nodiscard]] bool is_output_only_modifier() const {
    if (const auto* adjustment = std::get_if<modifier_adjustment>(&transition_)) {
      return adjustment->output_only;
    }
    const auto& id = get_output_press_id();
    return id && id->output_only_modifier;
  }

  [[nodiscard]] const modifier_suppression_event* get_modifier_suppression() const {
    return std::get_if<modifier_suppression_event>(&transition_);
  }

  void set_modifier_suppression_changes_press(bool changed) {
    if (auto* suppression = std::get_if<modifier_suppression_event>(&transition_)) {
      suppression->changes_press = changed;
    }
  }

private:
  explicit press_tracking_data(modifier_adjustment adjustment)
      : transition_(std::move(adjustment)) {
  }

  std::variant<press_transition, modifier_suppression_event, modifier_adjustment> transition_{press_transition{}};
};

} // namespace krbn::event_queue
