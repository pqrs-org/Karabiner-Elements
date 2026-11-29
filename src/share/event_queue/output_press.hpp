#pragma once

#include <memory>
#include <unordered_set>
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

[[nodiscard]] inline bool is_deferred_modifier_press(const output_press_id& press) {
  return press && press->type == output_press::kind::deferred_modifier;
}

[[nodiscard]] inline output_press_id associated_output_press(const output_press_id& press) {
  return is_deferred_modifier_press(press) ? press->parent : press;
}

// A temporary key_up and its restoring key_down share this identity.
// Several rules can suppress a single generated press at the same time.
struct modifier_suppression final {};
using modifier_suppression_id = std::shared_ptr<const modifier_suppression>;

struct modifier_suppression_event final {
  event_queue::output_press_id output_press_id;
  modifier_suppression_id suppression_id;
  // Whether this transition changed the press in the queue that received it.
  bool changes_press{true};
};

// Short output-only modifier transitions can share an associated key ID
// without owning a deferred modifier release.
struct output_only_modifier_event final {
  event_queue::output_press_id output_press_id;
};

using press_tracking_data = std::variant<output_press_id, output_only_modifier_event, modifier_suppression_event>;

[[nodiscard]] inline const output_press_id& get_output_press_id(const press_tracking_data& tracking) {
  if (const auto* suppression = std::get_if<modifier_suppression_event>(&tracking)) {
    return suppression->output_press_id;
  }
  if (const auto* modifier = std::get_if<output_only_modifier_event>(&tracking)) {
    return modifier->output_press_id;
  }
  return std::get<output_press_id>(tracking);
}

} // namespace krbn::event_queue
