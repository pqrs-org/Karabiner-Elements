#pragma once

#include "event_queue/entry.hpp"
#include "modifier_flag_manager.hpp"
#include <pqrs/hash.hpp>
#include <unordered_map>
#include <unordered_set>

namespace krbn::event_queue {

// Owns the modifier states maintained by an event queue.
//
// `modifier_flag_manager` represents one stream of modifier changes. This
// class combines the streams needed by the event pipeline: the effective
// output state, the state shared by ordinary matching, and output-only state
// associated with a specific source event.
class modifier_state_manager final {
public:
  modifier_state_manager(const modifier_state_manager&) = delete;

  modifier_state_manager() = default;

  [[nodiscard]] const modifier_flag_manager& get_output_state() const {
    return output_state_;
  }

  [[nodiscard]] modifier_flag_manager& get_output_state() {
    return const_cast<modifier_flag_manager&>(static_cast<const modifier_state_manager&>(*this).get_output_state());
  }

  [[nodiscard]] const modifier_flag_manager& get_regular_matching_state() const {
    return regular_matching_state_;
  }

  [[nodiscard]] std::unordered_set<modifier_flag> make_modifier_flags_for_matching(const entry& entry) const {
    auto result = regular_matching_state_.make_modifier_flags();

    auto output_only_modifier_flags = make_output_only_modifier_flags_for_matching(entry);
    result.insert(std::begin(output_only_modifier_flags),
                  std::end(output_only_modifier_flags));

    return result;
  }

  [[nodiscard]] std::unordered_set<modifier_flag> make_output_only_modifier_flags_for_matching(const entry& entry) const {
    // Include output-only modifiers only for entries generated from the same
    // source event. For example, `a -> shift+1` matches a downstream
    // `shift+1` rule, while a later physical key does not inherit shift.
    // Tracking this state per queue also reflects intermediate transformations:
    // if another manager transforms or consumes shift, the original shift is
    // no longer included when the associated `1` is matched downstream.
    auto it = output_only_states_.find(make_output_only_state_key(entry));
    if (it != std::end(output_only_states_)) {
      return it->second.modifiers.make_modifier_flags();
    }

    return {};
  }

  [[nodiscard]] std::unordered_set<modifier_flag> make_output_only_modifier_flags_for_manipulation(const entry& entry) const {
    auto result = make_output_only_modifier_flags_for_matching(entry);

    // The current entry has not been applied to this state yet. Include its
    // modifier as provenance for transformations, but not in the modifier set
    // used to match the entry itself.
    if (entry.get_output_only_modifier()) {
      if (auto e = entry.get_event().get_if<momentary_switch_event>()) {
        if (auto modifier_flag = e->make_modifier_flag()) {
          result.insert(*modifier_flag);
        }
      }
    }

    return result;
  }

  [[nodiscard]] deferred_modifier_release_ids find_deferred_modifier_releases(
      const entry& entry,
      const std::unordered_set<modifier_flag>& modifiers) const {
    deferred_modifier_release_ids result;
    if (auto it = output_only_states_.find(make_output_only_state_key(entry)); it != output_only_states_.end()) {
      for (const auto& [release_id, modifier] : it->second.releases) {
        if (modifiers.contains(modifier) &&
            it->second.modifiers.is_pressed(modifier)) {
          result.insert(release_id);
        }
      }
    }
    return result;
  }

  // Apply the modifier portion of an entry without enqueueing it.
  //
  // A deferred key_up event can be posted directly to a downstream queue. In
  // that case, the queues it skipped must still update their modifier state so
  // future output does not restore a modifier that has already been released.
  void apply(const entry& entry) {
    update_state(output_state_, entry);

    if (entry.get_output_only_modifier()) {
      update_output_only_state(entry);
    } else {
      update_state(regular_matching_state_, entry);
    }
  }

  void erase_all_active_modifier_flags_except_lock_and_sticky(device_id device_id) {
    output_state_.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);
    regular_matching_state_.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);

    for (auto& pair : output_only_states_) {
      pair.second.modifiers.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);
      if (pair.first.device_id == device_id) {
        pair.second.releases.clear();
        pair.second.released_while_suppressed.clear();
      }
    }
    erase_empty_output_only_states();
  }

  void erase_all_active_modifier_flags(device_id device_id) {
    output_state_.erase_all_active_modifier_flags(device_id);
    regular_matching_state_.erase_all_active_modifier_flags(device_id);

    for (auto& pair : output_only_states_) {
      pair.second.modifiers.erase_all_active_modifier_flags(device_id);
      if (pair.first.device_id == device_id) {
        pair.second.releases.clear();
        pair.second.released_while_suppressed.clear();
      }
    }
    erase_empty_output_only_states();
  }

