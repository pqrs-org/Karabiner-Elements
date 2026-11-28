#pragma once

#include "../../../types.hpp"
#include "events_at_key_up.hpp"
#include "from_event.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace krbn::manipulator::manipulators::basic::manipulated_original_event {
class manipulated_original_event final {
public:
  manipulated_original_event(const std::vector<from_event>& from_events,
                             const std::unordered_set<modifier_flag>& from_mandatory_modifiers,
                             absolute_time_point key_down_time_stamp,
                             std::unordered_set<modifier_flag> key_down_modifier_flags,
                             std::unordered_set<modifier_flag> output_only_modifier_flags)
      : from_events_(from_events),
        from_mandatory_modifiers_(from_mandatory_modifiers),
        key_down_time_stamp_(key_down_time_stamp),
        key_down_modifier_flags_(key_down_modifier_flags),
        output_only_modifier_flags_(output_only_modifier_flags) {
  }

  [[nodiscard]] const std::vector<from_event>& get_from_events() const {
    return from_events_;
  }

  [[nodiscard]] const std::unordered_set<modifier_flag>& get_from_mandatory_modifiers() const {
    return from_mandatory_modifiers_;
  }

  struct mandatory_modifier_key_up final {
    event_queue::deferred_modifier_release_ids release_ids;
    event_queue::modifier_suppression_id suppression_id;
  };

  [[nodiscard]] std::unordered_map<modifier_flag, mandatory_modifier_key_up>& get_key_up_posted_from_mandatory_modifiers() {
    return key_up_posted_from_mandatory_modifiers_;
  }

  [[nodiscard]] absolute_time_point get_key_down_time_stamp() const {
    return key_down_time_stamp_;
  }

  [[nodiscard]] const std::unordered_set<modifier_flag>& get_key_down_modifier_flags() const {
    return key_down_modifier_flags_;
  }

  [[nodiscard]] const std::unordered_set<modifier_flag>& get_output_only_modifier_flags() const {
    return output_only_modifier_flags_;
  }

  [[nodiscard]] bool from_event_is_output_only_modifier() const {
    return std::ranges::any_of(
        from_events_,
        [&](const auto& from_event) {
          if (auto e = from_event.get_event().template get_if<momentary_switch_event>()) {
            if (auto modifier_flag = e->make_modifier_flag()) {
              return output_only_modifier_flags_.contains(*modifier_flag);
            }
          }
          return false;
        });
  }

  [[nodiscard]] bool get_alone() const {
    return alone_;
  }

  [[nodiscard]] bool get_halted() const {
    return halted_;
  }

  void set_halted() {
    halted_ = true;
  }

  [[nodiscard]] const events_at_key_up& get_events_at_key_up() const {
    return events_at_key_up_;
  }
  [[nodiscard]] events_at_key_up& get_events_at_key_up() {
    return const_cast<events_at_key_up&>(static_cast<const manipulated_original_event&>(*this).get_events_at_key_up());
  }

  [[nodiscard]] bool get_key_up_posted() const {
    return key_up_posted_;
  }

  void set_key_up_posted(bool value) {
    key_up_posted_ = true;
  }

  void unset_alone() {
    alone_ = false;
  }

  [[nodiscard]] bool from_event_exists(const from_event& from_event) const {
    return std::ranges::contains(from_events_, from_event);
  }

  [[nodiscard]] bool from_event_origin_exists(device_id device_id,
                                              const event_queue::event& original_event) const {
    return std::ranges::any_of(
        from_events_,
        [&](const auto& from_event) {
          return from_event.get_device_id() == device_id &&
                 from_event.get_original_event() == original_event;
        });
  }

  void erase_from_event(const from_event& from_event) {
    std::erase(from_events_, from_event);
  }

  void erase_from_events_by_device_id(device_id device_id) {
    std::erase_if(from_events_,
                  [&](const auto& from_event) {
                    return from_event.get_device_id() == device_id;
                  });
  }

  void erase_from_events_by_event(const event_queue::event& event) {
    std::erase_if(from_events_,
                  [&](const auto& from_event) {
                    return from_event.get_event() == event;
                  });
  }

private:
  std::vector<from_event> from_events_;
  std::unordered_set<modifier_flag> from_mandatory_modifiers_;
  std::unordered_map<modifier_flag, mandatory_modifier_key_up> key_up_posted_from_mandatory_modifiers_;
  absolute_time_point key_down_time_stamp_;
  std::unordered_set<modifier_flag> key_down_modifier_flags_;

  // Modifiers that belong only to outputs derived from the same physical
  // input. Preserve this provenance per modifier when they are transformed by
  // a downstream manipulator.
  std::unordered_set<modifier_flag> output_only_modifier_flags_;
  bool alone_{true};
  bool halted_{false};
  events_at_key_up events_at_key_up_;
  bool key_up_posted_{false};
};
} // namespace krbn::manipulator::manipulators::basic::manipulated_original_event
