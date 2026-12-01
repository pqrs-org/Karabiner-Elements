#pragma once

#include "../../types.hpp"
#include "../base.hpp"
#include "core_configuration/core_configuration.hpp"
#include "event_sender.hpp"
#include "from_event_definition.hpp"
#include "krbn_notification_center.hpp"
#include "to_delayed_action.hpp"
#include "to_if_held_down.hpp"
#include "to_if_other_key_pressed.hpp"
#include <nlohmann/json.hpp>
#include <pqrs/dispatcher.hpp>
#include <unordered_set>
#include <vector>

namespace krbn::manipulator::manipulators::basic {
class basic final : public base, public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  basic(const nlohmann::json& json,
        pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters)
      : parameters_(parameters) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          pqrs::json::requires_object(json, "json");

          for (const auto& [key, value] : json.items()) {
            if (key == "from") {
              try {
                from_ = value.get<from_event_definition>();
              } catch (const pqrs::json::unmarshal_error& e) {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
              }

            } else if (key == "to") {
              if (value.is_object()) {
                try {
                  to_.push_back(std::make_shared<to_event_definition>(value));
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
                }

              } else if (value.is_array()) {
                try {
                  for (const auto& j : value) {
                    to_.push_back(std::make_shared<to_event_definition>(j));
                  }
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key, e.what()));
                }

              } else {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be object or array, but is `{1}`", key, pqrs::json::dump_for_error_message(value)));
              }

            } else if (key == "to_after_key_up") {
              if (value.is_object()) {
                try {
                  to_after_key_up_.push_back(std::make_shared<to_event_definition>(value));
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
                }

              } else if (value.is_array()) {
                try {
                  for (const auto& j : value) {
                    to_after_key_up_.push_back(std::make_shared<to_event_definition>(j));
                  }
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key, e.what()));
                }

              } else {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be object or array, but is `{1}`", key, pqrs::json::dump_for_error_message(value)));
              }

            } else if (key == "to_if_alone") {
              if (value.is_object()) {
                try {
                  to_if_alone_.push_back(std::make_shared<to_event_definition>(value));
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
                }

              } else if (value.is_array()) {
                try {
                  for (const auto& j : value) {
                    to_if_alone_.push_back(std::make_shared<to_event_definition>(j));
                  }
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key, e.what()));
                }

              } else {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be object or array, but is `{1}`", key, pqrs::json::dump_for_error_message(value)));
              }

            } else if (key == "to_if_held_down") {
              try {
                to_if_held_down_ = std::make_shared<to_if_held_down>(value);
              } catch (const pqrs::json::unmarshal_error& e) {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
              }

            } else if (key == "to_if_other_key_pressed") {
              try {
                to_if_other_key_pressed_ = std::make_shared<to_if_other_key_pressed>(value);
              } catch (const pqrs::json::unmarshal_error& e) {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
              }

            } else if (key == "to_delayed_action") {
              try {
                to_delayed_action_ = std::make_shared<to_delayed_action>(value);
              } catch (const pqrs::json::unmarshal_error& e) {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
              }

            } else if (key == "description" ||
                       key == "conditions" ||
                       key == "parameters" ||
                       key == "type") {
              // Do nothing

            } else {
              throw pqrs::json::unmarshal_error(fmt::format("unknown key `{0}` in `{1}`", key, pqrs::json::dump_for_error_message(json)));
            }
          }
        });
  }

  // For simple_modifications
  basic(const from_event_definition& from,
        const to_event_definitions& to)
      : parameters_(std::make_shared<core_configuration::details::complex_modifications_parameters>()),
        from_(from),
        to_(to) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~basic() override {
    detach_from_dispatcher();
  }

  manipulate_result manipulate(event_queue::entry& front_input_event,
                               const event_queue::queue& input_event_queue,
                               std::shared_ptr<event_queue::queue> output_event_queue,
                               absolute_time_point now,
                               pipeline_output_state& output_state,
                               std::shared_ptr<const pipeline_output_state::session> output_session = nullptr) override {
    if (!output_event_queue) {
      return manipulate_result::passed;
    }

    if (to_if_held_down_) {
      to_if_held_down_->cancel_on_key_down(front_input_event.get_event_type());
    }
    if (to_delayed_action_) {
      to_delayed_action_->cancel(front_input_event);
    }

    if (front_input_event.get_validity() == validity::invalid) {
      return manipulate_result::passed;
    }

    switch (front_input_event.get_event_type()) {
      case event_type::key_down:
        return manipulate_key_down(front_input_event, input_event_queue, output_event_queue, now, output_state, output_session);
      case event_type::key_up:
        return manipulate_key_up(front_input_event, input_event_queue, *output_event_queue, output_state, output_session);
      case event_type::single:
        return manipulate_result::passed;
    }
    return manipulate_result::passed;
  }

  bool needs_virtual_hid_pointing() const override {
    return any_output_definition_matches([](const auto& definition) {
      return definition.needs_virtual_hid_pointing();
    });
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const override {
    return any_output_definition_matches([](const auto& definition) {
      return definition.uses_caps_lock_led_override();
    });
  }

  void handle_device_keys_and_pointing_buttons_are_released_event(const event_queue::entry& front_input_event,
                                                                  event_queue::queue& output_event_queue) override {
  }

  void handle_cgeventtap_fallback_secure_input_started_event(const event_queue::entry& front_input_event,
                                                             event_queue::queue&) override {
    cancel_pending_actions_for_device(front_input_event.get_device_id());
  }

  void stop_action_timers_for_device(device_id device) override {
    if (to_if_held_down_) {
      to_if_held_down_->cancel_for_device(device);
    }
    if (to_delayed_action_) {
      to_delayed_action_->stop_timer_for_device(device);
    }
  }

  void handle_device_ungrabbed_event(device_id device_id,
                                     const event_queue::queue& output_event_queue,
                                     absolute_time_point time_stamp) override {
    cancel_pending_actions_for_device(device_id);
  }

  void handle_pointing_device_event_from_event_tap(const event_queue::entry& front_input_event,
                                                   event_queue::queue& output_event_queue) override {
  }

  [[nodiscard]] const from_event_definition& get_from() const {
    return from_;
  }

  [[nodiscard]] const to_event_definitions& get_to() const {
    return to_;
  }

  [[nodiscard]] const to_event_definitions& get_to_after_key_up() const {
    return to_after_key_up_;
  }

  [[nodiscard]] const to_event_definitions& get_to_if_alone() const {
    return to_if_alone_;
  }

  [[nodiscard]] std::shared_ptr<to_if_held_down> get_to_if_held_down() const {
    return to_if_held_down_;
  }

  [[nodiscard]] std::shared_ptr<to_if_other_key_pressed> get_to_if_other_key_pressed() const {
    return to_if_other_key_pressed_;
  }

  [[nodiscard]] std::shared_ptr<to_delayed_action> get_to_delayed_action() const {
    return to_delayed_action_;
  }

private:
  manipulate_result manipulate_key_down(
      event_queue::entry& input,
      const event_queue::queue& input_queue,
      const std::shared_ptr<event_queue::queue>& output,
      absolute_time_point now,
      pipeline_output_state& output_state,
      const std::shared_ptr<const pipeline_output_state::session>& session) {
    if (validity_ == validity::invalid) {
      return manipulate_result::passed;
    }
    const bool matches_from = from_event_definition::test_event(input.get_event(), from_);
    const auto replacement_owner = to_if_other_key_pressed_
                                       ? output_state.find_replacement_owner(*this)
                                       : std::nullopt;
    if (!matches_from && !replacement_owner) {
      return manipulate_result::passed;
    }

    auto modifier_flags = output->make_input_modifier_flags(input);
    auto modifier_snapshot =
        matches_from && (!to_if_alone_.empty() || to_delayed_action_)
            ? pipeline_output_state::capture_modifier_snapshot(*output, modifier_flags.for_matching, &input)
            : pipeline_output_state::modifier_snapshot{};

    if (replacement_owner) {
      const auto cancellation = to_if_other_key_pressed_->handle_other_key_pressed(*replacement_owner, input, modifier_flags, *output, session);
      if (cancellation == pipeline_output_state::to_if_alone_cancellation::required && session) {
        session->cancel_to_if_alone(input);
      }
    }

    if (!matches_from) {
      return manipulate_result::passed;
    }

    auto mandatory_modifiers = from_.get_from_modifiers_definition().test_modifiers(modifier_flags.for_matching);
    if (!mandatory_modifiers) {
      return manipulate_result::passed;
    }
    if (!from_.test_integer_value(input.get_event_integer_value())) {
      return manipulate_result::passed;
    }
    const auto condition_context = conditions::make_device_and_state_condition_context(input);
    if (!condition_manager_.is_fulfilled(condition_context, output->get_manipulator_environment())) {
      return manipulate_result::passed;
    }

    auto result = find_input_match(input, input_queue, *output, output_state, now);
    switch (result.status) {
      case input_match_status::unmatched:
        return manipulate_result::passed;
      case input_match_status::waiting:
        post_stop_keyboard_repeat(input, *output, session);
        return manipulate_result::needs_wait_until_time_stamp;
      case input_match_status::matched:
        break;
    }

    auto match = std::make_shared<pipeline_output_state::match>(
        result.from_events,
        *mandatory_modifiers,
        input.get_event_time_stamp().get_time_stamp(),
        input.get_device_id(),
        std::move(modifier_snapshot),
        std::move(modifier_flags.output_only_for_manipulation),
        from_.get_simultaneous_options()->get_key_up_when());
    output_state.add_match(*this, match);
    input.set_validity(validity::invalid);

    absolute_time_duration delay(0);
    const auto cancellation = event_sender::post_key_down_output(
        to_, condition_context, *match, session, input, input.get_device_id(), delay, *output);
    if (to_if_held_down_) {
      to_if_held_down_->setup(input, match, output, session,
                              std::chrono::milliseconds(parameters_->get_basic_to_if_held_down_threshold_milliseconds()));
    }
    if (to_if_other_key_pressed_) {
      output_state.set_replacement_owner(*this, match);
    }
    if (to_delayed_action_) {
      to_delayed_action_->setup(input, match, output, session,
                                std::chrono::milliseconds(parameters_->get_basic_to_delayed_action_delay_milliseconds()));
    }
    output->advance_time_stamp_delay(delay, event_queue::queue::output_time_stamp_position::last_output);

    return cancellation == pipeline_output_state::to_if_alone_cancellation::required
               ? manipulate_result::manipulated
               : manipulate_result::manipulated_without_cancelling_to_if_alone;
  }

  manipulate_result manipulate_key_up(
      event_queue::entry& input,
      const event_queue::queue& input_queue,
      event_queue::queue& output,
      pipeline_output_state& output_state,
      const std::shared_ptr<const pipeline_output_state::session>& session) {
    if (!from_event_definition::test_event(input.get_event(), from_)) {
      return manipulate_result::passed;
    }
    auto match = output_state.release_source(*this, input);
    if (!match) {
      return manipulate_result::passed;
    }
    const auto condition_context = conditions::make_device_and_state_condition_context(input);
    input.set_validity(validity::invalid);

    absolute_time_duration delay(0);
    post_key_up_output(input, input_queue, condition_context, match, session, delay, output, output_state);
    if (to_if_held_down_ &&
        (match->releases_output_when_source_ends() || match->has_interrupted_source())) {
      to_if_held_down_->cancel_for_match(*match);
    }
    if (to_if_other_key_pressed_ && match->releases_output_when_source_ends()) {
      output_state.finish_replacement(*this, *match, input, delay, output);
    }
    output.advance_time_stamp_delay(delay, event_queue::queue::output_time_stamp_position::last_output);
    return manipulate_result::manipulated;
  }

  enum class input_match_status {
    unmatched,
    waiting,
    matched,
  };

  struct input_match_result final {
    input_match_status status{input_match_status::unmatched};
    std::vector<manipulators::from_event> from_events;
  };

  [[nodiscard]] input_match_result find_input_match(event_queue::entry& input,
                                                    const event_queue::queue& input_queue,
                                                    const event_queue::queue& output_queue,
                                                    const pipeline_output_state& output_state,
                                                    absolute_time_point now) const {
    const auto& definitions = from_.get_event_definitions();
    // The caller already checked that the front key_down matches the rule.
    // Both {"from": {"key_code": "a"}} and {"from": {"any": "key_code"}}
    // match one press at a time, so return that press directly.
    // A multi-key rule such as the following scans the queue for the other keys.
    // {"from": {"simultaneous": [{"key_code": "a"}, {"key_code": "b"}]}}
    if (definitions.size() == 1) {
      return {
          .status = input_match_status::matched,
          .from_events = {manipulators::from_event(input)},
      };
    }

    const auto& options = *from_.get_simultaneous_options();
    const auto threshold = pqrs::osx::chrono::make_absolute_time_duration(
        std::chrono::milliseconds(parameters_->get_basic_simultaneous_threshold_milliseconds()));
    auto& time_stamp = input.get_event_time_stamp();
    const auto end_time_stamp = time_stamp.get_time_stamp() + threshold;

    std::vector<manipulators::from_event> from_events;
    std::vector<event_queue::event> ordered_key_up_events;
    bool wait_interrupted = false;
    const auto interrupts_wait = [&](const event_queue::entry& entry) {
      if (entry.get_validity() == validity::invalid) {
        return false;
      }
      const auto type = entry.get_event().get_type();
      if (entry.get_event().secure_input_has_pending_input()) {
        // Even an unrelated match can block CGEventTap cleanup.
        return true;
      }
      if (type == event_queue::event::type::device_ungrabbed ||
          type == event_queue::event::type::cgeventtap_fallback_secure_input_started) {
        return std::ranges::any_of(from_events, [&](const auto& source) {
          return source.has_source_device(entry.get_device_id());
        });
      }
      return entry.get_interrupted() && std::ranges::contains(from_events, manipulators::from_event(entry));
    };

    auto modifier_preview = output_queue.preview_generated_modifiers();
    const auto& entries = input_queue.get_entries();
    auto next = entries.begin();
    for (; next != entries.end(); ++next) {
      const auto& entry = *next;
      if (entry.get_validity() == validity::invalid) {
        continue;
      }
      if (end_time_stamp < entry.get_event_time_stamp().get_time_stamp()) {
        break;
      }
      if (interrupts_wait(entry)) {
        // Once a device stops delivering input, its presses cannot complete a pending match.
        wait_interrupted = true;
        break;
      }
      // A previous simultaneous match can own a key_down that has not reached
      // the front of the queue yet.
      if (&entry != &input && output_state.already_manipulated(entry)) {
        continue;
      }
      // The manager already checked the front entry. Replay it so the
      // following entries see this stage's modifier state in queue order.
      if (!modifier_preview.replay(entry) && &entry != &input) {
        continue;
      }

      const auto& event = entry.get_event();
      switch (entry.get_event_type()) {
        case event_type::key_down:
          if (from_event_definition::test_event(event, from_)) {
            // Keep the first press when several devices provide the same key.
            if (!std::ranges::contains(from_events, event, &manipulators::from_event::get_event)) {
              from_events.emplace_back(entry);
            }
          } else if (!options.get_detect_key_down_uninterruptedly() && !all_from_events_found(from_events)) {
            return {};
          }
          break;

        case event_type::key_up:
          if (std::ranges::contains(from_events, manipulators::from_event(entry))) {
            if (!all_from_events_found(from_events)) {
              return {};
            }
            if (!std::ranges::contains(ordered_key_up_events, event)) {
              ordered_key_up_events.push_back(event);
            }
          }
          break;

        case event_type::single:
          break;
      }
    }

    const auto key_up_order = options.get_key_up_order();
    if (from_events.empty() ||
        !from_event_definition::test_key_order(from_events, options.get_key_down_order(), definitions,
                                               &manipulators::from_event::get_event) ||
        !from_event_definition::test_key_order(ordered_key_up_events, key_up_order, definitions)) {
      return {};
    }

    const bool found = all_from_events_found(from_events);
    const bool needs_wait_key_up = key_up_order != simultaneous_options::key_order::insensitive &&
                                   ordered_key_up_events.size() + 1 < definitions.size();
    if (!found || needs_wait_key_up) {
      time_stamp.set_input_delay_duration(std::max(time_stamp.get_input_delay_duration(), threshold));
      if (!wait_interrupted && now < time_stamp.make_time_stamp_with_input_delay()) {
        // An upstream delay can keep the input waiting past this rule's
        // threshold. Let the boundary and its releases through in that case too.
        if (std::ranges::any_of(next, entries.end(), interrupts_wait)) {
          return {};
        }
        return {.status = input_match_status::waiting};
      }
      if (wait_interrupted || !found) {
        return {};
      }
    }

    return {.status = input_match_status::matched, .from_events = std::move(from_events)};
  }

  static void post_stop_keyboard_repeat(const event_queue::entry& input,
                                        event_queue::queue& output,
                                        const std::shared_ptr<const pipeline_output_state::session>& session) {
    // The input queue can hold back a preceding key's release while waiting.
    const auto post = [&](event_queue::queue& queue) {
      queue.emplace_back_entry({
          .device_id = input.get_device_id(),
          .event_time_stamp = input.get_event_time_stamp(),
          .event = event_queue::event::make_stop_keyboard_repeat_event(),
          .event_type = event_type::single,
          .state = event_queue::state::virtual_event,
          .lazy = true,
      });
    };

    if (session) {
      session->post(input, output, post);
    } else {
      post(output);
    }
  }

  void post_key_up_output(const event_queue::entry& input,
                          const event_queue::queue& input_queue,
                          const conditions::condition_context& condition_context,
                          const std::shared_ptr<pipeline_output_state::match>& match,
                          const std::shared_ptr<const pipeline_output_state::session>& session,
                          absolute_time_duration& delay,
                          event_queue::queue& output,
                          pipeline_output_state& output_state) const {
    if (!match->releases_output_when_source_ends()) {
      return;
    }

    const auto finished = pipeline_output_state::finish_source_output(*match, input, delay, output);
    if (match->has_interrupted_source()) {
      return;
    }
    if (finished && !to_if_alone_.empty() && match->is_alone()) {
      const auto duration = pqrs::osx::chrono::make_milliseconds(
          input.get_event_time_stamp().get_time_stamp() - match->get_key_down_time_stamp());
      if (duration < std::chrono::milliseconds(parameters_->get_basic_to_if_alone_timeout_milliseconds())) {
        event_sender::post_extra_output(to_if_alone_, condition_context, *match, session, input, delay, output,
                                        pipeline_output_state::extra_output_modifiers::key_down_snapshot_with_live_suppression);
      }
    }

    const auto after = finished ? to_after_key_up_ : to_event_definitions{};
    const auto simultaneous_after = match->get_from_events().empty() ? from_.get_simultaneous_options()->get_to_after_key_up() : to_event_definitions{};
    if (after.empty() && simultaneous_after.empty()) {
      return;
    }

    const auto post_after = [match, session, condition_context, after, simultaneous_after](
                                const event_queue::entry& source, absolute_time_duration& delay, event_queue::queue& queue) {
      for (const auto* definitions : {&after, &simultaneous_after}) {
        if (!definitions->empty()) {
          event_sender::post_extra_output(*definitions, condition_context, *match, session, source, delay, queue);
        }
      }
    };
    if (auto release = pipeline_output_state::find_last_queued_optional_modifier_release(*match, input, input_queue, output)) {
      output_state.defer_until_modifier_release(
          std::move(release),
          [input, post_after](const event_queue::entry& modifier_release, event_queue::queue& queue) {
            auto source = input;
            source.get_event_time_stamp().set_time_stamp(modifier_release.get_event_time_stamp().get_time_stamp());
            absolute_time_duration delay(0);
            post_after(source, delay, queue);
            queue.advance_time_stamp_delay(delay, event_queue::queue::output_time_stamp_position::last_output);
          });
      return;
    }
    post_after(input, delay, output);
  }

  void cancel_pending_actions_for_device(device_id device_id) {
    if (to_if_held_down_) {
      to_if_held_down_->cancel_for_device(device_id);
    }
    if (to_delayed_action_) {
      to_delayed_action_->cancel_for_device(device_id);
    }
  }

  template <typename Predicate>
  [[nodiscard]] bool any_output_definition_matches(const Predicate& predicate) const {
    if (manipulator::any_event_definition_matches(predicate,
                                                  to_,
                                                  to_after_key_up_,
                                                  to_if_alone_,
                                                  from_.get_simultaneous_options()->get_to_after_key_up())) {
      return true;
    }

    if (to_if_held_down_ && predicate(*to_if_held_down_)) {
      return true;
    }

    if (to_if_other_key_pressed_ && predicate(*to_if_other_key_pressed_)) {
      return true;
    }

    if (to_delayed_action_ && predicate(*to_delayed_action_)) {
      return true;
    }

    return false;
  }

  [[nodiscard]] bool all_from_events_found(const std::vector<manipulators::from_event>& from_events) const {
    for (const auto& d : from_.get_event_definitions()) {
      if (std::ranges::none_of(from_events,
                               [&](auto& e) {
                                 return from_event_definition::test_event(e.get_event(), d);
                               })) {
        return false;
      }
    }

    return true;
  }

  pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters_;

  from_event_definition from_;
  to_event_definitions to_;
  to_event_definitions to_after_key_up_;
  to_event_definitions to_if_alone_;
  std::shared_ptr<to_if_held_down> to_if_held_down_;
  std::shared_ptr<to_if_other_key_pressed> to_if_other_key_pressed_;
  std::shared_ptr<to_delayed_action> to_delayed_action_;
};
} // namespace krbn::manipulator::manipulators::basic
