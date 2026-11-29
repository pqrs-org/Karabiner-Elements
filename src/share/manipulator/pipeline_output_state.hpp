#pragma once

#include "event_queue.hpp"
#include "manipulator/types/to_event_definition.hpp"
#include "manipulators/from_event.hpp"
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <pqrs/gsl.hpp>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace krbn::manipulator {

namespace manipulators {
class base;
}

// Select which pending modifier key_up events can be sent early. A remapping
// may keep its generated modifiers pressed for key repeat. Releasing them
// before an unrelated key or click keeps those modifiers off the new output.
// The exception scopes recognize press ancestry and the current stage's
// pending replacement trigger.
enum class deferred_modifier_key_up_event_scope {
  // Before starting a new output operation, release every modifier eligible
  // for early release, including modifiers from the same source.
  all,

  // When forwarding an event as-is, release modifiers from other sources only
  // for a key_down that interrupts repeat or a pointing button press.
  except_front_input_event,

  // A downstream rule can retain same-origin modifiers while releasing the
  // same-origin modifiers it consumes. The filter identifies those releases.
  except_same_origin,

  // After a tap, release only the selected modifiers carried by that output.
  selected_releases,
};

struct deferred_modifier_key_up_event_filter final {
  deferred_modifier_key_up_event_scope scope{deferred_modifier_key_up_event_scope::all};
  event_queue::output_press_ids release_ids;
};

// Owns the active input matches at one pipeline stage and tracks their
// generated modifiers, pending releases, and to_if_alone cancellation.
// Each stage applies events to its own queue in processing order.
class pipeline_output_state final {
public:
  pipeline_output_state() = default;
  pipeline_output_state(const pipeline_output_state&) = delete;
  pipeline_output_state& operator=(const pipeline_output_state&) = delete;

  // The queue always applies modifier changes immediately. This controls
  // when the virtual device sees the resulting modifier state.
  enum class modifier_report {
    next_sync,
    immediate,
  };

  [[nodiscard]] static constexpr bool is_lazy(modifier_report report) {
    return report == modifier_report::next_sync;
  }

  [[nodiscard]] static modifier_report configured_modifier_report(const to_event_definition& definition) {
    return definition.get_lazy() ? modifier_report::next_sync : modifier_report::immediate;
  }

  struct key_output_press_policy final {
    bool output_only_modifier{false};
    bool defers_modifier_release{false};
  };

  struct key_output_press final {
    event_queue::output_press_event event;
    event_queue::output_press_id associated_press_id;
  };

  // A remapped key gets a new press ID with a link to the input press.
  // A deferred modifier gets its own ID and refers to the key it accompanies.
  [[nodiscard]] static key_output_press make_key_output_press(
      const event_queue::event& event,
      const event_queue::output_press_id& parent,
      const key_output_press_policy& policy) {
    event_queue::output_press_id press;
    if (auto key = event.get_if<momentary_switch_event>(); key && key->valid() && !key->logitech_hidpp_button()) {
      if (policy.output_only_modifier && key->modifier_flag()) {
        const auto associated_press = parent ? parent : std::make_shared<const event_queue::output_press>();
        press = policy.defers_modifier_release ? make_deferred_modifier_press_id(associated_press) : associated_press;
      } else {
        press = std::make_shared<const event_queue::output_press>(parent);
      }
    }
    return {
        .event = make_output_press_event(press, policy.output_only_modifier),
        .associated_press_id = event_queue::associated_output_press(press),
    };
  }

  [[nodiscard]] static event_queue::output_press_id make_deferred_modifier_press_id(
      const event_queue::output_press_id& associated_press) {
    return std::make_shared<const event_queue::output_press>(
        associated_press,
        event_queue::output_press::kind::deferred_modifier);
  }

  [[nodiscard]] static event_queue::output_press_event make_output_press_event(
      const event_queue::output_press_id& press,
      bool output_only_modifier) {
    if (output_only_modifier && !event_queue::is_deferred_modifier_press(press)) {
      return event_queue::output_only_modifier_event{.output_press_id = press};
    }
    return press;
  }

  struct modifier_output_context final {
    krbn::device_id device_id;
    const event_queue::event_time_stamp& time_stamp;
    absolute_time_duration& delay;
    event_queue::queue& queue;
    event_queue::output_press_id output_press_id;

    [[nodiscard]] static modifier_output_context from_entry(
        const event_queue::entry& input,
        absolute_time_duration& delay,
        event_queue::queue& queue) {
      return {
          .device_id = input.get_device_id(),
          .time_stamp = input.get_event_time_stamp(),
          .delay = delay,
          .queue = queue,
          .output_press_id = input.get_associated_output_press_id(),
      };
    }
  };

  [[nodiscard]] static event_queue::entry::parameters make_key_output_event_parameters(
      const event_queue::event& event,
      const event_queue::output_press_event& output_press,
      bool lazy,
      const modifier_output_context& context) {
    return {
        .device_id = context.device_id,
        .event = event,
        .event_type = event_type::key_down,
        .state = event_queue::state::manipulated,
        .lazy = lazy,
        .output_press = output_press,
    };
  }

  static void post_key_output_event(event_queue::entry::parameters parameters,
                                    const modifier_output_context& context) {
    parameters.event_time_stamp = context.time_stamp;
    parameters.event_time_stamp.set_time_stamp(parameters.event_time_stamp.get_time_stamp() + context.delay++);
    context.queue.emplace_back_entry(std::move(parameters));
  }

  struct post_modifier_parameters final {
    const krbn::momentary_switch_event& momentary_switch_event;
    krbn::event_type event_type;
    krbn::device_id device_id;
    const event_queue::event_time_stamp& event_time_stamp;
    absolute_time_duration& time_stamp_delay;
    event_queue::queue& output_event_queue;
    modifier_report report{modifier_report::next_sync};
    event_queue::output_press_event output_press;
  };

  static void post_modifier(const post_modifier_parameters& parameters) {
    if (parameters.momentary_switch_event.valid()) {
      auto t = parameters.event_time_stamp;
      t.set_time_stamp(t.get_time_stamp() + parameters.time_stamp_delay++);

      const auto [event, event_type] = make_modifier_event(parameters.momentary_switch_event, parameters.event_type);
      parameters.output_event_queue.emplace_back_entry({
          .device_id = parameters.device_id,
          .event_time_stamp = t,
          .event = event,
          .event_type = event_type,
          .state = event_queue::state::manipulated,
          .lazy = is_lazy(parameters.report),
          .output_press = parameters.output_press,
      });
    }
  }

  [[nodiscard]] static std::pair<event_queue::event, event_type> make_modifier_event(const momentary_switch_event& modifier,
                                                                                     event_type type) {
    // A generated Caps Lock transition is a state update, so it cannot
    // interrupt key matching or trigger HID synchronization on its own.
    if (modifier.caps_lock()) {
      return {event_queue::event::make_caps_lock_modifier_event(type == event_type::key_down), event_type::single};
    }
    return {event_queue::event(modifier), type};
  }

  enum class release_timing {
    source_key_up,
    // Post a non-lazy release so the virtual device sees it before the next output.
    before_unrelated_output,
  };

  struct pending_key_up final {
    event_queue::entry::parameters event;
    release_timing timing{release_timing::source_key_up};

    void post(const event_queue::event_time_stamp& time_stamp,
              absolute_time_duration& delay,
              event_queue::queue& queue,
              release_timing trigger) const {
      auto parameters = event;
      parameters.event_time_stamp = time_stamp;
      parameters.event_time_stamp.set_time_stamp(time_stamp.get_time_stamp() + delay++);
      if (trigger == release_timing::before_unrelated_output) {
        parameters.lazy = is_lazy(modifier_report::immediate);
      }
      queue.emplace_back_entry(parameters);
    }
  };

  struct accompanying_modifier_policy final {
    modifier_report press_report{modifier_report::next_sync};
    bool output_only{false};
    bool keep_pressed{false};
    bool preserve_fn{false};
  };

  [[nodiscard]] static std::vector<pending_key_up> press_accompanying_modifiers(
      const std::vector<momentary_switch_event>& modifiers,
      const modifier_output_context& context,
      const accompanying_modifier_policy& policy) {
    std::vector<pending_key_up> releases;
    releases.reserve(modifiers.size());
    for (const auto& modifier : modifiers) {
      if (!modifier.valid()) {
        continue;
      }

      const bool preserve_fn = policy.keep_pressed && policy.preserve_fn &&
                               modifier.make_modifier_flag() == modifier_flag::fn;
      const auto associated_press = context.output_press_id ? context.output_press_id : std::make_shared<const event_queue::output_press>();
      const auto press = policy.keep_pressed && policy.output_only && (modifier.caps_lock() || modifier.make_modifier_flag())
                             ? make_deferred_modifier_press_id(associated_press)
                             : associated_press;
      const auto output_press = make_output_press_event(press, policy.output_only);
      post_modifier(post_modifier_parameters{
          .momentary_switch_event = modifier,
          .event_type = event_type::key_down,
          .device_id = context.device_id,
          .event_time_stamp = context.time_stamp,
          .time_stamp_delay = context.delay,
          .output_event_queue = context.queue,
          .report = policy.press_report,
          .output_press = output_press,
      });
      const auto [event, type] = make_modifier_event(modifier, event_type::key_up);
      releases.push_back({
          .event = {
              .device_id = context.device_id,
              .event = event,
              .event_type = type,
              .state = event_queue::state::manipulated,
              .lazy = !preserve_fn,
              .output_press = output_press,
          },
          .timing = policy.output_only && !preserve_fn ? release_timing::before_unrelated_output : release_timing::source_key_up,
      });
    }
    return releases;
  }

  template <typename Post>
  static void with_suppressed_regular_modifiers(const std::unordered_set<modifier_flag>& modifiers,
                                                const modifier_output_context& context,
                                                Post post) {
    std::vector<modifier_flag> suppressed;
    const auto& regular = context.queue.get_regular_matching_modifier_flag_manager();
    const auto& effective = context.queue.get_output_modifier_flag_manager();
    auto send = [&](modifier_flag modifier, event_type type) {
      post_modifier(post_modifier_parameters{
          .momentary_switch_event = momentary_switch_event(modifier),
          .event_type = type,
          .device_id = context.device_id,
          .event_time_stamp = context.time_stamp,
          .time_stamp_delay = context.delay,
          .output_event_queue = context.queue,
      });
    };

    for (auto modifier : modifiers) {
      if (regular.is_pressed(modifier) && effective.is_pressed(modifier)) {
        send(modifier, event_type::key_up);
        suppressed.push_back(modifier);
      }
    }
    post();
    for (auto modifier : suppressed) {
      send(modifier, event_type::key_down);
    }
  }

  struct modifier_snapshot final {
    std::unordered_set<modifier_flag> flags;
    std::vector<event_queue::modifier_state_manager::output_only_modifier_press> generated_presses;
  };

  [[nodiscard]] static modifier_snapshot capture_modifier_snapshot(
      const event_queue::queue& queue,
      std::unordered_set<modifier_flag> flags,
      const event_queue::entry* source = nullptr) {
    auto generated_flags = flags;
    const auto& regular = queue.get_regular_matching_modifier_flag_manager();
    std::erase_if(generated_flags, [&](auto modifier) { return regular.is_pressed(modifier); });
    auto generated_presses = queue.capture_output_only_modifier_presses(generated_flags, source);
    return {std::move(flags), std::move(generated_presses)};
  }

private:
  // One active match owns its source inputs and the releases of the output
  // it produced. Holds and replacements can finish that output and reuse
  // the match.
  struct output final {
    output(const std::unordered_set<modifier_flag>& mandatory_modifiers,
           std::unordered_set<modifier_flag> generated_modifiers,
           modifier_snapshot key_down_modifiers)
        : mandatory_modifiers(mandatory_modifiers),
          generated_modifiers(std::move(generated_modifiers)),
          key_down_modifiers(std::move(key_down_modifiers)) {
    }

    std::unordered_set<modifier_flag> mandatory_modifiers;
    std::unordered_set<modifier_flag> generated_modifiers;
    modifier_snapshot key_down_modifiers;

    struct mandatory_modifier_key_up final {
      event_queue::output_press_origin origin;
      event_queue::output_press_ids release_ids;
      std::vector<event_queue::output_press_id> untracked_presses;
      event_queue::modifier_suppression_id suppression_id;
    };
    std::unordered_map<modifier_flag, mandatory_modifier_key_up> suppressed_mandatory_modifiers;

    template <typename Predicate>
    void post_early_key_ups(const event_queue::event_time_stamp& time_stamp,
                            absolute_time_duration& delay,
                            event_queue::queue& queue,
                            Predicate select) {
      std::erase_if(pending_key_ups_,
                    [&](const auto& key_up) {
                      if (key_up.timing != release_timing::before_unrelated_output || !select(key_up)) {
                        return false;
                      }
                      key_up.post(time_stamp, delay, queue, release_timing::before_unrelated_output);
                      return true;
                    });
    }

    void post_key_ups(const event_queue::event_time_stamp& time_stamp,
                      absolute_time_duration& delay,
                      event_queue::queue& queue) {
      for (const auto& key_up : pending_key_ups_) {
        key_up.post(time_stamp, delay, queue, release_timing::source_key_up);
      }
      pending_key_ups_.clear();
    }

  private:
    friend class pipeline_output_state;
    std::vector<pending_key_up> pending_key_ups_;
  };

public:
  class match final {
    friend class pipeline_output_state;

  public:
    match(const std::vector<manipulators::from_event>& from_events,
          const std::unordered_set<modifier_flag>& from_mandatory_modifiers,
          absolute_time_point key_down_time_stamp,
          device_id output_device_id,
          modifier_snapshot key_down_modifiers,
          std::unordered_set<modifier_flag> output_only_modifier_flags)
        : from_events_(from_events),
          output_(from_mandatory_modifiers,
                  std::move(output_only_modifier_flags),
                  std::move(key_down_modifiers)),
          key_down_time_stamp_(key_down_time_stamp),
          output_device_id_(output_device_id) {
    }

    [[nodiscard]] const std::vector<manipulators::from_event>& get_from_events() const {
      return from_events_;
    }

    [[nodiscard]] bool is_alone() const {
      return alone_;
    }

    [[nodiscard]] absolute_time_point get_key_down_time_stamp() const {
      return key_down_time_stamp_;
    }

    [[nodiscard]] std::optional<device_id> get_output_device_id() const {
      return output_device_id_;
    }

    [[nodiscard]] bool get_halted() const {
      return halted_;
    }

    void set_halted() {
      halted_ = true;
    }

    [[nodiscard]] bool transforms_generated_modifier() const {
      return std::ranges::any_of(from_events_,
                                 [&](const manipulators::from_event& source) {
                                   if (auto event = source.get_event().get_if<momentary_switch_event>()) {
                                     if (auto modifier = event->make_modifier_flag()) {
                                       return output_.generated_modifiers.contains(*modifier);
                                     }
                                   }
                                   return false;
                                 });
    }

  private:
    [[nodiscard]] bool from_event_exists(const manipulators::from_event& from_event) const {
      return std::ranges::contains(from_events_, from_event);
    }

    void erase_from_event(const manipulators::from_event& from_event) {
      std::erase(from_events_, from_event);
    }

    void erase_from_events_by_device_id(device_id device_id) {
      std::erase_if(from_events_,
                    [&](const auto& from_event) {
                      return from_event.get_device_id() == device_id;
                    });
    }

    [[nodiscard]] bool is_pending_replacement_trigger(const event_queue::entry& input) const {
      return replacement_trigger_pending_ &&
             input.get_event_type() == event_type::key_down &&
             key_down_time_stamp_ == input.get_event_time_stamp().get_time_stamp() &&
             from_event_exists(manipulators::from_event(input));
    }

    void finish_replacement_trigger(const event_queue::entry& input) {
      if (is_pending_replacement_trigger(input)) {
        replacement_trigger_pending_ = false;
      }
    }

    std::vector<manipulators::from_event> from_events_;
    output output_;
    // The trigger identifies the replacement output. Its lifetime belongs to
    // this match, whose inputs alone participate in input matching.
    std::unique_ptr<match> replacement_;
    absolute_time_point key_down_time_stamp_;
    std::optional<device_id> output_device_id_;
    bool alone_{true};
    bool source_output_finished_{false};
    bool halted_{false};
    // Keep the first trigger recognizable until the stage dequeues it. A
    // later simultaneous rule can defer processing and retry the same input.
    bool replacement_trigger_pending_{false};
  };

  // Apply a saved snapshot after any early releases, then balance its changes
  // on scope exit. Ordinary modifiers are replayed from the saved flags.
  class scoped_modifier_snapshot final {
  public:
    scoped_modifier_snapshot(const modifier_snapshot& snapshot,
                             const event_queue::event_time_stamp& time_stamp,
                             absolute_time_duration& delay,
                             event_queue::queue& queue,
                             const event_queue::output_press_id& press_id)
        : flags_(snapshot.flags),
          time_stamp_(time_stamp),
          delay_(delay),
          queue_(queue),
          press_id_(press_id ? press_id : std::make_shared<const event_queue::output_press>()) {
      for (const auto& press : snapshot.generated_presses) {
        if (queue_.is_output_only_modifier_pressed(press)) {
          active_generated_flags_.insert(press.modifier);
        }
      }
      for (const auto& press : snapshot.generated_presses) {
        if (!active_generated_flags_.contains(press.modifier)) {
          flags_.erase(press.modifier);
        }
      }

      std::vector<modifier_flag_manager::active_modifier_flag> apply;
      {
        modifier_flag_manager::scoped_modifier_flags scoped(queue_.get_output_modifier_flag_manager(), flags_);
        apply = scoped.get_scoped_active_modifier_flags();
        restore_ = scoped.get_inverse_active_modifier_flags();
      }
      post_changes(apply);
    }

    scoped_modifier_snapshot(const scoped_modifier_snapshot&) = delete;
    scoped_modifier_snapshot& operator=(const scoped_modifier_snapshot&) = delete;

    ~scoped_modifier_snapshot() {
      post_changes(restore_);
    }

    [[nodiscard]] const std::unordered_set<modifier_flag>& get_flags() const {
      return flags_;
    }

  private:
    void post_changes(const std::vector<modifier_flag_manager::active_modifier_flag>& changes) {
      for (const auto& flag : changes) {
        post_modifier(post_modifier_parameters{
            .momentary_switch_event = momentary_switch_event(flag.get_modifier_flag()),
            .event_type = flag.get_count() > 0 ? event_type::key_down : event_type::key_up,
            .device_id = flag.get_device_id(),
            .event_time_stamp = time_stamp_,
            .time_stamp_delay = delay_,
            .output_event_queue = queue_,
            .output_press = active_generated_flags_.contains(flag.get_modifier_flag())
                                ? make_output_press_event(press_id_, true)
                                : event_queue::output_press_event{},
        });
      }
    }

    std::unordered_set<modifier_flag> flags_;
    std::unordered_set<modifier_flag> active_generated_flags_;
    const event_queue::event_time_stamp& time_stamp_;
    absolute_time_duration& delay_;
    event_queue::queue& queue_;
    event_queue::output_press_id press_id_;
    std::vector<modifier_flag_manager::active_modifier_flag> restore_;
  };

  [[nodiscard]] static bool restores_mandatory_modifiers_after_key_down(const to_event_definitions& definitions) {
    // Use the final configured output. Condition filtering applies when
    // emitting events and deciding whether the last output was a tap.
    if (!definitions.empty()) {
      if (auto key = definitions.back()->get_event_definition().get_if<momentary_switch_event>()) {
        return !key->modifier_flag();
      }
    }
    return true;
  }

  struct key_down_event final {
    const event_queue::event& event;
    const to_event_definition& definition;
    bool last_output;
    bool transforms_generated_modifier;

    [[nodiscard]] bool is_modifier() const {
      if (auto key = event.get_if<momentary_switch_event>()) {
        return key->modifier_flag() || key->caps_lock();
      }
      if (auto key = event.get_if<mouse_key>()) {
        return key->is_speed_multiplier();
      }
      return false;
    }

    [[nodiscard]] bool keeps_key_pressed() const {
      return last_output && definition.get_repeat();
    }

    [[nodiscard]] bool keeps_modifiers_pressed() const {
      if (!last_output) {
        return false;
      }
      auto key = event.get_if<momentary_switch_event>();
      return is_modifier() || (key && key->interrupts_key_repeat() && definition.get_repeat());
    }

    [[nodiscard]] bool modifiers_are_output_only() const {
      auto key = event.get_if<momentary_switch_event>();
      return transforms_generated_modifier ||
             (keeps_key_pressed() && key && key->interrupts_key_repeat());
    }

    [[nodiscard]] bool key_is_output_only() const {
      return transforms_generated_modifier && is_modifier();
    }

    [[nodiscard]] std::optional<bool> tap_completion() const {
      auto key = event.get_if<momentary_switch_event>();
      // A variable update or vk_none leaves the preceding tap complete.
      if (event.get_type() == event_queue::event::type::set_variable || (key && !key->valid())) {
        return std::nullopt;
      }
      return !keeps_key_pressed() && key && !is_modifier();
    }

    [[nodiscard]] accompanying_modifier_policy accompanying_modifiers() const {
      return {
          .press_report = is_modifier() ? configured_modifier_report(definition) : modifier_report::next_sync,
          .output_only = modifiers_are_output_only(),
          .keep_pressed = keeps_modifiers_pressed(),
          // Function keys need Fn through their key_up, even when a new output starts.
          .preserve_fn = definition.get_preserve_fn_until_key_up(),
      };
    }

    [[nodiscard]] release_timing key_release_timing() const {
      return key_is_output_only() ? release_timing::before_unrelated_output : release_timing::source_key_up;
    }
  };

  static bool post_tap(const to_event_definition& definition,
                       const modifier_output_context& context,
                       bool output_only_modifier = false) {
    if (auto event = definition.get_event_definition().to_event()) {
      const auto* key = event->get_if<momentary_switch_event>();
      post_output_event(*event,
                        definition,
                        definition.make_modifier_events(),
                        context,
                        output_only_modifier && key && key->modifier_flag(),
                        {.output_only = output_only_modifier},
                        std::nullopt,
                        nullptr);
      return true;
    }
    return false;
  }

  static void post_key_down_event(const key_down_event& handling,
                                  const std::vector<momentary_switch_event>& modifiers,
                                  const modifier_output_context& context,
                                  match& owner) {
    post_output_event(handling.event,
                      handling.definition,
                      modifiers,
                      context,
                      handling.key_is_output_only(),
                      handling.accompanying_modifiers(),
                      handling.keeps_key_pressed() ? std::optional(handling.key_release_timing()) : std::nullopt,
                      &owner.output_);
  }

private:
  template <typename Post>
  static void change_mandatory_modifiers(output& output,
                                         event_type type,
                                         const event_queue::output_press_origin& origin,
                                         const event_queue::queue& queue,
                                         const std::unordered_set<modifier_flag>* snapshot_flags,
                                         Post post) {
    if (snapshot_flags) {
      // A delayed action replays its saved modifier state. Balance that
      // temporary state without opening or closing a live suppression.
      for (auto modifier : output.mandatory_modifiers) {
        if (snapshot_flags->contains(modifier)) {
          post(modifier,
               output.generated_modifiers.contains(modifier),
               origin,
               origin.output_press_id,
               {});
        }
      }
      return;
    }

    const bool restoring = type == event_type::key_down;
    std::unordered_set<modifier_flag> modifiers;
    for (auto modifier : output.mandatory_modifiers) {
      if (restoring) {
        if (output.suppressed_mandatory_modifiers.contains(modifier)) {
          modifiers.insert(modifier);
        }
      } else if (!output.suppressed_mandatory_modifiers.contains(modifier) &&
                 queue.get_output_modifier_flag_manager().is_pressed(modifier)) {
        // An extra output such as to_after_key_up can run after a mandatory
        // modifier has already been released. Suppress only pressed modifiers.
        modifiers.insert(modifier);
      }
    }

    for (auto modifier : modifiers) {
      const bool generated = output.generated_modifiers.contains(modifier);
      // Restore against the origin that was suppressed, even if a different
      // simultaneous input or replacement trigger is ending the output.
      output::mandatory_modifier_key_up change{.origin = origin};
      if (restoring) {
        change = std::move(output.suppressed_mandatory_modifiers.extract(modifier).mapped());
      } else {
        if (generated) {
          for (const auto& press : queue.capture_output_only_modifier_presses({modifier}, origin)) {
            if (press.release_id) {
              if (auto release = press.release_id->lock()) {
                change.release_ids.insert(std::move(release));
              }
            } else {
              change.untracked_presses.push_back(press.origin.output_press_id);
            }
          }
          if (change.release_ids.empty() && change.untracked_presses.empty()) {
            // The modifier on this press can already be gone while another press still holds it.
            continue;
          }
          if (!change.release_ids.empty()) {
            change.suppression_id = std::make_shared<const event_queue::modifier_suppression>();
          }
        }
        output.suppressed_mandatory_modifiers.emplace(modifier, change);
      }

      if (change.release_ids.empty() && change.untracked_presses.empty()) {
        post(modifier,
             generated,
             change.origin,
             change.origin.output_press_id,
             {});
      }
      for (const auto& press : change.untracked_presses) {
        post(modifier,
             generated,
             change.origin,
             press,
             {});
      }
      for (const auto& release_id : change.release_ids) {
        if (!restoring || queue.is_deferred_modifier_release_suspended(change.origin,
                                                                       release_id,
                                                                       change.suppression_id)) {
          post(modifier,
               generated,
               change.origin,
               release_id,
               change.suppression_id);
        }
      }
    }
  }

public:
  static void post_mandatory_modifier_change(match& value,
                                             event_type type,
                                             const modifier_output_context& context,
                                             const std::unordered_set<modifier_flag>* snapshot_flags = nullptr) {
    change_mandatory_modifiers(
        value.output_,
        type,
        event_queue::output_press_origin{
            .device_id = context.device_id,
            .output_press_id = context.output_press_id,
        },
        context.queue,
        snapshot_flags,
        [&](modifier_flag modifier,
            bool generated,
            const event_queue::output_press_origin& source,
            const event_queue::output_press_id& source_output_press_id,
            const event_queue::modifier_suppression_id& suppression_id) {
          auto output_press = make_output_press_event(source_output_press_id, generated);
          if (suppression_id) {
            output_press = event_queue::modifier_suppression_event{
                .output_press_id = source_output_press_id,
                .suppression_id = suppression_id,
            };
          }
          post_modifier(post_modifier_parameters{
              .momentary_switch_event = momentary_switch_event(modifier),
              .event_type = type,
              .device_id = source.device_id,
              .event_time_stamp = context.time_stamp,
              .time_stamp_delay = context.delay,
              .output_event_queue = context.queue,
              .output_press = std::move(output_press),
          });
        });
  }

  // Release the current output while keeping the match available for another output.
  static void close_current_output(match& value,
                                   const event_queue::entry& input,
                                   absolute_time_duration& delay,
                                   event_queue::queue& queue) {
    value.output_.post_key_ups(input.get_event_time_stamp(),
                               delay,
                               queue);
    const auto context = modifier_output_context::from_entry(input,
                                                             delay,
                                                             queue);
    post_mandatory_modifier_change(value,
                                   event_type::key_down,
                                   context);
  }

  struct replacement_owner final {
    std::shared_ptr<match> value;
    krbn::device_id device_id;
  };

  template <typename Post>
  static auto start_replacement(const replacement_owner& owner,
                                const event_queue::entry& input,
                                const std::unordered_set<modifier_flag>& mandatory_modifiers,
                                const std::unordered_set<modifier_flag>& generated_modifiers,
                                event_queue::queue& queue,
                                Post post) {
    auto replacement = std::make_unique<match>(
        std::vector{manipulators::from_event(input)},
        mandatory_modifiers,
        input.get_event_time_stamp().get_time_stamp(),
        owner.device_id,
        modifier_snapshot{},
        generated_modifiers);

    absolute_time_duration delay(0);
    close_current_output(*owner.value,
                         input,
                         delay,
                         queue);

    // Early release during posting only sees outputs already registered with the pipeline.
    auto result = post(*replacement, delay);
    replacement->replacement_trigger_pending_ = true;
    owner.value->replacement_ = std::move(replacement);
    return result;
  }

  void set_replacement_owner(const manipulators::base& rule, const std::shared_ptr<match>& owner) {
    rules_.at(&rule).replacement_owner = owner;
  }

  [[nodiscard]] std::optional<replacement_owner> find_replacement_owner(const manipulators::base& rule) const {
    auto value = rules_.at(&rule).replacement_owner.lock();
    if (!value || value->from_events_.empty() || value->replacement_ || !value->output_device_id_) {
      return std::nullopt;
    }
    const auto device = *value->output_device_id_;
    return replacement_owner{.value = std::move(value), .device_id = device};
  }

  void finish_replacement(const manipulators::base& rule,
                          match& owner,
                          const event_queue::entry& input,
                          absolute_time_duration& delay,
                          event_queue::queue& queue) {
    if (auto replacement = std::move(owner.replacement_)) {
      close_current_output(*replacement,
                           input,
                           delay,
                           queue);
    }
    auto& replacement_owner = rules_.at(&rule).replacement_owner;
    if (replacement_owner.lock().get() == &owner) {
      replacement_owner.reset();
    }
  }

  // The source can finish only once, even if more keys in its match are released.
  static bool finish_source_output(match& value,
                                   const event_queue::entry& input,
                                   absolute_time_duration& delay,
                                   event_queue::queue& queue) {
    if (std::exchange(value.source_output_finished_, true)) {
      return false;
    }
    close_current_output(value,
                         input,
                         delay,
                         queue);
    return true;
  }

  enum class extra_output_modifiers {
    live,
    key_down_snapshot,
    key_down_snapshot_with_live_suppression,
  };

  template <typename Post>
  static void with_extra_output_modifiers(match& value,
                                          const modifier_output_context& context,
                                          extra_output_modifiers modifiers,
                                          Post post_events) {
    const auto emit = [&](const std::unordered_set<modifier_flag>* snapshot_flags) {
      const auto change = [&](event_type type) {
        post_mandatory_modifier_change(value,
                                       type,
                                       context,
                                       snapshot_flags);
      };
      change(event_type::key_up);
      post_events();
      change(event_type::key_down);
    };

    if (modifiers == extra_output_modifiers::live) {
      emit(nullptr);
    } else {
      scoped_modifier_snapshot snapshot(value.output_.key_down_modifiers,
                                        context.time_stamp,
                                        context.delay,
                                        context.queue,
                                        context.output_press_id);
      emit(modifiers == extra_output_modifiers::key_down_snapshot ? &snapshot.get_flags() : nullptr);
    }
  }

private:
  struct inherited_modifiers final {
    std::unordered_set<modifier_flag> carried;
    deferred_modifier_key_up_event_filter before_output;
  };

  // Simple Modifications stage (shared by both examples)
  // {
  //   "type": "basic",
  //   "from": { "key_code": "1", "modifiers": { "optional": ["any"] } },
  //   "to": [{ "key_code": "1", "modifiers": ["left_shift"] }]
  // }
  //
  // Complex Modifications stage (optional Shift)
  // {
  //   "type": "basic",
  //   "from": { "key_code": "1", "modifiers": { "optional": ["shift"] } },
  //   "to": [{ "key_code": "2" }]
  // }
  //
  // Complex Modifications stage (mandatory Shift)
  // {
  //   "type": "basic",
  //   "from": { "key_code": "1", "modifiers": { "mandatory": ["shift"] } },
  //   "to": [{ "key_code": "2" }]
  // }
  //
  // Test each Complex Modifications rule separately. In both
  // cases, the physical input is 1 with no modifiers, and the
  // output of Simple Modifications is Left Shift+1.
  //
  // carries_generated_modifiers selects the
  // deferred_modifier_key_up_event_scope passed to post_output.
  // It is true when at least one modifier generated upstream for
  // this input is outside the current rule's mandatory modifier set.
  // true selects deferred_modifier_key_up_event_scope::except_same_origin.
  // false selects deferred_modifier_key_up_event_scope::all.
  //
  // | Complex rule    | carries_generated_modifiers | Initial output                 | Initial output  |
  // |                 |                             | with scope::except_same_origin | with scope::all |
  // |-----------------|-----------------------------|--------------------------------|-----------------|
  // | Optional Shift  | true                        | Left Shift+2 (selected)        | 2 (unexpected)  |
  // | Mandatory Shift | false                       | 2                              | 2 (selected)    |
  //
  // With deferred_modifier_key_up_event_scope::all, the pending
  // Left Shift release is sent before 2. With
  // deferred_modifier_key_up_event_scope::except_same_origin,
  // that release stays pending. The mandatory rule still
  // temporarily clears Shift while sending 2.
  //
  // With the mandatory Shift rule, hold 1 and then press Left
  // Control. The virtual HID reports show why this case uses all.
  //
  // | Physical input        | Held with scope::except_same_origin    | Held with scope::all |
  // |-----------------------|----------------------------------------|----------------------|
  // | Press 1               | 2                                      | 2                    |
  // | Press Left Control    | Left Control+Left Shift+2 (unexpected) | Left Control+2       |
  //
  // With deferred_modifier_key_up_event_scope::except_same_origin,
  // the mandatory rule restores the generated Left Shift in the
  // queue after sending 2. Pressing Left Control syncs that Shift
  // to the virtual keyboard. Using
  // deferred_modifier_key_up_event_scope::all for the mandatory
  // case releases the generated Shift before sending 2, leaving
  // nothing for the mandatory rule to restore.
  //
  // With the selected scopes in the first table, pressing B while
  // holding 1 sends B without the generated Left Shift. For the
  // optional Shift rule, carries_generated_modifiers is true and
  // the pending Left Shift release is sent before B.
  //
  // A rule can also require generated Control and carry generated
  // Shift. In that case, release Control early and keep Shift
  // pending. Match the release to the active modifier's identity
  // because an intermediate rule can change its key code.
  [[nodiscard]] static inherited_modifiers inherit_modifiers(const output& output,
                                                             const event_queue::entry& input,
                                                             const event_queue::queue& queue) {
    inherited_modifiers result;
    result.carried = output.generated_modifiers;
    std::erase_if(result.carried,
                  [&](auto modifier) {
                    return output.mandatory_modifiers.contains(modifier);
                  });
    const bool carries_generated_modifiers = !result.carried.empty();
    if (carries_generated_modifiers) {
      result.before_output = {
          .scope = deferred_modifier_key_up_event_scope::except_same_origin,
          .release_ids = queue.find_deferred_modifier_releases(input, output.mandatory_modifiers),
      };
    }
    return result;
  }

  [[nodiscard]] static event_queue::output_press_ids releases_after_key_down(
      bool ends_with_tap,
      const match& value,
      const inherited_modifiers& inherited,
      const event_queue::entry& input,
      const event_queue::queue& queue) {
    // A completed tap has already emitted its key_up and no longer needs
    // the generated modifiers it carried.
    if (!ends_with_tap || inherited.carried.empty() || value.transforms_generated_modifier()) {
      return {};
    }
    return queue.find_deferred_modifier_releases(input, inherited.carried);
  }

public:
  [[nodiscard]] static bool starts_new_output(const to_event_definitions& definitions) {
    return std::ranges::any_of(definitions,
                               [](const auto& to) {
                                 if (!to->make_modifier_events().empty()) {
                                   return true;
                                 }
                                 if (auto event = to->get_event_definition().to_event()) {
                                   if (auto key = event->template get_if<momentary_switch_event>()) {
                                     // Real keys and pointing buttons can end repeat. Motion and vk_none cannot.
                                     return key->valid();
                                   }
                                 }
                                 return false;
                               });
  }

  template <typename ResolveDefinitions>
  [[nodiscard]] static bool starts_new_output(const match& value, ResolveDefinitions resolve_definitions) {
    // A transformation of a generated modifier stays in the operation that
    // owns the modifier, even if it emits a different key code.
    return !value.get_halted() &&
           !value.transforms_generated_modifier() &&
           starts_new_output(resolve_definitions());
  }

  [[nodiscard]] static bool applies_rules(const event_queue::entry& input,
                                          const event_queue::queue& queue) {
    // Forward every suppression for bookkeeping. Apply rules when the press changes.
    return !input.get_modifier_suppression() || queue.modifier_suppression_changes_press(input);
  }

  [[nodiscard]] static bool cancels_to_if_alone(const event_queue::event& event) {
    auto key = event.get_if<momentary_switch_event>();
    return !key || key->valid();
  }

  void add_rule(const manipulators::base& rule) {
    rules_.try_emplace(&rule, rule_state{.order = next_rule_order_++});
  }

  void remove_rule(const manipulators::base& rule) {
    if (auto it = rules_.find(&rule); it != rules_.end()) {
      active_rules_.erase(it->second.order);
      rules_.erase(it);
    }
  }

  void add_match(const manipulators::base& rule, pqrs::not_null_shared_ptr_t<match> value) {
    auto& state = rules_.at(&rule);
    if (state.matches.empty()) {
      auto matches = std::exchange(state.matches, {});
      matches.push_back(std::move(value));
      active_rules_.emplace(state.order, &state);
      state.matches = std::move(matches);
    } else {
      state.matches.push_back(std::move(value));
    }
  }

  [[nodiscard]] bool already_manipulated(const event_queue::entry& input) const {
    // Key-down entries in a simultaneous match can remain in the input queue
    // after the first entry starts the match.
    if (input.get_event_type() != event_type::key_down) {
      return false;
    }

    const manipulators::from_event source(input);
    return std::ranges::any_of(active_rules_,
                               [&](const auto& entry) {
                                 return std::ranges::any_of(entry.second->matches,
                                                            [&](const auto& value) {
                                                              return value->from_event_exists(source);
                                                            });
                               });
  }

  [[nodiscard]] bool has_active_matches(const manipulators::base& rule) const {
    auto it = rules_.find(&rule);
    return it != rules_.end() && !it->second.matches.empty();
  }

  std::shared_ptr<match> release_source(const manipulators::base& rule, const manipulators::from_event& source) {
    auto& state = rules_.at(&rule);
    auto& matches = state.matches;
    auto it = std::ranges::find_if(matches,
                                   [&](const auto& value) {
                                     return value->from_event_exists(source);
                                   });
    if (it == matches.end()) {
      return nullptr;
    }

    std::shared_ptr<match> value = *it;
    value->erase_from_event(source);
    if (value->get_from_events().empty()) {
      matches.erase(it);
      if (matches.empty()) {
        active_rules_.erase(state.order);
      }
    }
    return value;
  }

  [[nodiscard]] event_queue::event::released_device_output update_device_output(
      const event_queue::entry& input,
      event_queue::queue& queue) {
    using event = event_queue::event;
    const auto device = input.get_device_id();
    const auto type = input.get_event().get_type();
    switch (type) {
      case event::type::device_keys_and_pointing_buttons_are_released:
      case event::type::cgeventtap_fallback_secure_input_started:
        if (type == event::type::device_keys_and_pointing_buttons_are_released &&
            (input.get_event().preserves_held_output() || has_output_held_by_another_device(device))) {
          return event::released_device_output::preserve;
        }
        queue.erase_all_active_modifier_flags_except_lock_and_sticky(device);
        queue.erase_all_active_pointing_buttons_except_lock(device);
        // CGEventTap may never deliver key_up for inputs held when Secure Event Input starts.
        if (type == event::type::cgeventtap_fallback_secure_input_started) {
          handle_device_input_ended(input, queue);
        }
        break;

      case event::type::device_ungrabbed:
        queue.erase_all_active_modifier_flags(device);
        queue.erase_all_active_pointing_buttons(device);
        handle_device_input_ended(input, queue);
        break;

      default:
        break;
    }
    return event::released_device_output::release;
  }

private:
  [[nodiscard]] bool has_output_held_by_another_device(device_id device) const {
    const auto has_pending_output = [&](const match& value) {
      const auto& output = value.output_;
      // A modifier tap can finish before the suppression that surrounded it.
      return (value.get_output_device_id() == device && !output.pending_key_ups_.empty()) ||
             std::ranges::any_of(output.suppressed_mandatory_modifiers,
                                 [&](const auto& suppression) {
                                   return suppression.second.origin.device_id == device;
                                 });
    };
    for (const auto& [order, state] : active_rules_) {
      for (const auto& value : state->matches) {
        const auto replacement = value->replacement_.get();
        if ((has_pending_output(*value) || (replacement && has_pending_output(*replacement))) &&
            std::ranges::any_of(value->get_from_events(),
                                [&](const auto& source) {
                                  return source.get_device_id() != device;
                                })) {
          return true;
        }
      }
    }
    return false;
  }

  void handle_device_input_ended(const event_queue::entry& input, event_queue::queue& queue) {
    const auto device = input.get_device_id();
    absolute_time_duration delay(0);
    auto end_output = [&](match& value, bool has_sources) {
      auto& output = value.output_;
      std::erase_if(output.suppressed_mandatory_modifiers,
                    [&](const auto& suppression) {
                      return suppression.second.origin.device_id == device;
                    });

      const auto owner = value.get_output_device_id();
      if (!owner || (has_sources && *owner != device)) {
        return;
      }

      if (*owner == device) {
        // The lifecycle event releases this device's HID output downstream.
        // A set_variable key_up still needs to reach each queue's environment.
        std::erase_if(output.pending_key_ups_,
                      [](const auto& key_up) {
                        return key_up.event.event.get_type() != event_queue::event::type::set_variable;
                      });
      }
      close_current_output(value,
                           input,
                           delay,
                           queue);
      value.output_device_id_.reset();
      value.source_output_finished_ = true;
    };

    for (auto it = active_rules_.begin(); it != active_rules_.end();) {
      auto& matches = it->second->matches;
      std::erase_if(matches,
                    [&](const auto& value) {
                      value->erase_from_events_by_device_id(device);
                      const bool has_sources = !value->get_from_events().empty();
                      end_output(*value, has_sources);
                      if (auto replacement = value->replacement_.get()) {
                        // The remaining inputs of the owner govern the replacement's lifetime.
                        end_output(*replacement, has_sources);
                        if (!replacement->get_output_device_id()) {
                          value->replacement_.reset();
                        }
                      }
                      return !has_sources;
                    });
      if (matches.empty()) {
        it = active_rules_.erase(it);
      } else {
        ++it;
      }
    }
    queue.advance_time_stamp_delay(delay, event_queue::queue::output_time_stamp_position::next_output);
  }

public:
  void cancel_to_if_alone(const event_queue::entry& input) {
    const auto& event = input.get_event();
    const auto* tap_button = event.get_pointing_button_from_event_tap();
    const bool tap_scroll = event.get_type() == event_queue::event::type::scroll_event_from_event_tap;
    const auto motion = event.get_pointing_motion();
    if (!tap_scroll &&
        !(input.get_event_type() == event_type::key_down && (tap_button || event.get_if<momentary_switch_event>())) &&
        !(motion && (motion->get_vertical_wheel() != 0 || motion->get_horizontal_wheel() != 0))) {
      return;
    }

    std::optional<manipulators::from_event> source;
    if (tap_button) {
      const event_queue::event button(*tap_button);
      source.emplace(input.get_device_id(), button);
    } else if (!tap_scroll) {
      source.emplace(input);
    }
    for (const auto& [order, state] : active_rules_) {
      for (const auto& value : state->matches) {
        if (!source || !value->from_event_exists(*source)) {
          value->alone_ = false;
        }
      }
    }
  }

  void finish_input(const event_queue::entry& input,
                    event_queue::queue& queue,
                    bool forwards_input) {
    if (forwards_input) {
      post_early_key_ups(input,
                         queue,
                         {.scope = deferred_modifier_key_up_event_scope::except_front_input_event},
                         true);
    }
    if (input.get_event_type() == event_type::key_down) {
      for (const auto& [order, state] : active_rules_) {
        for (const auto& value : state->matches) {
          if (auto replacement = value->replacement_.get()) {
            replacement->finish_replacement_trigger(input);
          }
        }
      }
    }
  }

  void post_early_key_ups(const event_queue::entry& input,
                          event_queue::queue& queue,
                          const deferred_modifier_key_up_event_filter& filter,
                          bool is_current_stage) {
    const auto scope = filter.scope;
    if (scope == deferred_modifier_key_up_event_scope::except_front_input_event) {
      auto key = input.get_event().get_if<momentary_switch_event>();
      // A pointing button is an explicit operation even though it does not stop repeat.
      if (input.get_event_type() != event_type::key_down ||
          !key || (!key->interrupts_key_repeat() && !key->pointing_button())) {
        return;
      }
    }

    const bool excludes_same_origin = scope == deferred_modifier_key_up_event_scope::except_front_input_event ||
                                      scope == deferred_modifier_key_up_event_scope::except_same_origin;
    // Preserve rule order, then match order, including the timestamp delay
    // between releases from different rules.
    for (const auto& [order, state] : active_rules_) {
      absolute_time_duration delay(0);
      auto post_output_releases = [&](output& output, bool is_replacement_trigger = false) {
        output.post_early_key_ups(
            input.get_event_time_stamp(),
            delay,
            queue,
            [&](const auto& key_up) {
              return should_release_early(input, key_up, filter, is_replacement_trigger);
            });
      };
      for (const auto& value : state->matches) {
        post_output_releases(value->output_);
        if (auto replacement = value->replacement_.get()) {
          // Forwarding the first trigger keeps the modifiers it just generated.
          // A later press of that key can release them before it is forwarded.
          post_output_releases(replacement->output_,
                               excludes_same_origin && is_current_stage &&
                                   replacement->is_pending_replacement_trigger(input));
        }
      }
      queue.advance_time_stamp_delay(delay, event_queue::queue::output_time_stamp_position::next_output);
    }
  }

private:
  [[nodiscard]] static bool should_release_early(const event_queue::entry& input,
                                                 const pending_key_up& key_up,
                                                 const deferred_modifier_key_up_event_filter& filter,
                                                 bool is_replacement_trigger) {
    const auto same_output = [&] {
      return is_replacement_trigger || belongs_to_same_output(input, key_up);
    };
    const auto selected = [&] {
      return filter.release_ids.contains(event_queue::get_output_press_id(key_up.event.output_press));
    };
    switch (filter.scope) {
      case deferred_modifier_key_up_event_scope::all:
        return true;
      case deferred_modifier_key_up_event_scope::except_front_input_event:
        return !same_output();
      case deferred_modifier_key_up_event_scope::except_same_origin:
        return !same_output() || selected();
      case deferred_modifier_key_up_event_scope::selected_releases:
        return selected();
    }
    return false;
  }

  [[nodiscard]] static bool belongs_to_same_output(const event_queue::entry& input,
                                                   const pending_key_up& key_up) {
    const auto pending_origin = event_queue::associated_output_press(event_queue::get_output_press_id(key_up.event.output_press));
    const auto input_origin = input.get_associated_output_press_id();
    return pending_origin && has_output_press_origin(input_origin, pending_origin);
  }

  [[nodiscard]] static bool has_output_press_origin(const event_queue::output_press_id& press,
                                                    const event_queue::output_press_id& origin) {
    for (auto current = press; current; current = current->parent) {
      if (current == origin) {
        return true;
      }
    }
    return false;
  }

public:
  // Routes output operations through the current stage and its upstream stages.
  // Delayed actions can retain the session. Its callbacks and queues refer
  // weakly to the live managers and queues.
  class session final {
  public:
    struct callbacks final {
      std::function<void(const event_queue::entry&,
                         event_queue::queue&,
                         const deferred_modifier_key_up_event_filter&,
                         bool is_current_stage)>
          post_deferred_modifier_key_up_events;
      std::function<void(const event_queue::entry&)> cancel_to_if_alone;
    };

    struct stage final {
      callbacks handlers;
      std::weak_ptr<event_queue::queue> output_queue;
    };

    explicit session(std::vector<stage> stages)
        : stages_(std::move(stages)) {
    }

    explicit session(callbacks handlers)
        : session(std::vector<stage>{{.handlers = std::move(handlers)}}) {
    }

    // Run a complete output operation after releasing modifiers that were kept
    // pressed solely for a previous repeating output.
    //
    // Early releases are added before post_events writes the new output.
    template <typename F>
    decltype(auto) post(const event_queue::entry& front_input_event,
                        event_queue::queue& output_event_queue,
                        F&& post_events,
                        const deferred_modifier_key_up_event_filter& filter = {}) const {
      post_deferred_modifier_key_up_events(front_input_event, output_event_queue, filter);

      return std::forward<F>(post_events)(output_event_queue);
    }

    void cancel_to_if_alone(const event_queue::entry& front_input_event) const {
      // Cancel synchronously, before a queued source key_up can emit to_if_alone.
      for (const auto& stage : stages_) {
        if (stage.handlers.cancel_to_if_alone) {
          stage.handlers.cancel_to_if_alone(front_input_event);
        }
      }
    }

    template <typename ResolveDefinitions, typename Post>
    auto post_key_down(const match& value,
                       const event_queue::entry& input,
                       event_queue::queue& queue,
                       const absolute_time_duration& delay,
                       ResolveDefinitions resolve_definitions,
                       Post post_events) const {
      const auto inherited = inherit_modifiers(value.output_, input, queue);
      if (starts_new_output(value, resolve_definitions)) {
        post_deferred_modifier_key_up_events(input, queue, inherited.before_output);
      }
      auto result = post_events();
      finish_key_down_output(result.ends_with_tap,
                             value,
                             inherited,
                             input,
                             delay,
                             queue);
      return result;
    }

  private:
    void finish_key_down_output(bool ends_with_tap,
                                const match& value,
                                const inherited_modifiers& inherited,
                                const event_queue::entry& input,
                                absolute_time_duration delay,
                                event_queue::queue& queue) const {
      auto release_ids = releases_after_key_down(ends_with_tap,
                                                 value,
                                                 inherited,
                                                 input,
                                                 queue);
      if (!release_ids.empty()) {
        auto after_output = input;
        after_output.get_event_time_stamp().set_time_stamp(input.get_event_time_stamp().get_time_stamp() + delay);
        post_deferred_modifier_key_up_events(
            after_output,
            queue,
            {
                .scope = deferred_modifier_key_up_event_scope::selected_releases,
                .release_ids = std::move(release_ids),
            });
      }
    }

    void post_deferred_modifier_key_up_events(const event_queue::entry& input,
                                              event_queue::queue& target_queue,
                                              const deferred_modifier_key_up_event_filter& filter) const {
      for (std::size_t owner = 0; owner < stages_.size(); ++owner) {
        const auto& post_key_ups = stages_[owner].handlers.post_deferred_modifier_key_up_events;
        if (!post_key_ups) {
          continue;
        }

        const auto first_new_entry = target_queue.get_entries().size();
        post_key_ups(input, target_queue, filter, owner + 1 == stages_.size());

        // Post releases directly in the current stage, then apply their
        // modifier changes to every queue they would otherwise have passed.
        const auto& entries = target_queue.get_entries();
        for (auto entry = first_new_entry; entry < entries.size(); ++entry) {
          for (auto skipped = owner; skipped + 1 < stages_.size(); ++skipped) {
            if (auto queue = stages_[skipped].output_queue.lock()) {
              queue->apply_modifier_state(entries[entry]);
            }
          }
        }
      }
    }

    std::vector<stage> stages_;
  };

private:
  static void post_output_event(const event_queue::event& event,
                                const to_event_definition& definition,
                                const std::vector<momentary_switch_event>& modifiers,
                                modifier_output_context context,
                                bool output_only_modifier,
                                const accompanying_modifier_policy& modifier_policy,
                                std::optional<release_timing> key_release,
                                output* deferred_output) {
    const auto press = make_key_output_press(event,
                                             context.output_press_id,
                                             {.output_only_modifier = output_only_modifier,
                                              .defers_modifier_release = key_release.has_value()});
    context.output_press_id = press.associated_press_id;
    auto modifier_releases = press_accompanying_modifiers(modifiers, context, modifier_policy);
    auto key_event = make_key_output_event_parameters(event, press.event, is_lazy(configured_modifier_report(definition)), context);
    post_key_output_event(key_event, context);

    key_event.event_type = event_type::key_up;
    if (key_release) {
      deferred_output->pending_key_ups_.push_back({.event = std::move(key_event), .timing = *key_release});
    } else {
      context.delay += pqrs::osx::chrono::make_absolute_time_duration(definition.get_hold_down_milliseconds());
      post_key_output_event(std::move(key_event), context);
    }

    for (auto& release : modifier_releases) {
      if (modifier_policy.keep_pressed) {
        deferred_output->pending_key_ups_.push_back(std::move(release));
      } else {
        release.post(context.time_stamp, context.delay, context.queue, release_timing::source_key_up);
      }
    }
  }

  struct rule_state final {
    std::size_t order;
    std::weak_ptr<match> replacement_owner;
    std::vector<pqrs::not_null_shared_ptr_t<match>> matches;
  };

  std::size_t next_rule_order_{0};
  std::unordered_map<const manipulators::base*, rule_state> rules_;
  // Only rules with live matches participate in ordered walks. Rehashing rules_
  // preserves pointers to its elements.
  std::map<std::size_t, rule_state*> active_rules_;
};

} // namespace krbn::manipulator
