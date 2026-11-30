#pragma once

#include "../../types.hpp"
#include "event_sender.hpp"
#include <pqrs/dispatcher.hpp>
#include <unordered_set>
#include <vector>

namespace krbn::manipulator::manipulators::basic {
class to_delayed_action final : public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  to_delayed_action(const nlohmann::json& json) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          pqrs::json::requires_object(json, "json");

          for (const auto& [key, value] : json.items()) {
            if (key == "to_if_invoked") {
              if (value.is_object()) {
                try {
                  to_if_invoked_.push_back(std::make_shared<to_event_definition>(value));
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
                }

              } else if (value.is_array()) {
                try {
                  for (const auto& j : value) {
                    to_if_invoked_.push_back(std::make_shared<to_event_definition>(j));
                  }
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key, e.what()));
                }

              } else {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be object or array, but is `{1}`", key, pqrs::json::dump_for_error_message(value)));
              }

            } else if (key == "to_if_canceled") {
              if (value.is_object()) {
                try {
                  to_if_canceled_.push_back(std::make_shared<to_event_definition>(value));
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key, e.what()));
                }

              } else if (value.is_array()) {
                try {
                  for (const auto& j : value) {
                    to_if_canceled_.push_back(std::make_shared<to_event_definition>(j));
                  }
                } catch (const pqrs::json::unmarshal_error& e) {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key, e.what()));
                }

              } else {
                throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be object or array, but is `{1}`", key, pqrs::json::dump_for_error_message(value)));
              }

            } else {
              throw pqrs::json::unmarshal_error(fmt::format("unknown key `{0}` in `{1}`", key, pqrs::json::dump_for_error_message(json)));
            }
          }
        });
  }

  ~to_delayed_action() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] const to_event_definitions& get_to_if_invoked() const {
    return to_if_invoked_;
  }

  [[nodiscard]] const to_event_definitions& get_to_if_canceled() const {
    return to_if_canceled_;
  }

  void setup(const event_queue::entry& front_input_event,
             std::shared_ptr<pipeline_output_state::match> current_manipulated_original_event,
             std::shared_ptr<event_queue::queue> output_event_queue,
             std::shared_ptr<const pipeline_output_state::session> output_session,
             std::chrono::milliseconds delay_milliseconds) {
    if (front_input_event.get_event_type() != event_type::key_down) {
      return;
    }

    if (to_if_invoked_.empty() &&
        to_if_canceled_.empty()) {
      return;
    }

    std::unordered_set<device_id> source_devices;
    for (const auto& source : current_manipulated_original_event->get_from_events()) {
      source_devices.insert(source.get_device_id());
    }
    pending_action_ = pending_action{
        .context = {front_input_event,
                    std::move(current_manipulated_original_event),
                    output_event_queue,
                    std::move(output_session)},
        .source_devices = std::move(source_devices),
    };

    auto duration = pqrs::osx::chrono::make_absolute_time_duration(delay_milliseconds);

    delayed_action_task_.debounce_after(
        [this] {
          post_events(to_if_invoked_);
        },
        pqrs::osx::chrono::make_milliseconds(duration));
  }

  void cancel(const event_queue::entry& front_input_event) {
    if (front_input_event.get_event_type() != event_type::key_down) {
      return;
    }

    delayed_action_task_.cancel();

    post_events(to_if_canceled_);
  }

  void cancel_for_device(device_id device) {
    // Keep the original sources after key_up removes them from the match.
    // Ending input from any source discards both delayed-action branches.
    if (pending_action_ && pending_action_->source_devices.contains(device)) {
      delayed_action_task_.cancel();
      pending_action_.reset();
    }
  }

  [[nodiscard]] bool needs_virtual_hid_pointing() const {
    return manipulator::any_event_definition_matches(
        [](const auto& definition) {
          return definition.needs_virtual_hid_pointing();
        },
        to_if_invoked_,
        to_if_canceled_);
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const {
    return manipulator::any_event_definition_matches(
        [](const auto& definition) {
          return definition.uses_caps_lock_led_override();
        },
        to_if_invoked_,
        to_if_canceled_);
  }

private:
  struct pending_action final {
    event_sender::pending_action_context<std::shared_ptr<pipeline_output_state::match>> context;
    std::unordered_set<device_id> source_devices;
  };

  void post_events(const to_event_definitions& events) {
    auto pending = std::exchange(pending_action_, std::nullopt);
    if (!pending) {
      return;
    }
    const auto& action = pending->context;
    if (!action.match || !action.match->get_output_device_id() || action.match->has_interrupted_source()) {
      return;
    }

    if (auto queue = action.queue.lock()) {
      absolute_time_duration delay(0);
      const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(action.input);
      event_sender::post_extra_output(
          events,
          condition_context,
          *action.match,
          action.session,
          action.input,
          delay,
          *queue,
          pipeline_output_state::extra_output_modifiers::key_down_snapshot);

      krbn_notification_center::get_instance().enqueue_input_event_arrived(*this);
    }
  }

  to_event_definitions to_if_invoked_;
  to_event_definitions to_if_canceled_;
  std::optional<pending_action> pending_action_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::debounced_task delayed_action_task_{*this};
};
} // namespace krbn::manipulator::manipulators::basic