private:
  struct output_only_state_key final {
    krbn::device_id device_id;
    event original_event;

    bool operator==(const output_only_state_key&) const = default;
  };

  struct output_only_state_key_hash final {
    std::size_t operator()(const output_only_state_key& value) const {
      std::size_t h = 0;

      pqrs::hash::combine(h, value.device_id);
      pqrs::hash::combine(h, value.original_event);

      return h;
    }
  };

  [[nodiscard]] static output_only_state_key make_output_only_state_key(const entry& entry) {
    return {
        .device_id = entry.get_device_id(),
        .original_event = entry.get_original_event(),
    };
  }

  void update_output_only_state(const entry& entry) {
    auto it = output_only_states_.try_emplace(make_output_only_state_key(entry)).first;

    auto& state = it->second;
    if (const auto& release_id = entry.get_deferred_modifier_release_id()) {
      // Caps Lock in to.modifiers is represented by sticky on/off events.
      const auto sticky_modifier = entry.get_event().get_sticky_modifier();
      if (sticky_modifier &&
          sticky_modifier->second == sticky_modifier_type::on) {
        state.releases.emplace(release_id, sticky_modifier->first);
      } else if (entry.get_event_type() == event_type::key_down) {
        if (auto e = entry.get_event().get_if<momentary_switch_event>()) {
          if (auto modifier = e->make_modifier_flag()) {
            state.releases.emplace(release_id, *modifier);
          }
        }
      } else {
        if (auto release = state.releases.find(release_id); release != state.releases.end()) {
          if (entry.get_event_type() == event_type::key_up &&
              !state.modifiers.is_pressed(release->second)) {
            // Its mandatory modifier was cleared temporarily. Keep the
            // decrement until the temporary clear is balanced by a key_down.
            state.released_while_suppressed.insert(release->second);
          }
          state.releases.erase(release);
        }
      }
    }
    update_state(state.modifiers, entry);
    std::erase_if(state.released_while_suppressed, [&](auto modifier) {
      return std::ranges::none_of(state.modifiers.get_active_modifier_flags(), [&](const auto& flag) {
        return flag.get_modifier_flag() == modifier &&
               flag.get_type() == modifier_flag_manager::active_modifier_flag::type::decrease;
      });
    });
    if (!state.releases.empty() &&
        state.released_while_suppressed.empty() &&
        state.modifiers.make_modifier_flags().empty()) {
      // Keep release identities across a temporary modifier clear without
      // retaining inactive modifier counts.
      state.modifiers.reset();
    }
    erase_empty_output_only_states();
  }

  void erase_empty_output_only_states() {
    std::erase_if(output_only_states_,
                  [](const auto& pair) {
                    return pair.second.releases.empty() &&
                           pair.second.released_while_suppressed.empty() &&
                           pair.second.modifiers.make_modifier_flags().empty();
                  });
  }

  static void update_state(modifier_flag_manager& state,
                           const entry& entry) {
    const auto& event = entry.get_event();
    auto event_type = entry.get_event_type();
    auto device_id = entry.get_device_id();

    if (auto e = event.get_if<momentary_switch_event>()) {
      if (auto modifier_flag = e->make_modifier_flag()) {
        auto type = (event_type == event_type::key_down ? modifier_flag_manager::active_modifier_flag::type::increase
                                                        : modifier_flag_manager::active_modifier_flag::type::decrease);
        state.push_back_active_modifier_flag(
            modifier_flag_manager::active_modifier_flag(type,
                                                        *modifier_flag,
                                                        device_id));
      }

      if (event_type == event_type::key_down &&
          entry.get_validity() == validity::valid &&
          !e->modifier_flag()) {
        state.erase_all_sticky_modifier_flags();
      }

    } else if (event.get_type() == event::type::sticky_modifier) {
      if (event_type == event_type::key_down || event_type == event_type::single) {
        if (auto sticky_modifier = event.get_sticky_modifier()) {
          auto type = modifier_flag_manager::active_modifier_flag::type::increase_sticky;

          if (sticky_modifier->second == sticky_modifier_type::toggle) {
            if (state.sticky_size(sticky_modifier->first) > 0) {
              type = modifier_flag_manager::active_modifier_flag::type::decrease_sticky;
            }
          } else if (sticky_modifier->second != sticky_modifier_type::on) {
            type = modifier_flag_manager::active_modifier_flag::type::decrease_sticky;
          }

          state.push_back_active_modifier_flag(
              modifier_flag_manager::active_modifier_flag(type,
                                                          sticky_modifier->first,
                                                          device_id));
        }
      }

    } else if (event.get_type() == event::type::caps_lock_state_changed) {
      if (auto integer_value = event.get_integer_value()) {
        auto type = (*integer_value ? modifier_flag_manager::active_modifier_flag::type::increase_led_lock
                                    : modifier_flag_manager::active_modifier_flag::type::decrease_led_lock);
        state.push_back_active_modifier_flag(
            modifier_flag_manager::active_modifier_flag(type,
                                                        modifier_flag::caps_lock,
                                                        device_id));
      }
    }
  }

  // Each queue tracks effective HID output, regular matching, and output-only
  // state grouped by (device_id, original_event). The output-only state also
  // tracks pending releases and preserves the balance of modifier changes
  // when a downstream rule temporarily suppresses a modifier.
  //
  // The modifiers used to match an entry are composed as follows:
  //
  //   regular_matching_state_
  //     + output_only_state::modifiers for the entry's device and original event
  //
  // Consider the following rules in two consecutive manipulator managers:
  //
  //   Simple Modifications:  1       -> shift+1
  //   Complex Modifications: shift+1 -> x
  //
  // The shift and 1 generated by Simple Modifications share the original
  // event. After the generated shift down is applied and before the
  // generated 1 is matched, the queue state is:
  //
  // - output_state_:           [shift]
  // - regular_matching_state_: []
  // - output_only_states_ for (device 1, original event 1):
  //     modifiers: [shift]
  //     releases:  [shift release ID -> shift]
  // - modifiers for matching 1: [shift]
  //     [] from regular_matching_state_
  //     + [shift] from output_only_state::modifiers for (device 1, original event 1)
  //
  // The matching entry contributes shift, so the second rule produces x.
  // The release ID identifies which generated press to release before x.
  // An intermediate modifier remapping assigns a new ID to its output, so
  // later rules select the release for the modifier visible at their queue.
  //
  // In contrast, consider these rules:
  //
  //   Simple Modifications:  1       -> shift+1
  //   Complex Modifications: shift+b -> y
  //
  // While 1 repeats, just before Simple Modifications processes a physical b,
  // its output queue contains:
  //
  // - output_state_:           [shift]
  // - regular_matching_state_: []
  // - output_only_states_ for (device 1, original event 1):
  //     modifiers: [shift]
  //     releases:  [shift release ID -> shift]
  // - modifiers for matching b: []
  //     [] from regular_matching_state_
  //     + [] from output_only_states_ (no entry for original event b)
  //
  // The generated shift belongs to 1. The physical b has a different
  // original event, so its lookup contributes no output-only modifiers.
  // Before b is forwarded, the generated shift up clears the HID modifier state
  // and removes its release ID. The state for 1 is erased once it has no
  // modifier flags or pending release bookkeeping. A physically held shift
  // contributes through regular_matching_state_ and makes b match the rule.
  //
  // A standalone generated modifier is also different from an output-only
  // modifier. For example:
  //
  //   Simple Modifications:  1       -> shift
  //   Complex Modifications: shift+b -> y
  //
  // Here, shift is the primary output of the first rule. Before Complex
  // Modifications matches b, the output queue of Simple Modifications
  // contains:
  //
  // - output_state_:           [shift]
  // - regular_matching_state_: [shift]
  // - output_only_states_:     []
  // - modifiers for matching b: [shift]
  //     [shift] from regular_matching_state_
  //     + [] from output_only_states_ (no entry for original event b)
  //
  // Pressing physical b while holding 1 therefore matches the second rule and
  // produces y. In contrast, the shift kept pressed solely to accompany the
  // repeating 1 in `1 -> shift+1` is isolated by source event in
  // `output_only_states_`.

  // Effective modifier state sent to the virtual device, including both
  // regular and output-only modifiers.
  modifier_flag_manager output_state_;

  // Modifier state used for matching unrelated subsequent input.
  modifier_flag_manager regular_matching_state_;

  // State for generated modifiers belonging to one input source.
  struct output_only_state final {
    // Modifier changes at this queue. Pressed flags contribute to matching
    // only for the same input source.
    modifier_flag_manager modifiers;

    // Maps each tracked press's deferred release ID to its modifier at this
    // queue. Rules can select specific releases while keeping other generated
    // modifiers pressed. Multiple presses of one modifier have distinct IDs.
    // The corresponding key_up removes its ID, including on an early release.
    // See the carries_generated_modifiers example in basic.hpp for a rule
    // that releases mandatory Control and carries optional Shift.
    std::unordered_map<deferred_modifier_release_id, modifier_flag> releases;

    // Modifiers that received their real key_up while temporarily cleared
    // by a rule. Keep their negative counts in modifiers until the rule's
    // restore key_down balances them. Dropping a count early would make
    // the restore look like a new press.
    //
    // For example, two generated Left Control presses share one source.
    // The first passes through. A rule uses it as a mandatory modifier and
    // remaps the second Left Control to Left Option. The table tracks the
    // first Left Control in that rule's output queue.
    //
    // | Event                           | Control count | Control releases | released_while_suppressed |
    // |---------------------------------|---------------|------------------|---------------------------|
    // | First Control down              | +1            | id -> Control    | []                        |
    // | Temporary Control up            | 0             | id -> Control    | []                        |
    // | First Control's actual key_up   | -1            | []               | [Control]                 |
    // | Restore after second Control up | 0             | []               | []                        |
    std::unordered_set<modifier_flag> released_while_suppressed;
  };
  std::unordered_map<output_only_state_key,
                     output_only_state,
                     output_only_state_key_hash>
      output_only_states_;
};

} // namespace krbn::event_queue
