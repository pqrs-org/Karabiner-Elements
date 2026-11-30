#pragma once

#include "types/device_id.hpp"
#include <memory>
#include <unordered_set>
#include <utility>
#include <variant>

namespace krbn::event_queue {

// A press and its matching release share this identity.
struct output_press final {
  enum class kind {
    key,
    deferred_modifier,
  };

  // A key refers to the press it was remapped from. A deferred modifier
  // refers to the key it accompanies.
  std::shared_ptr<const output_press> parent;
  kind type{kind::key};
};
using output_press_id = std::shared_ptr<const output_press>;
using output_press_ids = std::unordered_set<output_press_id>;
// A generated press can come from several devices even though its events
// use one device ID. Keep that provenance separate from modifier ancestry.
using press_source_devices = std::shared_ptr<const std::unordered_set<device_id>>;

[[nodiscard]] inline bool is_deferred_modifier_press(const output_press_id& press) {
  return press && press->type == output_press::kind::deferred_modifier;
}

[[nodiscard]] inline output_press_id associated_output_press(const output_press_id& press) {
  return is_deferred_modifier_press(press) ? press->parent : press;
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
};

class press_tracking_data final {
private:
  struct press_transition final {
    output_press_id id;
    press_source_devices source_devices;
    bool output_only_modifier{false};
  };

public:
  press_tracking_data() = default;

  press_tracking_data(output_press_id id, press_source_devices source_devices = {})
      : transition_(press_transition{std::move(id), std::move(source_devices)}) {
  }

  press_tracking_data(modifier_suppression_event suppression)
      : transition_(std::move(suppression)) {
  }

  // A short output-only modifier can share its associated key's ID.
  [[nodiscard]] static press_tracking_data make_output_only_modifier(
      output_press_id id = {}, press_source_devices source_devices = {}) {
    return press_tracking_data(press_transition{std::move(id), std::move(source_devices), true});
  }

  [[nodiscard]] const output_press_id& get_output_press_id() const {
    if (const auto* suppression = get_modifier_suppression()) {
      return suppression->output_press_id;
    }
    return std::get<press_transition>(transition_).id;
  }

  // An empty snapshot means the event's device is its only source.
  [[nodiscard]] press_source_devices get_source_devices() const {
    if (const auto* press = std::get_if<press_transition>(&transition_)) {
      return press->source_devices;
    }
    const auto& suppression = std::get<modifier_suppression_event>(transition_).suppression_id;
    return suppression ? suppression->source_devices : press_source_devices{};
  }

  [[nodiscard]] bool is_output_only_modifier() const {
    const auto* press = std::get_if<press_transition>(&transition_);
    return (press && press->output_only_modifier) || is_deferred_modifier_press(get_output_press_id());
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
  explicit press_tracking_data(press_transition transition)
      : transition_(std::move(transition)) {
  }

  std::variant<press_transition, modifier_suppression_event> transition_{press_transition{}};
};

} // namespace krbn::event_queue
