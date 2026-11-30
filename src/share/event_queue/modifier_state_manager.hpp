#pragma once

#include "event_queue/entry.hpp"
#include "modifier_flag_manager.hpp"
#include <optional>
#include <pqrs/hash.hpp>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace krbn::event_queue {

struct output_press_origin final {
  krbn::device_id device_id;
  event_queue::output_press_id output_press_id;

  [[nodiscard]] static output_press_origin from_entry(const entry& entry) {
    return {
        .device_id = entry.get_device_id(),
        .output_press_id = entry.get_associated_output_press_id(),
    };
  }

  bool operator==(const output_press_origin&) const = default;
};

// Owns the modifier states maintained by an event queue.
//
// `modifier_flag_manager` represents one stream of modifier changes. This
// class combines the streams needed by the event pipeline: the effective
// output state, the state shared by ordinary matching, and output-only state
// associated with a generated key press.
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
    return combine_matching_modifier_flags(make_associated_modifier_flags(entry));
  }

  struct input_modifier_flags final {
    std::unordered_set<modifier_flag> for_matching;
    std::unordered_set<modifier_flag> output_only_for_manipulation;
  };

  [[nodiscard]] input_modifier_flags make_input_modifier_flags(const entry& entry) const {
    auto output_only = make_associated_modifier_flags(entry);
    auto matching = combine_matching_modifier_flags(output_only);

    // The current entry has yet to update this stage. Its modifier identifies
    // the generated press for manipulation, while matching sees the prior state.
    if (entry.get_output_only_modifier()) {
      if (auto e = entry.get_event().get_if<momentary_switch_event>()) {
        if (auto flag = e->make_modifier_flag()) {
          output_only.insert(*flag);
        }
      }
    }

    return {std::move(matching), std::move(output_only)};
  }

  struct output_only_modifier_press final {
    output_press_origin origin;
    modifier_flag modifier;
    // A snapshot must not extend the lifetime of the pending release.
    std::optional<std::weak_ptr<const output_press>> release_id;
    press_source_devices source_devices;
  };

  struct regular_modifier_press final {
    output_press_origin origin;
    press_source_devices source_devices;
  };

  [[nodiscard]] std::optional<regular_modifier_press> find_regular_modifier_press(
      modifier_flag modifier,
      device_id preferred_device) const {
    const auto matches = [modifier](const auto& press) {
      return press.release.modifier == modifier && press.release.suppressions.empty();
    };
    auto it = std::ranges::find_if(regular_presses_, [&](const auto& press) {
      return press.origin.device_id == preferred_device && matches(press);
    });
    if (it == regular_presses_.end()) {
      it = std::ranges::find_if(regular_presses_, matches);
    }
    if (it == regular_presses_.end()) {
      return std::nullopt;
    }
    return regular_modifier_press{it->origin, it->release.source_devices};
  }

  [[nodiscard]] std::vector<output_only_modifier_press> capture_output_only_modifier_presses(
      const std::unordered_set<modifier_flag>& modifiers,
      const output_press_origin* source) const {
    std::vector<output_only_modifier_press> result;
    const auto append = [&](const auto& origin, const auto& state) {
      for (auto modifier : modifiers) {
        if (!state.modifiers.is_pressed(modifier)) {
          continue;
        }
        const auto first = result.size();
        for (const auto& [id, release] : state.releases) {
          if (release.modifier == modifier && release.suppressions.empty()) {
            result.push_back({origin, modifier, id, release.source_devices});
          }
        }
        if (result.size() == first) {
          // A short-lived generated tap or snapshot can have no release ID.
          // Check that its source still has an untagged press when replaying.
          const auto untracked = std::find_if(state.untracked_sources.rbegin(),
                                             state.untracked_sources.rend(),
                                             [&](const auto& press) { return press.first == modifier; });
          result.push_back({origin,
                            modifier,
                            std::nullopt,
                            untracked == state.untracked_sources.rend() ? press_source_devices{} : untracked->second});
        }
      }
    };

    if (source) {
      for_each_associated_output_state(*source, append);
    } else {
      for (const auto& [origin, state] : output_only_states_) {
        append(origin, state);
      }
    }
    return result;
  }

  [[nodiscard]] bool is_output_only_modifier_pressed(const output_only_modifier_press& press) const {
    auto it = output_only_states_.find(press.origin);
    if (it == output_only_states_.end() || !it->second.modifiers.is_pressed(press.modifier)) {
      return false;
    }
    const auto& releases = it->second.releases;
    if (press.release_id) {
      auto id = press.release_id->lock();
      auto release = releases.find(id);
      return release != releases.end() && release->second.suppressions.empty();
    }
    return std::ranges::none_of(releases,
                                [&](const auto& item) {
                                  return item.second.modifier == press.modifier && item.second.suppressions.empty();
                                });
  }

  [[nodiscard]] output_press_ids find_deferred_modifier_releases(
      const output_press_origin& origin,
      const std::unordered_set<modifier_flag>& modifiers) const {
    output_press_ids result;
    for_each_associated_output_state(origin, [&](const auto&, const auto& state) {
      for (const auto& [release_id, release] : state.releases) {
        if (release.suppressions.empty() &&
            modifiers.contains(release.modifier) &&
            state.modifiers.is_pressed(release.modifier)) {
          result.insert(release_id);
        }
      }
    });
    return result;
  }

  [[nodiscard]] bool is_deferred_modifier_release_suspended(
      const output_press_origin& origin,
      const output_press_id& id,
      const modifier_suppression_id& suppression_id) const {
    if (!id) {
      return false;
    }
    if (auto it = output_only_states_.find({origin.device_id, associated_output_press(id)}); it != output_only_states_.end()) {
      auto release = it->second.releases.find(id);
      return release != it->second.releases.end() &&
             release->second.suppressions.contains(suppression_id);
    }
    return false;
  }

  [[nodiscard]] bool modifier_suppression_changes_press(const entry& entry) const {
    const auto* suppression = entry.get_modifier_suppression();
    if (suppression) {
      if (auto state = output_only_states_.find(output_press_origin::from_entry(entry)); state != output_only_states_.end()) {
        if (auto release = state->second.releases.find(entry.get_output_press_id()); release != state->second.releases.end()) {
          const auto& suppressions = release->second.suppressions;
          if (is_modifier_press(entry)) {
            return suppressions.size() == 1 && suppressions.contains(suppression->suppression_id);
          }
          return suppressions.empty();
        }
      }
    }
    // A previous rule may have remapped this press. If it arrives here again,
    // only an effective upstream transition can begin or end that mapping.
    return !suppression || suppression->changes_press;
  }

  // Returns whether the entry changed a generated press in this queue when
  // applying a suppression or restoration.
  bool apply(const entry& entry) {
    if (entry.get_output_only_modifier()) {
      if (!update_output_only_state(entry)) {
        return false;
      }
      update_state(output_state_, entry);
    } else {
      if (!update_regular_press(entry)) {
        return false;
      }
      update_state(output_state_, entry);
      update_state(regular_matching_state_, entry);
    }
    return true;
  }

  void erase_all_active_modifier_flags_except_lock_and_sticky(device_id device_id) {
    output_state_.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);
    regular_matching_state_.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);
    erase_regular_presses(device_id);

    for (auto& pair : output_only_states_) {
      pair.second.modifiers.erase_all_active_modifier_flags_except_lock_and_sticky(device_id);
      if (pair.first.device_id == device_id) {
        pair.second.releases.clear();
        pair.second.untracked_sources.clear();
        pair.second.released_while_suppressed.clear();
      }
    }
    erase_empty_output_only_states();
  }

  void erase_all_active_modifier_flags(device_id device_id) {
    output_state_.erase_all_active_modifier_flags(device_id);
    regular_matching_state_.erase_all_active_modifier_flags(device_id);
    erase_regular_presses(device_id);

    for (auto& pair : output_only_states_) {
      pair.second.modifiers.erase_all_active_modifier_flags(device_id);
      if (pair.first.device_id == device_id) {
        pair.second.releases.clear();
        pair.second.untracked_sources.clear();
        pair.second.released_while_suppressed.clear();
      }
    }
    erase_empty_output_only_states();
  }

