#pragma once

#include "../../types.hpp"
#include "event_sender.hpp"
#include "krbn_notification_center.hpp"
#include <pqrs/dispatcher.hpp>
#include <pqrs/json.hpp>
#include <unordered_set>
#include <vector>

namespace krbn::manipulator::manipulators::basic {
class to_if_held_down final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  to_if_held_down(const nlohmann::json& json,
                  std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          if (json.is_object()) {
            to_.push_back(std::make_shared<to_event_definition>(json));

          } else if (json.is_array()) {
            for (const auto& j : json) {
              to_.push_back(std::make_shared<to_event_definition>(j));
            }

          } else {
            throw pqrs::json::unmarshal_error(fmt::format("json must be object or array, but is `{0}`", pqrs::json::dump_for_error_message(json)));
          }
        });
  }

  ~to_if_held_down() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] const to_event_definitions& get_to() const {
    return to_;
  }

  void setup(const event_queue::entry& front_input_event,
             std::weak_ptr<pipeline_output_state::match> current_manipulated_original_event,
             std::weak_ptr<event_queue::queue> output_event_queue,
             std::shared_ptr<const pipeline_output_router> output_router,
             std::chrono::milliseconds threshold_milliseconds) {
    cancel();

    if (front_input_event.get_event_type() != event_type::key_down) {
      return;
    }

    if (to_.empty()) {
      return;
    }

    pending_action_.emplace(front_input_event,
                            std::move(current_manipulated_original_event),
                            std::move(output_event_queue),
                            std::move(output_router));

    auto duration = pqrs::osx::chrono::make_absolute_time_duration(threshold_milliseconds);

    held_down_task_.debounce_after(
        [this] {
          auto action = std::exchange(pending_action_, std::nullopt);
          if (!action) {
            return;
          }

          auto queue = action->queue.lock();
          auto match = action->match.lock();
          if (!queue || !match || !match->get_output_device_id() || match->has_interrupted_source()) {
            return;
          }

          absolute_time_duration delay(0);
          const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(action->input);
          pipeline_output_state::close_current_output(*match, action->input, delay, *queue);

          const auto cancellation = event_sender::post_key_down_output(
              to_,
              condition_context,
              *match,
              action->router,
              action->input,
              action->input.get_device_id(),
              delay,
              *queue);
          if (cancellation == pipeline_output_state::to_if_alone_cancellation::required && action->router) {
            action->router->cancel_to_if_alone(action->input);
          }

          krbn_notification_center::get_instance().enqueue_input_event_arrived(*this);
        },
        pqrs::osx::chrono::make_milliseconds(duration));
  }

  void cancel_on_key_down(event_type type) {
    if (type == event_type::key_down) {
      cancel();
    }
  }

  void cancel_for_match(const pipeline_output_state::match& match) {
    if (pending_action_ && pending_action_->match.lock().get() == &match) {
      cancel();
    }
  }

  void cancel_for_device(device_id device) {
    if (!pending_action_) {
      return;
    }
    if (auto match = pending_action_->match.lock(); match && match->has_source_device(device)) {
      cancel();
    }
  }

  [[nodiscard]] bool needs_virtual_hid_pointing() const {
    return manipulator::any_event_definition_matches(
        [](const auto& definition) {
          return definition.needs_virtual_hid_pointing();
        },
        to_);
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const {
    return manipulator::any_event_definition_matches(
        [](const auto& definition) {
          return definition.uses_caps_lock_led_override();
        },
        to_);
  }

private:
  void cancel() {
    held_down_task_.cancel();
    pending_action_.reset();
  }

  to_event_definitions to_;
  std::optional<event_sender::pending_action_context<std::weak_ptr<pipeline_output_state::match>>> pending_action_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::debounced_task held_down_task_{*this};
};
} // namespace krbn::manipulator::manipulators::basic
