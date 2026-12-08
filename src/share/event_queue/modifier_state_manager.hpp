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
  struct tracked_modifier_press;

public:
  modifier_state_manager(const modifier_state_manager&) = delete;

  modifier_state_manager() = default;

  [[nodiscard]] const modifier_flag_manager& get_output_state() const {
    return output_state_;
  }

  void consume_output_sticky_caps_lock() {
    output_state_.erase_caps_lock_sticky_modifiers();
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
    // A snapshot must not extend the lifetime of the press.
    std::optional<std::weak_ptr<const output_press>> press_id;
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
      return press.state.modifier == modifier && press.state.is_pressed();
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
    return regular_modifier_press{it->origin, it->state.source_devices};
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
        for (const auto& [id, release] : state.presses) {
          if (release.modifier == modifier && release.is_pressed()) {
            result.push_back({origin, modifier, id, release.source_devices});
          }
        }
        if (result.size() == first) {
          // Count adjustments have an associated output and can contribute
          // modifier state without a tracked press.
          const auto adjustment = std::find_if(state.adjustment_sources.rbegin(),
                                               state.adjustment_sources.rend(),
                                               [&](const auto& press) {
                                                 return press.first == modifier;
                                               });
          result.push_back({origin,
                            modifier,
                            std::nullopt,
                            adjustment == state.adjustment_sources.rend() ? press_source_devices{} : adjustment->second});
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
    const auto& presses = it->second.presses;
    if (press.press_id) {
      auto id = press.press_id->lock();
      auto tracked = presses.find(id);
      return tracked != presses.end() && tracked->second.is_pressed();
    }
    return std::ranges::none_of(presses,
                                [&](const auto& item) {
                                  return item.second.modifier == press.modifier && item.second.is_pressed();
                                });
  }

  [[nodiscard]] output_press_ids find_deferred_modifier_releases(
      const output_press_origin& origin,
      const std::unordered_set<modifier_flag>& modifiers) const {
    output_press_ids result;
    for_each_associated_output_state(origin, [&](const auto&, const auto& state) {
      for (const auto& [release_id, release] : state.presses) {
        if (is_deferred_modifier_press(release_id) && release.is_pressed() &&
            modifiers.contains(release.modifier) &&
            state.modifiers.is_pressed(release.modifier)) {
          result.insert(release_id);
        }
      }
    });
    return result;
  }

  [[nodiscard]] bool is_output_only_modifier_suspended(
      device_id device,
      const output_press_id& id,
      const modifier_suppression_id& suppression_id) const {
    const auto* press = find_output_only_press(device, id);
    return press && press->suppressions.contains(suppression_id);
  }

  [[nodiscard]] bool allows_rule_matching(const entry& entry) const {
    // Count adjustments do not start or end a modifier press.
    if (entry.get_press_tracking().is_modifier_adjustment()) {
      return false;
    }
    const auto* suppression = entry.get_modifier_suppression();
    if (!suppression) {
      return true;
    }
    // Regular suppressions and snapshot suppressions only change modifier state.
    return !suppression->state_only && !entry.is_regular_modifier_suppression() &&
           generated_suppression_changes_press(*suppression, is_modifier_press(entry),
                                               find_output_only_press(entry.get_device_id(), suppression->output_press_id));
  }

  // Returns whether the entry changed a tracked press in this queue when
  // applying a suppression or restoration.
  bool apply(const entry& entry) {
    if (entry.get_output_only_modifier()) {
      if (const auto* suppression = entry.get_modifier_suppression(); suppression && suppression->state_only) {
        return apply_snapshot_suppression(entry, *suppression);
      }
      if (!update_output_only_state(entry)) {
        return false;
      }
      update_state(output_state_, entry, entry.get_device_id());
      return true;
    }

    const auto device = update_regular_press(entry);
    if (!device) {
      return false;
    }
    update_state(output_state_, entry, *device);
    update_state(regular_matching_state_, entry, *device);
    return true;
  }

  void erase_all_active_modifier_flags_except_lock_and_sticky(device_id device_id) {
    erase_device_modifier_flags(device_id, &modifier_flag_manager::erase_all_active_modifier_flags_except_lock_and_sticky);
  }

  void erase_all_active_modifier_flags(device_id device_id) {
    erase_device_modifier_flags(device_id, &modifier_flag_manager::erase_all_active_modifier_flags);
  }

private:
  [[nodiscard]] const tracked_modifier_press* find_output_only_press(
      device_id device,
      const output_press_id& id) const {
    if (!id || !id->output_only_modifier) {
      return nullptr;
    }
    if (auto state = output_only_states_.find({device, associated_output_press(id)}); state != output_only_states_.end()) {
      if (auto press = state->second.presses.find(id); press != state->second.presses.end()) {
        return &press->second;
      }
    }
    return nullptr;
  }

  void erase_device_modifier_flags(device_id device,
                                   void (modifier_flag_manager::*erase_flags)(device_id)) {
    (output_state_.*erase_flags)(device);
    (regular_matching_state_.*erase_flags)(device);
    std::erase_if(regular_presses_, [device](const auto& press) {
      return press.origin.device_id == device;
    });

    for (auto& [origin, state] : output_only_states_) {
      (state.modifiers.*erase_flags)(device);
      if (origin.device_id == device) {
        state.presses.clear();
        state.adjustment_sources.clear();
        state.released_while_suppressed.clear();
      }
    }
    std::erase_if(output_only_states_, [](const auto& entry) {
      return entry.second.empty();
    });
  }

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
      const auto& press = *origin.output_press_id;
      if (press.parent && press.parent_device_id) {
        origin.device_id = *press.parent_device_id;
      }
      auto previous = previous_associated_output(press);
      origin.output_press_id = std::move(previous);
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

  [[nodiscard]] auto find_regular_press(modifier_flag modifier, const output_press_id& id) {
    return std::ranges::find_if(regular_presses_, [&](const auto& press) {
      return press.origin.output_press_id == id && press.state.modifier == modifier;
    });
  }

  [[nodiscard]] auto find_regular_suppression_target(
      const output_press_origin& origin,
      modifier_flag modifier,
      const modifier_suppression_id& suppression,
      bool restoring) {
    if (restoring) {
      // Restore the press that received this suppression in this queue.
      return std::ranges::find_if(regular_presses_, [&](const auto& press) {
        return press.state.modifier == modifier &&
               press.state.suppressions.contains(suppression);
      });
    }
    if (auto it = find_regular_press(modifier, origin.output_press_id); it != regular_presses_.end()) {
      return it;
    }

    const auto is_remapped_press = [&](const auto& press) {
      return press.state.modifier == modifier &&
             has_output_press_origin(press.origin.output_press_id, origin.output_press_id);
    };
    // Prefer a descendant on the original device when there are several.
    const auto same_device = std::ranges::find_if(regular_presses_, [&](const auto& press) {
      return press.origin.device_id == origin.device_id && is_remapped_press(press);
    });
    if (same_device != regular_presses_.end()) {
      return same_device;
    }
    return std::ranges::find_if(regular_presses_, is_remapped_press);
  }

  // Returns the device whose modifier counts need updating. A null result
  // leaves the counts unchanged, even if the press's suppressions changed.
  [[nodiscard]] std::optional<device_id> update_regular_press(const entry& entry) {
    const output_press_origin origin{entry.get_device_id(), entry.get_output_press_id()};
    const auto& event = entry.get_event();
    const auto modifier = get_modifier_flag(event);
    if (!origin.output_press_id || !modifier ||
        (entry.get_event_type() == event_type::single && !event.get_caps_lock_matching_modifier())) {
      return origin.device_id;
    }

    const bool pressed = is_modifier_press(entry);
    if (const auto* suppression = entry.get_modifier_suppression()) {
      const auto target = find_regular_suppression_target(origin, *modifier, suppression->suppression_id, pressed);
      if (target != regular_presses_.end() && target->state.update_suppression(suppression->suppression_id, pressed)) {
        return target->origin.device_id;
      }
      return std::nullopt;
    }

    const auto it = find_regular_press(*modifier, origin.output_press_id);
    if (pressed) {
      if (it != regular_presses_.end()) {
        return std::nullopt;
      }
      regular_presses_.push_back({origin, {*modifier, entry.get_press_tracking().get_source_devices()}});
      return origin.device_id;
    }
    if (it == regular_presses_.end()) {
      return std::nullopt;
    }
    const auto device = it->origin.device_id;
    const auto was_pressed = it->state.is_pressed();
    regular_presses_.erase(it);
    return was_pressed ? std::optional(device) : std::nullopt;
  }

  bool apply_snapshot_suppression(const entry& entry,
                                  const modifier_suppression_event& suppression) {
    const snapshot_suppression change{get_modifier_flag(entry.get_event()), suppression, is_modifier_press(entry)};
    bool changed = false;
    change.for_each_target(output_only_states_, [&](const auto& origin, const auto&, auto& state, auto& press) {
      if (change.apply_to(press)) {
        update_state(state.modifiers, entry, origin.device_id);
        update_state(output_state_, entry, origin.device_id);
        changed = true;
      }
    });
    return changed;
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
    if (const auto& press_id = entry.get_output_press_id()) {
      auto release = state.presses.find(press_id);
      const auto transition = apply_generated_modifier_transition(
          entry,
          release == state.presses.end() ? nullptr : &release->second,
          [&](tracked_modifier_press press) {
            state.presses.emplace(press_id, std::move(press));
          },
          [&](bool was_pressed) {
            if (was_pressed &&
                entry.get_event_type() == event_type::key_up &&
                !state.modifiers.is_pressed(release->second.modifier)) {
              // Retain the balance for legacy temporary clears without an ID.
              state.released_while_suppressed.insert(release->second.modifier);
            }
            state.presses.erase(release);
          });
      update_modifiers = transition.updates_modifiers;
    } else if (const auto sources = entry.get_press_tracking().get_source_devices()) {
      if (const auto modifier = get_modifier_flag(entry.get_event())) {
        // A count adjustment carries provenance without a press ID.
        const auto source = std::pair{*modifier, sources};
        if (is_modifier_press(entry)) {
          state.adjustment_sources.push_back(source);
        } else if (const auto it = std::ranges::find(state.adjustment_sources, source); it != state.adjustment_sources.end()) {
          state.adjustment_sources.erase(it);
        }
      }
    }
    if (update_modifiers) {
      update_state(state.modifiers, entry, entry.get_device_id());
    }
    std::erase_if(state.released_while_suppressed,
                  [&](auto modifier) {
                    return std::ranges::none_of(state.modifiers.get_active_modifier_flags(),
                                                [&](const auto& flag) {
                                                  return flag.get_modifier_flag() == modifier &&
                                                         flag.get_type() == modifier_flag_manager::active_modifier_flag::type::decrease;
                                                });
                  });
    if (state.released_while_suppressed.empty() && state.modifiers.make_modifier_flags().empty()) {
      if (state.presses.empty()) {
        output_only_states_.erase(it);
      } else {
        // Keep release identities across a temporary modifier clear without
        // retaining inactive modifier counts.
        state.modifiers.reset();
      }
    }
    return update_modifiers;
  }

  static void update_state(modifier_flag_manager& state,
                           const entry& entry,
                           device_id device_id) {
    const auto& event = entry.get_event();
    auto event_type = entry.get_event_type();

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
          e->valid() &&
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

  struct tracked_modifier_press final {
    modifier_flag modifier;
    press_source_devices source_devices;
    std::unordered_set<modifier_suppression_id> suppressions;

    [[nodiscard]] bool is_pressed() const {
      return suppressions.empty();
    }

    [[nodiscard]] bool suppression_changes_press(const modifier_suppression_id& id,
                                                 bool restored) const {
      return restored ? suppressions.size() == 1 && suppressions.contains(id) : is_pressed();
    }

    bool update_suppression(const modifier_suppression_id& id,
                            bool restored) {
      const bool changed = suppression_changes_press(id, restored);
      set_suppression(id, restored);
      return changed;
    }

    void set_suppression(const modifier_suppression_id& id,
                         bool restored) {
      if (restored) {
        suppressions.erase(id);
      } else {
        suppressions.insert(id);
      }
    }
  };

  struct snapshot_suppression final {
    std::optional<modifier_flag> modifier;
    const modifier_suppression_event& event;
    bool restoring;

    [[nodiscard]] bool matches(const output_press_id& id, const tracked_modifier_press& press) const {
      // A stage may have remapped the source to another press of the same modifier.
      return press.modifier == modifier && has_output_press_origin(id, event.output_press_id);
    }

    bool apply_to(tracked_modifier_press& press) const {
      return press.update_suppression(event.suppression_id, restoring);
    }

    template <typename States, typename Visit>
    void for_each_target(States& states, Visit visit) const {
      for (auto& [origin, state] : states) {
        for (auto& [id, press] : state.presses) {
          if (matches(id, press)) {
            visit(origin, id, state, press);
          }
        }
      }
    }
  };

  [[nodiscard]] static bool generated_suppression_changes_press(const modifier_suppression_event& suppression,
                                                                bool restored,
                                                                const tracked_modifier_press* press) {
    // If a previous rule remapped the press, the upstream transition
    // determines whether that mapping can begin or end.
    return press ? press->suppression_changes_press(suppression.suppression_id, restored) : suppression.changes_press;
  }

  struct generated_modifier_transition final {
    bool applies_rules;
    bool updates_modifiers;
  };

  template <typename Start, typename Finish>
  [[nodiscard]] static generated_modifier_transition apply_generated_modifier_transition(
      const entry& entry,
      tracked_modifier_press* press,
      Start start,
      Finish finish) {
    const bool pressed = is_modifier_press(entry);
    if (const auto* suppression = entry.get_modifier_suppression()) {
      const bool changed = generated_suppression_changes_press(*suppression, pressed, press);
      if (press) {
        press->set_suppression(suppression->suppression_id, pressed);
        return {.applies_rules = changed, .updates_modifiers = changed};
      }
      if (!changed) {
        return {.applies_rules = false, .updates_modifiers = false};
      }
    }
    if (pressed) {
      if (auto modifier = get_modifier_flag(entry.get_event())) {
        if (press) {
          return {.applies_rules = true, .updates_modifiers = false};
        }
        start(tracked_modifier_press{*modifier, entry.get_press_tracking().get_source_devices()});
      }
      return {.applies_rules = true, .updates_modifiers = true};
    }
    const bool was_pressed = press && press->is_pressed();
    if (press) {
      finish(was_pressed);
    }
    // A real key_up can end a downstream mapping even when the local
    // modifier is already suppressed or was remapped in this stage.
    return {.applies_rules = true, .updates_modifiers = was_pressed};
  }

  struct regular_press_state final {
    output_press_origin origin;
    tracked_modifier_press state;
  };
  std::vector<regular_press_state> regular_presses_;

  // State for generated modifiers associated with one output key press.
  struct output_only_state final {
    [[nodiscard]] bool empty() const {
      return presses.empty() &&
             released_while_suppressed.empty() &&
             modifiers.make_modifier_flags().empty();
    }

    std::vector<std::pair<modifier_flag, press_source_devices>> adjustment_sources;
    // Modifier changes at this queue. Pressed flags contribute to matching
    // only for the associated press and its descendants.
    modifier_flag_manager modifiers;

    // Maps a generated modifier's press ID to its state at this queue.
    // Rules can select deferred releases while keeping other generated
    // modifiers pressed. Multiple presses of one modifier have distinct IDs.
    // The corresponding key_up removes its ID, including on an early release.
    // Each temporary key_up adds its own suppression. The press becomes
    // active again when the last suppression is restored. A real key_up
    // removes the press and all its suppressions, even if a restore is pending.
    // A chained remap can release mandatory Control and carry optional Shift.
    std::unordered_map<output_press_id, tracked_modifier_press> presses;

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

public:
  // Replay queued generated modifier transitions without changing live state.
  class generated_modifier_preview final {
  public:
    explicit generated_modifier_preview(const modifier_state_manager& current)
        : current_(current) {
    }

    [[nodiscard]] bool replay(const entry& entry) {
      const auto& id = entry.get_output_press_id();
      if (!id || !id->output_only_modifier) {
        return current_.allows_rule_matching(entry);
      }
      const auto modifier = get_modifier_flag(entry.get_event());
      if (!modifier) {
        return true;
      }
      if (const auto* suppression = entry.get_modifier_suppression(); suppression && suppression->state_only) {
        replay_snapshot_suppression({modifier, *suppression, is_modifier_press(entry)});
        return false;
      }

      const auto device = entry.get_device_id();
      auto [it, inserted] = presses_.try_emplace(output_press_origin{device, id});
      auto& press = it->second;
      if (inserted) {
        if (const auto* current = current_.find_output_only_press(device, id)) {
          press = *current;
        }
      }

      const auto transition = apply_generated_modifier_transition(
          entry,
          press ? &*press : nullptr,
          [&](tracked_modifier_press started) {
            press.emplace(std::move(started));
          },
          [&](bool) {
            press.reset();
          });
      return transition.applies_rules;
    }

  private:
    void replay_snapshot_suppression(const snapshot_suppression& change) {
      change.for_each_target(current_.output_only_states_, [&](const auto& origin, const auto& id, const auto&, const auto& press) {
        presses_.try_emplace(output_press_origin{origin.device_id, id}, press);
      });
      // Include remapped presses already seen in the queued preview.
      for (auto& [source, press] : presses_) {
        if (press && change.matches(source.output_press_id, *press)) {
          change.apply_to(*press);
        }
      }
    }

    const modifier_state_manager& current_;
    std::unordered_map<output_press_origin,
                       std::optional<tracked_modifier_press>,
                       output_press_origin_hash>
        presses_;
  };
};

} // namespace krbn::event_queue
