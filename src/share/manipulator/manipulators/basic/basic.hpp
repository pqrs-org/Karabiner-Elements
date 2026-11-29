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
    if (output_event_queue) {
      if (to_if_held_down_) {
        to_if_held_down_->cancel(front_input_event);
      }

      if (to_delayed_action_) {
        to_delayed_action_->cancel(front_input_event);
      }

      // ----------------------------------------

      if (front_input_event.get_validity() == validity::invalid) {
        return manipulate_result::passed;
      }

      // ----------------------------------------

      const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(front_input_event);
      const bool key_down = front_input_event.get_event_type() == event_type::key_down;
      auto modifier_flags = key_down ? output_event_queue->make_input_modifier_flags(front_input_event)
                                     : event_queue::modifier_state_manager::input_modifier_flags{};

      auto modifier_snapshot =
          key_down && (!to_if_alone_.empty() || to_delayed_action_)
              ? pipeline_output_state::capture_modifier_snapshot(*output_event_queue, modifier_flags.for_matching, &front_input_event)
              : pipeline_output_state::modifier_snapshot{};

      if (key_down && to_if_other_key_pressed_) {
        auto cancellation = to_if_other_key_pressed_->handle_other_key_pressed(output_state.get_replacement_owner(*this),
                                                                               front_input_event,
                                                                               modifier_flags,
                                                                               *output_event_queue,
                                                                               output_session);
        if (cancellation == event_sender::to_if_alone_cancellation::required &&
            output_session) {
          output_session->cancel_to_if_alone(front_input_event);
        }
      }

      // ----------------------------------------

      bool is_target = from_event_definition::test_event(front_input_event.get_event(), from_);

      if (is_target) {
        std::shared_ptr<pipeline_output_state::match> current_manipulated_original_event;

        manipulators::from_event from_event(front_input_event);

        switch (front_input_event.get_event_type()) {
          case event_type::key_down: {
            // ----------------------------------------
            // Check whether event is target.

            if (validity_ == validity::invalid) {
              is_target = false;
            }

            if (is_target) {
              std::shared_ptr<std::unordered_set<modifier_flag>> from_mandatory_modifiers;

              // Check mandatory_modifiers and conditions

              if (is_target) {
                if (auto modifiers = from_.get_from_modifiers_definition().test_modifiers(modifier_flags.for_matching)) {
                  from_mandatory_modifiers = modifiers;
                } else {
                  is_target = false;
                }
              }

              // Check integer_value

              if (is_target) {
                if (auto iev = from_.get_event_integer_value()) {
                  if (iev != front_input_event.get_event_integer_value()) {
                    is_target = false;
                  }
                }
              }

              if (is_target) {
                if (!condition_manager_.is_fulfilled(condition_context,
                                                     output_event_queue->get_manipulator_environment())) {
                  is_target = false;
                }
              }

              // Check all from_events_ are pressed

              std::vector<manipulators::from_event> from_events;

              {
                std::vector<event_queue::event> ordered_key_down_events;
                std::vector<event_queue::event> ordered_key_up_events;
                std::chrono::milliseconds simultaneous_threshold_milliseconds(parameters_->get_basic_simultaneous_threshold_milliseconds());
                auto end_time_stamp = front_input_event.get_event_time_stamp().get_time_stamp() +
                                      pqrs::osx::chrono::make_absolute_time_duration(simultaneous_threshold_milliseconds);
                bool input_ended = false;

                for (const auto& entry : input_event_queue.get_entries()) {
                  if (!is_target) {
                    break;
                  }

                  if (entry.get_validity() == validity::invalid) {
                    continue;
                  }

                  if (end_time_stamp < entry.get_event_time_stamp().get_time_stamp()) {
                    break;
                  }

                  if (entry.get_event().get_type() == event_queue::event::type::cgeventtap_fallback_secure_input_started &&
                      std::ranges::any_of(from_events,
                                          [&](const auto& source) {
                                            return source.get_device_id() == entry.get_device_id();
                                          })) {
                    // A CGEventTap press cannot take part in a simultaneous match across Secure Event Input.
                    input_ended = true;
                    break;
                  }

                  manipulators::from_event fe(entry);

                  switch (entry.get_event_type()) {
                    case event_type::key_down:
                      if (from_event_definition::test_event(entry.get_event(), from_)) {
                        // Insert the first event if the same events are arrived from different device.

                        if (std::none_of(std::begin(from_events),
                                         std::end(from_events),
                                         [&](auto& e) {
                                           return fe.get_event() == e.get_event();
                                         })) {
                          from_events.push_back(fe);
                          ordered_key_down_events.push_back(entry.get_event());
                        }

                      } else {
                        // Do not manipulate if another event arrived.

                        if (!from_.get_simultaneous_options()->get_detect_key_down_uninterruptedly()) {
                          if (!all_from_events_found(from_events)) {
                            is_target = false;
                          }
                        }
                      }

                      break;

                    case event_type::key_up:
                      // Do not manipulate if pressed key is released before all from events are pressed.

                      if (std::ranges::contains(from_events, fe)) {
                        if (!all_from_events_found(from_events)) {
                          is_target = false;
                        }

                        if (is_target) {
                          if (std::none_of(std::begin(ordered_key_up_events),
                                           std::end(ordered_key_up_events),
                                           [&](auto& e) {
                                             return e == entry.get_event();
                                           })) {
                            ordered_key_up_events.push_back(entry.get_event());
                          }
                        }
                      }

                      break;

                    case event_type::single:
                      // Do nothing
                      break;
                  }
                }

                // from_events will be empty if all input events's time_stamp > end_time_stamp.

                if (is_target) {
                  if (from_events.empty()) {
                    is_target = false;
                  }
                }

                // Test key_order

                if (is_target) {
                  if (!from_event_definition::test_key_order(ordered_key_down_events,
                                                             from_.get_simultaneous_options()->get_key_down_order(),
                                                             from_.get_event_definitions())) {
                    is_target = false;
                  }
                }

                bool needs_wait_key_up = false;

                if (is_target) {
                  switch (from_.get_simultaneous_options()->get_key_up_order()) {
                    case simultaneous_options::key_order::insensitive:
                      // Do nothing
                      break;

                    case simultaneous_options::key_order::strict:
                    case simultaneous_options::key_order::strict_inverse:
                      if (!from_event_definition::test_key_order(ordered_key_up_events,
                                                                 from_.get_simultaneous_options()->get_key_up_order(),
                                                                 from_.get_event_definitions())) {
                        is_target = false;
                      } else {
                        if (ordered_key_up_events.size() < from_.get_event_definitions().size() - 1) {
                          needs_wait_key_up = true;
                        }
                      }
                      break;
                  }
                }

                // Wait if the front_input_event is `simultaneous` target and `simultaneous` is not canceled.
                // Update input_delay_duration

                if (is_target) {
                  auto found = all_from_events_found(from_events);
                  if (needs_wait_key_up || !found) {
                    auto d = std::max(front_input_event.get_event_time_stamp().get_input_delay_duration(),
                                      pqrs::osx::chrono::make_absolute_time_duration(simultaneous_threshold_milliseconds));
                    front_input_event.get_event_time_stamp().set_input_delay_duration(d);

                    if (!input_ended && now < front_input_event.get_event_time_stamp().make_time_stamp_with_input_delay()) {

                      // We need to stop keyboard repeat when needs_wait_until_time_stamp.
                      //
                      // Example:
                      //   With "Change s+j to down_arrow".
                      //
                      //     (1) o key_down
                      //     (2) s key_down
                      //     (3) o key_up
                      //
                      //  The (2) returns needs_wait_until_time_stamp and stop until simultaneous_threshold_milliseconds.
                      //  If simultaneous_threshold_milliseconds is greater than keyboard repeat delay,
                      //  the o key is repeated even if the s key is pressed.
                      //  To avoid this issue, we post stop_keyboard_repeat here.

                      auto post_event = [&](event_queue::queue& queue) {
                        queue.emplace_back_entry({
                            .device_id = front_input_event.get_device_id(),
                            .event_time_stamp = front_input_event.get_event_time_stamp(),
                            .event = event_queue::event::make_stop_keyboard_repeat_event(),
                            .event_type = event_type::single,
                            .state = event_queue::state::virtual_event,
                            .lazy = true,
                        });
                      };

                      if (output_session) {
                        output_session->post(front_input_event,
                                             *output_event_queue,
                                             post_event);
                      } else {
                        post_event(*output_event_queue);
                      }

                      return manipulate_result::needs_wait_until_time_stamp;

                    } else {
                      if (input_ended || !found) {
                        is_target = false;
                      }
                    }
                  }
                }
              }

              // ----------------------------------------

              if (is_target) {
                // Add manipulated_original_event if not manipulated.

                if (!current_manipulated_original_event && from_mandatory_modifiers) {
                  current_manipulated_original_event =
                      std::make_shared<pipeline_output_state::match>(
                          from_events,
                          *from_mandatory_modifiers,
                          front_input_event.get_event_time_stamp().get_time_stamp(),
                          front_input_event.get_device_id(),
                          std::move(modifier_snapshot),
                          std::move(modifier_flags.output_only_for_manipulation));
                  output_state.add_match(*this, current_manipulated_original_event);
                }
              }
            }
            break;
          }

          case event_type::key_up: {
            // event_type::key_up

            // Look up the key_down with the same input and modifier release ID.

            current_manipulated_original_event = output_state.release_source(*this, from_event);
            break;
          }

          case event_type::single:
            break;
        }

        if (current_manipulated_original_event) {
          front_input_event.set_validity(validity::invalid);

          absolute_time_duration time_stamp_delay(0);
          auto cancellation = event_sender::to_if_alone_cancellation::not_required;

          // Send events

          switch (front_input_event.get_event_type()) {
            case event_type::key_down: {
              cancellation = event_sender::post_key_down_output(
                  to_,
                  condition_context,
                  *current_manipulated_original_event,
                  output_session,
                  front_input_event,
                  front_input_event.get_device_id(),
                  time_stamp_delay,
                  *output_event_queue);
              break;
            }

            case event_type::key_up: {
              bool skip = false;

              switch (from_.get_simultaneous_options()->get_key_up_when()) {
                case simultaneous_options::key_up_when::any:
                  break;

                case simultaneous_options::key_up_when::all:
                  if (!current_manipulated_original_event->get_from_events().empty()) {
                    skip = true;
                  }
                  break;
              }

              if (!skip) {
                if (pipeline_output_state::finish_source_output(
                        *current_manipulated_original_event,
                        front_input_event,
                        time_stamp_delay,
                        *output_event_queue)) {
                  if (!to_if_alone_.empty()) {
                    auto duration = pqrs::osx::chrono::make_milliseconds(front_input_event.get_event_time_stamp().get_time_stamp() - current_manipulated_original_event->get_key_down_time_stamp());
                    if (current_manipulated_original_event->is_alone() &&
                        duration < std::chrono::milliseconds(parameters_->get_basic_to_if_alone_timeout_milliseconds())) {
                      event_sender::post_extra_output(
                          to_if_alone_,
                          condition_context,
                          *current_manipulated_original_event,
                          output_session,
                          front_input_event,
                          time_stamp_delay,
                          *output_event_queue,
                          pipeline_output_state::extra_output_modifiers::key_down_snapshot_with_live_suppression);
                    }
                  }

                  if (!to_after_key_up_.empty()) {
                    event_sender::post_extra_output(
                        to_after_key_up_,
                        condition_context,
                        *current_manipulated_original_event,
                        output_session,
                        front_input_event,
                        time_stamp_delay,
                        *output_event_queue);
                  }
                }

                const auto& simultaneous_to_after_key_up = from_.get_simultaneous_options()->get_to_after_key_up();
                if (!simultaneous_to_after_key_up.empty() && current_manipulated_original_event->get_from_events().empty()) {
                  event_sender::post_extra_output(
                      simultaneous_to_after_key_up,
                      condition_context,
                      *current_manipulated_original_event,
                      output_session,
                      front_input_event,
                      time_stamp_delay,
                      *output_event_queue);
                }
              }

              break;
            }

            case event_type::single:
              break;
          }

          // to_if_held_down_

          if (to_if_held_down_) {
            to_if_held_down_->setup(front_input_event,
                                    current_manipulated_original_event,
                                    output_event_queue,
                                    output_session,
                                    std::chrono::milliseconds(parameters_->get_basic_to_if_held_down_threshold_milliseconds()));
          }

          // to_if_other_key_pressed_

          if (to_if_other_key_pressed_) {
            switch (front_input_event.get_event_type()) {
              case event_type::key_down:
                output_state.set_replacement_owner(*this, current_manipulated_original_event);
                break;
              case event_type::key_up:
                output_state.finish_replacement(
                    *this,
                    *current_manipulated_original_event,
                    front_input_event,
                    time_stamp_delay,
                    *output_event_queue);
                break;
              case event_type::single:
                break;
            }
          }

          // to_delayed_action_

          if (to_delayed_action_) {
            to_delayed_action_->setup(front_input_event,
                                      current_manipulated_original_event,
                                      output_event_queue,
                                      output_session,
                                      std::chrono::milliseconds(parameters_->get_basic_to_delayed_action_delay_milliseconds()));
          }

          // increase_time_stamp_delay

          if (time_stamp_delay > absolute_time_duration(0)) {
            output_event_queue->increase_time_stamp_delay(time_stamp_delay - absolute_time_duration(1));
          }

          if (front_input_event.get_event_type() == event_type::key_down &&
              cancellation != event_sender::to_if_alone_cancellation::required) {
            return manipulate_result::manipulated_without_cancelling_to_if_alone;
          }

          return manipulate_result::manipulated;
        }
      }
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
