#pragma once

#include "../../types.hpp"
#include "event_sender.hpp"
#include <pqrs/dispatcher.hpp>
#include <pqrs/json.hpp>
#include <unordered_set>
#include <vector>

namespace krbn::manipulator::manipulators::basic {
class to_if_held_down final : public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  to_if_held_down(const nlohmann::json& json) {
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
             std::shared_ptr<const pipeline_output_state::session> output_session,
             std::chrono::milliseconds threshold_milliseconds) {
    held_down_task_.cancel();

    if (front_input_event.get_event_type() != event_type::key_down) {
      return;
    }

    if (to_.empty()) {
      return;
    }

    front_input_event_ = front_input_event;
    current_manipulated_original_event_ = current_manipulated_original_event;
    output_event_queue_ = output_event_queue;
    output_session_ = output_session;

    auto duration = pqrs::osx::chrono::make_absolute_time_duration(threshold_milliseconds);

    held_down_task_.debounce_after(
        [this] {
          if (front_input_event_) {
            if (auto oeq = output_event_queue_.lock()) {
              if (auto cmoe = current_manipulated_original_event_.lock(); cmoe && cmoe->get_output_device_id()) {
                absolute_time_duration time_stamp_delay(0);
                const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(*front_input_event_);

                pipeline_output_state::close_current_output(cmoe->get_output(),
                                                            *front_input_event_,
                                                            time_stamp_delay,
                                                            *oeq);

                const auto cancellation = event_sender::post_key_down_output(
                    to_,
                    condition_context,
                    *cmoe,
                    output_session_,
                    *front_input_event_,
                    front_input_event_->get_device_id(),
                    time_stamp_delay,
                    *oeq);
                if (cancellation == event_sender::to_if_alone_cancellation::required && output_session_) {
                  output_session_->cancel_to_if_alone(*front_input_event_);
                }

                // ----------------------------------------

                krbn_notification_center::get_instance().enqueue_input_event_arrived(*this);
              }
            }
          }

          output_session_ = nullptr;
        },
        pqrs::osx::chrono::make_milliseconds(duration));
  }

  void cancel(const event_queue::entry& front_input_event) {
    if (front_input_event.get_event_type() != event_type::key_down) {
      return;
    }

    held_down_task_.cancel();
    output_session_ = nullptr;
  }

  void cancel_for_device(device_id device) {
    if (front_input_event_ && front_input_event_->get_device_id() == device) {
      held_down_task_.cancel();
      front_input_event_.reset();
      current_manipulated_original_event_.reset();
      output_session_.reset();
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
  to_event_definitions to_;
  std::optional<event_queue::entry> front_input_event_;
  std::weak_ptr<pipeline_output_state::match> current_manipulated_original_event_;
  std::weak_ptr<event_queue::queue> output_event_queue_;
  std::shared_ptr<const pipeline_output_state::session> output_session_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::debounced_task held_down_task_{*this};
};
} // namespace krbn::manipulator::manipulators::basic