private:
  [[nodiscard]] std::unordered_set<modifier_flag> make_associated_modifier_flags(const entry& entry) const {
    // An output can use the modifiers of its own press and the presses it
    // was remapped from. Each queue reflects the modifiers that reach that stage.
    std::unordered_set<modifier_flag> result;
    for_each_associated_output_state(output_press_origin::from_entry(entry), [&](const auto&, const auto& state) {
      result.merge(state.modifiers.make_modifier_flags());
    });
    return result;
  }

  [[nodiscard]] std::unordered_set<modifier_flag> combine_matching_modifier_flags(
      const std::unordered_set<modifier_flag>& output_only) const {
    auto result = regular_matching_state_.make_modifier_flags();
    result.insert(output_only.begin(), output_only.end());
    return result;
  }

  struct output_press_origin_hash final {
    std::size_t operator()(const output_press_origin& value) const {
      std::size_t h = 0;

      pqrs::hash::combine(h, value.device_id);
      pqrs::hash::combine(h, value.output_press_id);

      return h;
    }
  };

  template <typename F>
  void for_each_associated_output_state(output_press_origin origin, F visit) const {
    while (origin.output_press_id) {
      if (auto it = output_only_states_.find(origin); it != output_only_states_.end()) {
        visit(it->first, it->second);
      }
      origin.output_press_id = origin.output_press_id->parent;
    }
  }

  [[nodiscard]] static bool is_modifier_press(const entry& entry) {
    return entry.get_event().get_caps_lock_matching_modifier().value_or(entry.get_event_type() == event_type::key_down);
  }

  [[nodiscard]] static std::optional<modifier_flag> get_modifier_flag(const event& event) {
    if (event.get_caps_lock_matching_modifier()) {
      return modifier_flag::caps_lock;
    }
    if (const auto* key = event.get_if<momentary_switch_event>()) {
      return key->make_modifier_flag();
    }
    return std::nullopt;
  }

  void erase_regular_presses(device_id device) {
    std::erase_if(regular_presses_, [device](const auto& press) {
      return press.origin.device_id == device;
    });
  }

  bool update_regular_press(const entry& entry) {
    const auto origin = output_press_origin::from_entry(entry);
    const auto modifier = get_modifier_flag(entry.get_event());
    if (!origin.output_press_id || !modifier || entry.get_event_type() == event_type::single) {
      return true;
    }

    auto it = std::ranges::find_if(regular_presses_, [&](const auto& press) {
      return press.origin == origin && press.release.modifier == *modifier;
    });
    if (const auto* suppression = entry.get_modifier_suppression()) {
      // A downstream rule may have consumed the modifier. In that case its
      // temporary state changes have no corresponding press in this queue.
      if (it == regular_presses_.end()) {
        return false;
      }
      return update_suppressions(it->release, *suppression, is_modifier_press(entry));
    }

    if (is_modifier_press(entry)) {
      if (it == regular_presses_.end()) {
        regular_presses_.push_back({origin, {*modifier, entry.get_press_tracking().get_source_devices()}});
      }
    } else if (it != regular_presses_.end()) {
      const auto pressed = it->release.suppressions.empty();
      regular_presses_.erase(it);
      return pressed;
    }
    return true;
  }

  static bool update_suppressions(auto& release,
                                  const modifier_suppression_event& suppression,
                                  bool pressed) {
    auto& suppressions = release.suppressions;
    const bool was_pressed = suppressions.empty();
    if (pressed) {
      suppressions.erase(suppression.suppression_id);
    } else {
      suppressions.insert(suppression.suppression_id);
    }
    return was_pressed != suppressions.empty();
  }

  bool update_output_only_state(const entry& entry) {
    const auto origin = output_press_origin::from_entry(entry);
    if (!origin.output_press_id) {
      // Unassociated state changes can affect HID without belonging to a press.
      return true;
    }
    auto it = output_only_states_.try_emplace(origin).first;

    auto& state = it->second;
    bool update_modifiers = true;
    if (const auto& release_id = entry.get_output_press_id(); is_deferred_modifier_press(release_id)) {
      const bool pressed = is_modifier_press(entry);
      const auto* suppression = entry.get_modifier_suppression();
      auto release = state.releases.find(release_id);
      if (suppression && release != state.releases.end()) {
        update_modifiers = update_suppressions(release->second, *suppression, pressed);
      } else if (pressed && (!suppression || suppression->changes_press)) {
        if (auto modifier = get_modifier_flag(entry.get_event())) {
          state.releases.emplace(release_id, tracked_release{*modifier, entry.get_press_tracking().get_source_devices()});
        }
      } else if (release != state.releases.end()) {
        // A real key_up during a tagged suspension needs no second decrement.
        update_modifiers = release->second.suppressions.empty();
        if (update_modifiers &&
            entry.get_event_type() == event_type::key_up &&
            !state.modifiers.is_pressed(release->second.modifier)) {
          // Retain the balance for legacy temporary clears without an ID.
          state.released_while_suppressed.insert(release->second.modifier);
        }
        state.releases.erase(release);
      } else {
        // A stage that remapped the press never received this modifier down.
        update_modifiers = false;
      }
    } else if (const auto sources = entry.get_press_tracking().get_source_devices()) {
      if (const auto modifier = get_modifier_flag(entry.get_event())) {
        // Short modifiers can share an output ID. Pair their metadata using
        // the modifier and the source snapshot copied onto its release.
        const auto source = std::pair{*modifier, sources};
        if (is_modifier_press(entry)) {
          state.untracked_sources.push_back(source);
        } else if (const auto it = std::ranges::find(state.untracked_sources, source); it != state.untracked_sources.end()) {
          state.untracked_sources.erase(it);
        }
      }
    }
    if (update_modifiers) {
      update_state(state.modifiers, entry);
    }
    std::erase_if(state.released_while_suppressed,
                  [&](auto modifier) {
                    return std::ranges::none_of(state.modifiers.get_active_modifier_flags(),
                                                [&](const auto& flag) {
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
    return update_modifiers;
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

    } else if (auto pressed = event.get_caps_lock_matching_modifier()) {
      using type = modifier_flag_manager::active_modifier_flag::type;
      state.push_back_active_modifier_flag({*pressed ? type::increase : type::decrease, modifier_flag::caps_lock, device_id});
    } else if (event.get_type() == event::type::sticky_modifier) {
      if (event_type == event_type::key_down ||
          event_type == event_type::single) {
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
  // state grouped by output key press. The output-only state also tracks
  // pending releases and balances temporary modifier suppressions.
  //
  // The modifiers used to match an entry are composed as follows:
  //
  //   regular_matching_state_
  //     + output_only_state::modifiers for the entry's press ID and its ancestors
  //
  // Consider the following rules in two consecutive manipulator managers:
  //
  //   Simple Modifications:  1       -> shift+1
  //   Complex Modifications: shift+1 -> x
  //
  // The shift and 1 generated by Simple Modifications share the generated
  // key's press ID. After the generated shift down is applied and before the
  // generated 1 is matched, the queue state is:
  //
  // - output_state_:           [shift]
  // - regular_matching_state_: []
  // - output_only_states_ for the generated 1 press ID:
  //     modifiers: [shift]
  //     releases:  [shift release ID -> shift]
  // - modifiers for matching 1: [shift]
  //     [] from regular_matching_state_
  //     + [shift] from output_only_state::modifiers for the generated 1 press ID
  //
  // The matching entry contributes shift, so the second rule produces x.
  // The release ID identifies which generated press to release before x.
  // An intermediate modifier remapping assigns a new ID to its output, so
  // later rules select the release for the modifier visible at their queue.
  // When a rule remaps the generated 1, its new press ID refers to the input
  // press ID so the next stage can still see any carried modifiers.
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
  // - output_only_states_ for the generated 1 press ID:
  //     modifiers: [shift]
  //     releases:  [shift release ID -> shift]
  // - modifiers for matching b: []
  //     [] from regular_matching_state_
  //     + [] from output_only_states_ (no entry for the b press ID)
  //
  // The generated shift belongs to the generated 1 press. The physical b
  // has an independent press ID, so its lookup contributes no output-only modifiers.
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
  //     + [] from output_only_states_ (no entry for the b press ID)
  //
  // Pressing physical b while holding 1 therefore matches the second rule and
  // produces y. In contrast, the shift kept pressed solely to accompany the
  // repeating 1 in `1 -> shift+1` is associated with the generated 1 press in
  // `output_only_states_`.

  // Effective modifier state sent to the virtual device, including both
  // regular and output-only modifiers.
  modifier_flag_manager output_state_;

  // Modifier state used for matching unrelated subsequent input.
  modifier_flag_manager regular_matching_state_;

  struct tracked_release final {
    modifier_flag modifier;
    press_source_devices source_devices;
    std::unordered_set<modifier_suppression_id> suppressions;
  };

  struct regular_press_state final {
    output_press_origin origin;
    tracked_release release;
  };
  std::vector<regular_press_state> regular_presses_;

  // State for generated modifiers associated with one output key press.
  struct output_only_state final {
    std::vector<std::pair<modifier_flag, press_source_devices>> untracked_sources;
    // Modifier changes at this queue. Pressed flags contribute to matching
    // only for the associated press and its descendants.
    modifier_flag_manager modifiers;

    // Maps each tracked press's deferred release ID to its modifier at this
    // queue. Rules can select specific releases while keeping other generated
    // modifiers pressed. Multiple presses of one modifier have distinct IDs.
    // The corresponding key_up removes its ID, including on an early release.
    // Each temporary key_up adds its own suppression. The press becomes
    // active again when the last suppression is restored. A real key_up
    // removes the press and all its suppressions, even if a restore is pending.
    // See the carries_generated_modifiers example in basic.hpp for a rule
    // that releases mandatory Control and carries optional Shift.
    std::unordered_map<output_press_id, tracked_release> releases;

    // Modifiers that received a tracked key_up during an untagged temporary
    // clear. Keep their negative counts in modifiers until the untagged
    // restore key_down balances them.
    //
    // The table shows an untagged temporary clear of a generated Control.
    // The real key_up carries the release ID, and the untagged restore
    // key_down balances the decrement.
    //
    // | Event                           | Control count | Control releases | released_while_suppressed |
    // |---------------------------------|---------------|------------------|---------------------------|
    // | Control down                    | +1            | id -> Control    | []                        |
    // | Untagged temporary Control up   | 0             | id -> Control    | []                        |
    // | Actual Control key_up           | -1            | []               | [Control]                 |
    // | Untagged restore Control down   | 0             | []               | []                        |
    std::unordered_set<modifier_flag> released_while_suppressed;
  };
  std::unordered_map<output_press_origin,
                     output_only_state,
                     output_press_origin_hash>
      output_only_states_;
};

} // namespace krbn::event_queue
