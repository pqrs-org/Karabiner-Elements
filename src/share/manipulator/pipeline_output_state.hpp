#pragma once

#include "event_queue.hpp"
#include "manipulator/pipeline_output_router.hpp"
#include "manipulator/types/to_event_definition.hpp"
#include "manipulators/basic/simultaneous_options.hpp"
#include "manipulators/from_event.hpp"
#include <algorithm>
#include <cstdlib>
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

  // A remapped key gets a new press ID with a link to the input press.
  // An output-only modifier refers to the key it accompanies.
  [[nodiscard]] static event_queue::press_tracking_data make_key_output_press(
      const event_queue::event& event,
      const event_queue::output_press_id& associated_output,
      const key_output_press_policy& policy,
      const event_queue::press_source_devices& source_devices,
      const event_queue::output_press_id& source_press = {},
      std::optional<device_id> source_device_id = std::nullopt) {
    event_queue::output_press_id press;
    // vk_none can match an explicit downstream rule even without a HID report.
    if (auto key = event.get_if<momentary_switch_event>(); key && !key->logitech_hidpp_button()) {
      if (policy.output_only_modifier && key->modifier_flag()) {
        const auto associated_press = associated_output ? associated_output : std::make_shared<const event_queue::output_press>();
        press = event_queue::make_accompanying_modifier_press(associated_press, true, policy.defers_modifier_release, source_press, source_device_id);
      } else {
        press = std::make_shared<const event_queue::output_press>(event_queue::output_press{
            .parent = source_press ? source_press : associated_output,
            .parent_device_id = source_device_id,
        });
      }
    }
    return {std::move(press), source_devices};
  }

  struct modifier_output_context final {
    krbn::device_id device_id;
    const event_queue::event_time_stamp& time_stamp;
    absolute_time_duration& delay;
    event_queue::queue& queue;
    event_queue::output_press_id associated_output_id;
    event_queue::press_source_devices source_devices;
    // A remap can preserve its source press separately from modifier association.
    event_queue::output_press_id source_press_id;
    std::optional<krbn::device_id> source_press_device_id;

    [[nodiscard]] static modifier_output_context from_entry(
        const event_queue::entry& input,
        absolute_time_duration& delay,
        event_queue::queue& queue) {
      return {
          .device_id = input.get_device_id(),
          .time_stamp = input.get_event_time_stamp(),
          .delay = delay,
          .queue = queue,
          .associated_output_id = input.get_associated_output_press_id(),
          .source_press_id = input.get_output_press_id(),
      };
    }
  };

  [[nodiscard]] static event_queue::entry::parameters make_key_output_event_parameters(
      const event_queue::event& event,
      const event_queue::press_tracking_data& press_tracking,
      bool lazy,
      const modifier_output_context& context) {
    return {
        .device_id = context.device_id,
        .event = event,
        .event_type = event_type::key_down,
        .state = event_queue::state::manipulated,
        .lazy = lazy,
        .press_tracking = press_tracking,
    };
  }

  static void post_modifier(const momentary_switch_event& modifier,
                            event_type type,
                            const modifier_output_context& context,
                            event_queue::press_tracking_data press_tracking = {},
                            modifier_report report = modifier_report::next_sync) {
    if (modifier.valid()) {
      const auto [event, event_type] = make_modifier_event(modifier, type);
      post_timed_output(
          {
              .device_id = context.device_id,
              .event = event,
              .event_type = event_type,
              .state = event_queue::state::manipulated,
              .lazy = is_lazy(report),
              .press_tracking = std::move(press_tracking),
          },
          context.time_stamp,
          context.delay,
          context.queue);
    }
  }

  [[nodiscard]] static std::pair<event_queue::event, event_type> make_modifier_event(const momentary_switch_event& modifier,
                                                                                     event_type type) {
    if (modifier.caps_lock()) {
      // Modifier declarations affect matching. An explicit key code takes
      // the ordinary output path and sends a Caps Lock key event.
      return {event_queue::event::make_caps_lock_matching_modifier_event(type == event_type::key_down), event_type::single};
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
              release_timing trigger,
              bool interrupted = false) const {
      auto parameters = event;
      parameters.interrupted = interrupted;
      if (trigger == release_timing::before_unrelated_output) {
        parameters.lazy = is_lazy(modifier_report::immediate);
      }
      post_timed_output(std::move(parameters), time_stamp, delay, queue);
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
    if (modifiers.empty()) {
      return releases;
    }
    releases.reserve(modifiers.size());
    const auto associated_press = context.associated_output_id ? context.associated_output_id : std::make_shared<const event_queue::output_press>();
    for (const auto& modifier : modifiers) {
      if (!modifier.valid()) {
        continue;
      }

      const bool preserve_fn = policy.keep_pressed && policy.preserve_fn &&
                               modifier.make_modifier_flag() == modifier_flag::fn;
      const auto press = event_queue::make_accompanying_modifier_press(
          associated_press,
          policy.output_only,
          policy.keep_pressed && policy.output_only && (modifier.caps_lock() || modifier.make_modifier_flag()));
      const event_queue::press_tracking_data press_tracking(press, context.source_devices);
      post_modifier(modifier, event_type::key_down, context, press_tracking, policy.press_report);
      const auto [event, type] = make_modifier_event(modifier, event_type::key_up);
      releases.push_back({
          .event = {
              .device_id = context.device_id,
              .event = event,
              .event_type = type,
              .state = event_queue::state::manipulated,
              .lazy = !preserve_fn,
              .press_tracking = press_tracking,
          },
          .timing = policy.output_only && !preserve_fn ? release_timing::before_unrelated_output : release_timing::source_key_up,
      });
    }
    return releases;
  }

private:
  struct regular_modifier_suppression final {
    modifier_flag modifier;
    krbn::device_id device_id;
    event_queue::modifier_suppression_event event;

    void post(event_type type, modifier_output_context context) const {
      context.device_id = device_id;
      post_modifier(momentary_switch_event(modifier), type, context, event);
    }
  };

  [[nodiscard]] static std::optional<regular_modifier_suppression> make_regular_modifier_suppression(
      modifier_flag modifier,
      const modifier_output_context& context) {
    if (!context.queue.get_regular_matching_modifier_flag_manager().is_pressed(modifier)) {
      return std::nullopt;
    }

    const auto press = context.queue.find_regular_modifier_press(modifier, context.device_id);
    return regular_modifier_suppression{
        .modifier = modifier,
        .device_id = press ? press->origin.device_id : context.device_id,
        .event = {
            .output_press_id = press ? press->origin.output_press_id : nullptr,
            .suppression_id = std::make_shared<const event_queue::modifier_suppression>(press ? press->source_devices : nullptr),
        },
    };
  }

public:
  template <typename Post>
  static void with_suppressed_regular_modifiers(const std::unordered_set<modifier_flag>& modifiers,
                                                const modifier_output_context& context,
                                                Post post) {
    std::vector<regular_modifier_suppression> suppressed;
    const auto& effective = context.queue.get_output_modifier_flag_manager();

    for (auto modifier : modifiers) {
      if (!effective.is_pressed(modifier)) {
        continue;
      }
      if (auto suppression = make_regular_modifier_suppression(modifier, context)) {
        suppression->post(event_type::key_up, context);
        suppressed.push_back(std::move(*suppression));
      }
    }
    post();
    for (const auto& suppression : suppressed) {
      suppression.post(event_type::key_down, context);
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
      struct generated_suppression final {
        krbn::device_id device_id;
        event_queue::modifier_suppression_event event;
      };
      struct adjustment final {
        krbn::device_id device_id;
        event_queue::press_tracking_data tracking;
      };

      krbn::device_id input_device_id;
      std::optional<regular_modifier_suppression> regular;
      std::vector<generated_suppression> generated_suppressions;
      std::vector<adjustment> adjustments;

      [[nodiscard]] bool empty() const {
        return !regular && generated_suppressions.empty() && adjustments.empty();
      }

      void handle_device_ungrabbed(const modifier_output_context& context) {
        const auto device = context.device_id;
        std::erase_if(generated_suppressions, [device](const auto& value) { return value.device_id == device; });
        std::erase_if(adjustments, [device](const auto& value) { return value.device_id == device; });
        if (regular && regular->device_id == device) {
          // A later stage can still hold a remapped press on another device.
          if (regular->event.output_press_id) {
            regular->post(event_type::key_down, context);
          }
          regular.reset();
        }
      }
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
                      event_queue::queue& queue,
                      bool interrupted) {
      for (const auto& key_up : pending_key_ups_) {
        key_up.post(time_stamp, delay, queue, release_timing::source_key_up, interrupted);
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
    using key_up_when = manipulators::basic::simultaneous_options::key_up_when;

  public:
    match(const std::vector<manipulators::from_event>& from_events,
          const std::unordered_set<modifier_flag>& from_mandatory_modifiers,
          absolute_time_point key_down_time_stamp,
          device_id output_device_id,
          modifier_snapshot key_down_modifiers,
          std::unordered_set<modifier_flag> output_only_modifier_flags,
          key_up_when release_policy = key_up_when::any,
          const event_queue::press_source_devices& additional_source_devices = {})
        : from_events_(from_events),
          single_source_device_id_(output_device_id),
          source_devices_(collect_source_devices(from_events, output_device_id, additional_source_devices)),
          output_(from_mandatory_modifiers,
                  std::move(output_only_modifier_flags),
                  std::move(key_down_modifiers)),
          key_down_time_stamp_(key_down_time_stamp),
          output_device_id_(output_device_id),
          release_policy_(release_policy) {
    }

    [[nodiscard]] const std::vector<manipulators::from_event>& get_from_events() const {
      return from_events_;
    }

    [[nodiscard]] const event_queue::press_source_devices& get_source_devices() const {
      return source_devices_;
    }

    [[nodiscard]] bool has_source_device(device_id device) const {
      return source_devices_ ? source_devices_->contains(device) : single_source_device_id_ == device;
    }

    [[nodiscard]] bool releases_output_when_source_ends() const {
      return release_policy_ == key_up_when::any || from_events_.empty();
    }

    [[nodiscard]] bool has_interrupted_source() const {
      return source_interrupted_;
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
    [[nodiscard]] static event_queue::press_source_devices collect_source_devices(
        const std::vector<manipulators::from_event>& sources,
        device_id output_device,
        const event_queue::press_source_devices& additional_sources) {
      if (!additional_sources && sources.size() == 1 && sources.front().get_device_id() == output_device) {
        return sources.front().get_source_devices();
      }

      std::unordered_set<device_id> devices{output_device};
      if (additional_sources) {
        devices.insert(additional_sources->begin(), additional_sources->end());
      }
      for (const auto& source : sources) {
        if (const auto& inherited = source.get_source_devices()) {
          devices.insert(inherited->begin(), inherited->end());
        } else {
          devices.insert(source.get_device_id());
        }
      }
      if (devices.size() == 1) {
        return {};
      }
      return std::make_shared<const std::unordered_set<device_id>>(std::move(devices));
    }

    [[nodiscard]] bool from_event_exists(const manipulators::from_event& from_event) const {
      return std::ranges::contains(from_events_, from_event);
    }

    void erase_from_event(const manipulators::from_event& from_event) {
      std::erase(from_events_, from_event);
    }

    void mark_source_interrupted() {
      source_interrupted_ = true;
      alone_ = false;
    }

    void interrupt_active_sources_from_device(device_id device) {
      if (std::ranges::any_of(from_events_, [&](const auto& source) { return source.has_source_device(device); })) {
        mark_source_interrupted();
      }
    }

    bool erase_from_events_by_device_id(device_id device_id) {
      return std::erase_if(from_events_,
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
    // Keep the source devices even after key_up removes their active presses.
    const device_id single_source_device_id_;
    event_queue::press_source_devices source_devices_;
    output output_;
    // The trigger identifies the replacement output. Its lifetime belongs to
    // this match, whose inputs alone participate in input matching.
    std::unique_ptr<match> replacement_;
    absolute_time_point key_down_time_stamp_;
    std::optional<device_id> output_device_id_;
    key_up_when release_policy_;
    bool alone_{true};
    bool source_interrupted_{false};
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
                             const modifier_output_context& context,
                             std::optional<device_id> replay_released_generated_modifiers_on = std::nullopt)
        : flags_(snapshot.flags),
          replay_released_generated_modifiers_on_(replay_released_generated_modifiers_on),
          context_(context) {
      if (!context_.associated_output_id) {
        context_.associated_output_id = std::make_shared<const event_queue::output_press>();
      }
      for (const auto& press : snapshot.generated_presses) {
        if (replay_released_generated_modifiers_on_ || context_.queue.is_output_only_modifier_pressed(press)) {
          generated_flags_.insert(press.modifier);
        }
      }
      for (const auto& press : snapshot.generated_presses) {
        if (!generated_flags_.contains(press.modifier)) {
          flags_.erase(press.modifier);
        }
      }

      auto& current_modifiers = context_.queue.get_output_modifier_flag_manager();
      const auto caps_lock = modifier_flag::caps_lock;
      const auto caps_lock_count = current_modifiers.caps_lock_matching_count();
      auto scoped_flags = flags_;
      // Replay Caps Lock with balanced matching changes, independently of LED
      // or sticky state. Leave Caps Lock out of the generic snapshot changes.
      if (caps_lock_count > 0) {
        scoped_flags.insert(caps_lock);
      } else {
        scoped_flags.erase(caps_lock);
      }

      std::vector<modifier_flag_manager::active_modifier_flag> apply;
      {
        modifier_flag_manager::scoped_modifier_flags scoped(current_modifiers, std::move(scoped_flags));
        apply = scoped.get_scoped_active_modifier_flags();
      }

      const auto delta = flags_.contains(caps_lock) ? std::max(0, 1 - caps_lock_count)
                                                    : -std::max(0, caps_lock_count);
      using type = modifier_flag_manager::active_modifier_flag::type;
      for (int i = 0; i < std::abs(delta); ++i) {
        apply.emplace_back(delta > 0 ? type::increase : type::decrease, caps_lock, device_id(0));
      }
      for (const auto& flag : apply) {
        const auto tracking = make_snapshot_tracking(flag);
        post_change(flag, tracking);
        restore_.emplace_back(
            modifier_flag_manager::active_modifier_flag(flag.get_inverse_type(), flag.get_modifier_flag(), flag.get_device_id()),
            tracking);
      }
    }

    scoped_modifier_snapshot(const scoped_modifier_snapshot&) = delete;
    scoped_modifier_snapshot& operator=(const scoped_modifier_snapshot&) = delete;

    ~scoped_modifier_snapshot() {
      for (const auto& [flag, tracking] : restore_) {
        post_change(flag, tracking);
      }
    }

    [[nodiscard]] const std::unordered_set<modifier_flag>& get_flags() const {
      return flags_;
    }

  private:
    [[nodiscard]] event_queue::press_tracking_data make_snapshot_tracking(
        const modifier_flag_manager::active_modifier_flag& flag) const {
      const bool generated = generated_flags_.contains(flag.get_modifier_flag());
      if (flag.get_count() > 0) {
        return {
            generated ? event_queue::make_accompanying_modifier_press(context_.associated_output_id, true)
                      : std::make_shared<const event_queue::output_press>(),
            context_.source_devices,
        };
      }
      if (generated) {
        return event_queue::press_tracking_data::make_output_only_modifier_adjustment(
            context_.associated_output_id, context_.source_devices);
      }
      return {};
    }

    void post_change(const modifier_flag_manager::active_modifier_flag& flag,
                     const event_queue::press_tracking_data& tracking) {
      auto context = context_;
      context.device_id = tracking.is_output_only_modifier()
                              ? replay_released_generated_modifiers_on_.value_or(flag.get_device_id())
                              : flag.get_device_id();
      post_modifier(momentary_switch_event(flag.get_modifier_flag()),
                    flag.get_count() > 0 ? event_type::key_down : event_type::key_up,
                    context,
                    tracking);
    }

    std::unordered_set<modifier_flag> flags_;
    std::unordered_set<modifier_flag> generated_flags_;
    std::optional<device_id> replay_released_generated_modifiers_on_;
    modifier_output_context context_;
    std::vector<std::pair<modifier_flag_manager::active_modifier_flag, event_queue::press_tracking_data>> restore_;
  };

  // An effective output interrupts a pending to_if_alone. Empty or filtered
  // output and invalid events such as vk_none do not interrupt it.
  enum class to_if_alone_cancellation {
    not_required,
    required,
  };

  struct key_down_output final {
    to_if_alone_cancellation cancellation{to_if_alone_cancellation::not_required};
    bool ends_with_tap{false};
  };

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
      return is_modifier() ||
             (key && key->interrupts_key_repeat() && definition.get_repeat());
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
      if (auto key = event.get_if<momentary_switch_event>(); key && key->valid()) {
        return !keeps_key_pressed() && !is_modifier();
      }
      if (event.get_if<mouse_key>() || event.get_type() == event_queue::event::type::sticky_modifier) {
        return false;
      }
      // Actions such as shell commands and variable updates leave the preceding tap complete.
      return std::nullopt;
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
  static void post_snapshot_mandatory_modifiers(const output& output,
                                                event_type type,
                                                const modifier_output_context& context,
                                                const scoped_modifier_snapshot& snapshot) {
    // Balance the replayed modifier state without updating live suppressions.
    for (auto modifier : output.mandatory_modifiers) {
      if (snapshot.get_flags().contains(modifier)) {
        post_modifier(momentary_switch_event(modifier),
                      type,
                      context,
                      output.generated_modifiers.contains(modifier)
                          ? event_queue::press_tracking_data::make_output_only_modifier_adjustment(
                                context.associated_output_id, context.source_devices)
                          : event_queue::press_tracking_data{});
      }
    }
  }

  static void post_live_mandatory_modifier_change(
      modifier_flag modifier,
      event_type type,
      const modifier_output_context& context,
      const output::mandatory_modifier_key_up& change) {
    // Use the origin of the suppression, even when a different input releases it.
    auto source_context = context;
    if (change.regular) {
      // Suppress and restore one regular press. If multiple devices hold the
      // same modifier, the remaining presses keep it active during suppression.
      change.regular->post(type, context);
    }
    for (const auto& adjustment : change.adjustments) {
      source_context.device_id = adjustment.device_id;
      post_modifier(momentary_switch_event(modifier), type, source_context, adjustment.tracking);
    }
    for (const auto& [device, suppression] : change.generated_suppressions) {
      if (type == event_type::key_up ||
          context.queue.is_output_only_modifier_suspended(device, suppression.output_press_id, suppression.suppression_id)) {
        source_context.device_id = device;
        post_modifier(momentary_switch_event(modifier), type, source_context, suppression);
      }
    }
  }

public:
  static void suppress_mandatory_modifiers(match& value, const modifier_output_context& context) {
    auto& output = value.output_;
    std::unordered_set<modifier_flag> modifiers;
    for (auto modifier : output.mandatory_modifiers) {
      // An extra output can run after a mandatory modifier was already released.
      if (!output.suppressed_mandatory_modifiers.contains(modifier) &&
          context.queue.get_output_modifier_flag_manager().is_pressed(modifier)) {
        modifiers.insert(modifier);
      }
    }

    for (auto modifier : modifiers) {
      output::mandatory_modifier_key_up change{
          .input_device_id = context.device_id,
          .regular = make_regular_modifier_suppression(modifier, context),
      };
      if (output.generated_modifiers.contains(modifier)) {
        const event_queue::output_press_origin origin{context.device_id, context.associated_output_id};
        for (const auto& press : context.queue.capture_output_only_modifier_presses({modifier}, origin)) {
          if (press.press_id) {
            if (auto release = press.press_id->lock()) {
              change.generated_suppressions.push_back({
                  .device_id = press.origin.device_id,
                  .event = {
                      .output_press_id = std::move(release),
                      .suppression_id = std::make_shared<const event_queue::modifier_suppression>(press.source_devices),
                  },
              });
            }
          } else {
            change.adjustments.push_back({
                .device_id = press.origin.device_id,
                .tracking = event_queue::press_tracking_data::make_output_only_modifier_adjustment(
                    press.origin.output_press_id, press.source_devices),
            });
          }
        }
      }
      if (change.empty()) {
        continue;
      }
      output.suppressed_mandatory_modifiers.emplace(modifier, change);
      post_live_mandatory_modifier_change(modifier, event_type::key_up, context, change);
    }
  }

  static void restore_mandatory_modifiers(match& value, const modifier_output_context& context) {
    auto& output = value.output_;
    std::unordered_set<modifier_flag> modifiers;
    for (auto modifier : output.mandatory_modifiers) {
      if (output.suppressed_mandatory_modifiers.contains(modifier)) {
        modifiers.insert(modifier);
      }
    }

    for (auto modifier : modifiers) {
      auto change = output.suppressed_mandatory_modifiers.extract(modifier);
      post_live_mandatory_modifier_change(modifier, event_type::key_down, context, change.mapped());
    }
  }

  template <typename Post>
  static key_down_output with_key_down_output_modifiers(match& value,
                                                        const to_event_definitions& definitions,
                                                        const modifier_output_context& context,
                                                        Post&& post_events) {
    suppress_mandatory_modifiers(value, context);
    key_down_output result = std::forward<Post>(post_events)();
    if (restores_mandatory_modifiers_after_key_down(definitions)) {
      restore_mandatory_modifiers(value, context);
    }
    return result;
  }

  // Release the current output while keeping the match available for another output.
  static void close_current_output(match& value,
                                   const event_queue::entry& input,
                                   absolute_time_duration& delay,
                                   event_queue::queue& queue) {
    // With key_up_when: all, the final input can be a physical key_up even
    // though another source was interrupted earlier.
    const bool interrupted = value.has_interrupted_source() ||
                             input.get_interrupted() ||
                             input.get_event().get_type() == event_queue::event::type::device_ungrabbed;
    value.output_.post_key_ups(input.get_event_time_stamp(),
                               delay,
                               queue,
                               interrupted);
    const auto context = modifier_output_context::from_entry(input,
                                                             delay,
                                                             queue);
    restore_mandatory_modifiers(value, context);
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
        generated_modifiers,
        match::key_up_when::any,
        owner.value->get_source_devices());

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
    if (!value ||
        value->has_interrupted_source() ||
        value->from_events_.empty() ||
        value->replacement_ ||
        !value->output_device_id_) {
      return std::nullopt;
    }
    const auto device = *value->output_device_id_;
    return replacement_owner{
        .value = std::move(value),
        .device_id = device,
    };
  }

  void finish_replacement(const manipulators::base& rule,
                          match& owner,
                          const event_queue::entry& input,
                          absolute_time_duration& delay,
                          event_queue::queue& queue) {
    if (auto replacement = std::move(owner.replacement_)) {
      if (owner.has_interrupted_source()) {
        replacement->mark_source_interrupted();
      }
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

  [[nodiscard]] static event_queue::output_press_id find_last_queued_optional_modifier_release(
      const match& value,
      const event_queue::entry& input,
      const event_queue::queue& input_queue,
      const event_queue::queue& output_queue) {
    auto optional_modifiers = value.output_.generated_modifiers;
    std::erase_if(optional_modifiers, [&](auto modifier) {
      return value.output_.mandatory_modifiers.contains(modifier);
    });
    auto releases = output_queue.find_deferred_modifier_releases(input, optional_modifiers);
    if (releases.empty()) {
      return {};
    }

    // Only wait for releases that are already in the input queue. When the
    // last one is processed, the earlier releases have also been handled.
    event_queue::output_press_id last_release;
    for (const auto& pending : input_queue.get_entries()) {
      if (pending.get_validity() == validity::valid && !pending.get_interrupted() &&
          is_deferred_modifier_release(pending) && releases.erase(pending.get_output_press_id())) {
        last_release = pending.get_output_press_id();
        if (releases.empty()) {
          break;
        }
      }
    }
    return last_release;
  }

  using modifier_release_action = std::function<void(const event_queue::entry&, event_queue::queue&)>;

  void defer_until_modifier_release(event_queue::output_press_id release_id,
                                    modifier_release_action action) {
    modifier_release_actions_.emplace_back(std::move(release_id), std::move(action));
  }

  void finish_modifier_release(const event_queue::entry& input, event_queue::queue& output) {
    if (modifier_release_actions_.empty() || !is_deferred_modifier_release(input)) {
      return;
    }
    std::erase_if(modifier_release_actions_, [&](const auto& pending) {
      if (pending.first != input.get_output_press_id()) {
        return false;
      }
      pending.second(input, output);
      return true;
    });
  }

  template <typename Post>
  static void with_extra_output_modifiers(match& value,
                                          const modifier_output_context& context,
                                          extra_output_modifiers modifiers,
                                          Post post_events) {
    const auto post_with_live_modifiers = [&] {
      suppress_mandatory_modifiers(value, context);
      post_events();
      restore_mandatory_modifiers(value, context);
    };

    if (modifiers == extra_output_modifiers::live) {
      post_with_live_modifiers();
      return;
    }
    // to_if_alone uses the original modifiers even if a generated press
    // ended early. Delayed output must not revive a released repeat modifier.
    const auto replay_released_generated_modifiers_on =
        modifiers == extra_output_modifiers::key_down_snapshot_with_live_suppression
            ? std::optional(context.device_id)
            : std::nullopt;
    scoped_modifier_snapshot snapshot(value.output_.key_down_modifiers,
                                      context,
                                      replay_released_generated_modifiers_on);
    if (modifiers == extra_output_modifiers::key_down_snapshot) {
      post_snapshot_mandatory_modifiers(value.output_, event_type::key_up, context, snapshot);
      post_events();
      post_snapshot_mandatory_modifiers(value.output_, event_type::key_down, context, snapshot);
    } else {
      post_with_live_modifiers();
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
    if (!ends_with_tap ||
        inherited.carried.empty() ||
        value.transforms_generated_modifier()) {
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
    // Regular suppressions change modifier state without creating rule input.
    // A generated modifier can be remapped, so its effective transitions still run rules.
    return !input.is_regular_modifier_suppression() && queue.modifier_suppression_changes_press(input);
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

  void collect_active_deferred_modifier_sources(event_queue::output_press_ids& ids) const {
    for (const auto& [order, state] : active_rules_) {
      for (const auto& match : state->matches) {
        for (const auto& source : match->get_from_events()) {
          const auto& id = source.get_output_press_id();
          if (event_queue::is_deferred_modifier_press(id)) {
            ids.insert(id);
          }
        }
      }
    }
  }

  [[nodiscard]] bool has_active_matches(const manipulators::base& rule) const {
    auto it = rules_.find(&rule);
    return it != rules_.end() && !it->second.matches.empty();
  }

  [[nodiscard]] bool has_active_sources_from_device(device_id device) const {
    for (const auto& [order, state] : active_rules_) {
      for (const auto& value : state->matches) {
        if (std::ranges::any_of(value->get_from_events(), [&](const auto& source) {
              return source.has_source_device(device);
            })) {
          return true;
        }
      }
    }
    return false;
  }

  std::shared_ptr<match> release_source(const manipulators::base& rule, const event_queue::entry& input) {
    const manipulators::from_event source(input);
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
    if (input.get_interrupted()) {
      value->mark_source_interrupted();
    }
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
        if (input.get_event().preserves_held_output() ||
            has_output_held_by_another_device(device)) {
          return event::released_device_output::preserve;
        }
        queue.erase_all_active_modifier_flags_except_lock_and_sticky(device);
        queue.erase_all_active_pointing_buttons_except_lock(device);
        break;

      case event::type::device_ungrabbed:
        queue.erase_all_active_modifier_flags(device);
        queue.erase_all_active_pointing_buttons(device);
        handle_device_ungrabbed(input, queue);
        break;

      case event::type::cgeventtap_fallback_secure_input_started:
        for (const auto& [order, state] : active_rules_) {
          for (const auto& value : state->matches) {
            value->interrupt_active_sources_from_device(device);
          }
        }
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
                                   return suppression.second.input_device_id == device;
                                 });
    };
    for (const auto& [order, state] : active_rules_) {
      for (const auto& value : state->matches) {
        const auto replacement = value->replacement_.get();
        if ((has_pending_output(*value) ||
             (replacement && has_pending_output(*replacement))) &&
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

  void handle_device_ungrabbed(const event_queue::entry& input, event_queue::queue& queue) {
    absolute_time_duration delay(0);
    const auto context = modifier_output_context::from_entry(input, delay, queue);
    const auto device = context.device_id;
    auto end_output = [&](match& value, bool source_output_ended) {
      auto& output = value.output_;
      auto& suppressions = output.suppressed_mandatory_modifiers;
      for (auto it = suppressions.begin(); it != suppressions.end();) {
        it->second.handle_device_ungrabbed(context);
        if (it->second.empty()) {
          it = suppressions.erase(it);
        } else {
          ++it;
        }
      }

      const auto owner = value.get_output_device_id();
      if (!owner || (!source_output_ended && *owner != device)) {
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
                      // An upstream chord can retain its output after one source
                      // ends. Mark the match interrupted but let its actual
                      // key_up finish the remaining output in normal order.
                      value->interrupt_active_sources_from_device(device);
                      const bool source_ended = value->erase_from_events_by_device_id(device);
                      const bool source_output_ended = source_ended && value->releases_output_when_source_ends();
                      end_output(*value, source_output_ended);
                      if (auto replacement = value->replacement_.get()) {
                        // The remaining inputs of the owner govern the replacement's lifetime.
                        end_output(*replacement, source_output_ended);
                        if (!replacement->get_output_device_id()) {
                          value->replacement_.reset();
                        }
                      }
                      return value->get_from_events().empty();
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
        !(input.get_event_type() == event_type::key_down &&
          (tap_button ||
           event.get_if<momentary_switch_event>())) &&
        !(motion &&
          (motion->get_vertical_wheel() != 0 ||
           motion->get_horizontal_wheel() != 0))) {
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
          !key ||
          (!key->interrupts_key_repeat() && !key->pointing_button())) {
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
    const auto& id = key_up.event.press_tracking.get_output_press_id();
    if (filter.protected_release_ids.contains(id)) {
      return false;
    }
    const auto same_output = [&] {
      return is_replacement_trigger || belongs_to_same_output(input, key_up);
    };
    const auto selected = [&] {
      return filter.release_ids.contains(id);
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
    const auto pending_origin = event_queue::associated_output_press(key_up.event.press_tracking.get_output_press_id());
    const auto input_origin = input.get_associated_output_press_id();
    for (auto current = input_origin.get(); current; current = event_queue::previous_associated_output(*current).get()) {
      if (current == pending_origin.get()) {
        return true;
      }
    }
    return false;
  }

public:
  // Coordinates output with the deferred releases needed before or after it.
  // Delayed actions can retain the session and reuse its stage routing.
  class session final {
  public:
    using callbacks = pipeline_output_router::callbacks;
    using stage = pipeline_output_router::stage;

    explicit session(std::vector<stage> stages)
        : router_(std::move(stages)) {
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
      router_.post_deferred_modifier_key_up_events(front_input_event, output_event_queue, filter);

      return std::forward<F>(post_events)(output_event_queue);
    }

    void cancel_to_if_alone(const event_queue::entry& input) const {
      router_.cancel_to_if_alone(input);
    }

    template <typename ResolveDefinitions, typename Post>
    key_down_output post_key_down(const match& value,
                                  const event_queue::entry& input,
                                  event_queue::queue& queue,
                                  const absolute_time_duration& delay,
                                  ResolveDefinitions resolve_definitions,
                                  Post post_events) const {
      const auto inherited = inherit_modifiers(value.output_, input, queue);
      if (starts_new_output(value, resolve_definitions)) {
        router_.post_deferred_modifier_key_up_events(input, queue, inherited.before_output);
      }
      key_down_output result = post_events();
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
        router_.post_deferred_modifier_key_up_events(
            after_output,
            queue,
            {
                .scope = deferred_modifier_key_up_event_scope::selected_releases,
                .release_ids = std::move(release_ids),
            });
      }
    }

    pipeline_output_router router_;
  };

private:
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

  static void post_timed_output(event_queue::entry::parameters parameters,
                                const event_queue::event_time_stamp& time_stamp,
                                absolute_time_duration& delay,
                                event_queue::queue& queue) {
    parameters.event_time_stamp = time_stamp;
    parameters.event_time_stamp.set_time_stamp(time_stamp.get_time_stamp() + delay++);
    queue.emplace_back_entry(std::move(parameters));
  }

  static void post_output_event(const event_queue::event& event,
                                const to_event_definition& definition,
                                const std::vector<momentary_switch_event>& modifiers,
                                modifier_output_context context,
                                bool output_only_modifier,
                                const accompanying_modifier_policy& modifier_policy,
                                std::optional<release_timing> key_release,
                                output* deferred_output) {
    const auto press = make_key_output_press(event,
                                             context.associated_output_id,
                                             {.output_only_modifier = output_only_modifier,
                                              .defers_modifier_release = key_release.has_value()},
                                             context.source_devices,
                                             context.source_press_id,
                                             context.source_press_device_id);
    context.associated_output_id = press.get_associated_output_press_id();
    auto modifier_releases = press_accompanying_modifiers(modifiers, context, modifier_policy);
    auto key_event = make_key_output_event_parameters(event, press, is_lazy(configured_modifier_report(definition)), context);
    if (const auto* key = event.get_if<momentary_switch_event>(); key && !key->valid()) {
      key_event.sync_hid_modifiers = std::ranges::any_of(modifiers, &momentary_switch_event::modifier_flag);
    }
    post_timed_output(key_event, context.time_stamp, context.delay, context.queue);

    key_event.event_type = event_type::key_up;
    key_event.sync_hid_modifiers = false;
    if (key_release) {
      deferred_output->pending_key_ups_.push_back({.event = std::move(key_event), .timing = *key_release});
    } else {
      context.delay += pqrs::osx::chrono::make_absolute_time_duration(definition.get_hold_down_milliseconds());
      post_timed_output(std::move(key_event), context.time_stamp, context.delay, context.queue);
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

  [[nodiscard]] static bool is_deferred_modifier_release(const event_queue::entry& input) {
    return event_queue::is_deferred_modifier_press(input.get_output_press_id()) &&
           !input.get_modifier_suppression() &&
           !input.get_event().get_caps_lock_matching_modifier().value_or(input.get_event_type() != event_type::key_up);
  }

  std::vector<std::pair<event_queue::output_press_id, modifier_release_action>> modifier_release_actions_;
  std::size_t next_rule_order_{0};
  std::unordered_map<const manipulators::base*, rule_state> rules_;
  // Only rules with live matches participate in ordered walks. Rehashing rules_
  // preserves pointers to its elements.
  std::map<std::size_t, rule_state*> active_rules_;
};

} // namespace krbn::manipulator
