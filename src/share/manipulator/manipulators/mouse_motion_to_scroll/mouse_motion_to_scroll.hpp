#pragma once

#include "../../types.hpp"
#include "../base.hpp"
#include "counter.hpp"
#include "krbn_notification_center.hpp"
#include <algorithm>
#include <nlohmann/json.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <unordered_map>

namespace krbn::manipulator::manipulators::mouse_motion_to_scroll {
class mouse_motion_to_scroll final : public base, public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  mouse_motion_to_scroll(const nlohmann::json& json,
                         pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters,
                         std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher),
        parameters_(std::move(parameters)) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          pqrs::json::requires_object(json, "json");

          for (const auto& [key, value] : json.items()) {
            if (key == "from") {
              pqrs::json::requires_object(value, "`" + key + "`");

              for (const auto& [k, v] : value.items()) {
                if (k == "modifiers") {
                  try {
                    from_modifiers_definition_ = v.get<from_modifiers_definition>();
                  } catch (const pqrs::json::unmarshal_error& e) {
                    throw pqrs::json::unmarshal_error(fmt::format("`{0}.{1}` error: {2}", key, k, e.what()));
                  }

                } else {
                  throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: unknown key `{1}` in `{2}`",
                                                                key,
                                                                k,
                                                                pqrs::json::dump_for_error_message(value)));
                }
              }

            } else if (key == "options") {
              try {
                options_.update(value);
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

  mouse_motion_to_scroll(const nlohmann::json& json,
                         pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters)
      : mouse_motion_to_scroll(json, std::move(parameters), pqrs::dispatcher::extra::get_shared_dispatcher()) {}

  ~mouse_motion_to_scroll() override {
    detach_from_dispatcher([this] {
      scrolls_.clear();
    });
  }

  manipulate_result manipulate(event_queue::entry& front_input_event,
                               const event_queue::queue& input_event_queue,
                               std::shared_ptr<event_queue::queue> output_event_queue,
                               absolute_time_point now,
                               pipeline_output_state&,
                               std::shared_ptr<const pipeline_output_router> output_router = nullptr) override {
    if (output_event_queue) {
      // ----------------------------------------

      if (front_input_event.get_validity() == validity::invalid) {
        return manipulate_result::passed;
      }

      if (validity_ == validity::invalid) {
        return manipulate_result::passed;
      }

      // ----------------------------------------

      if (!from_modifiers_definition_.test_modifiers(output_event_queue->get_regular_matching_modifier_flag_manager())) {
        scrolls_.clear();
        return manipulate_result::passed;
      }

      const auto context = conditions::make_device_and_state_condition_context(front_input_event);
      auto& environment = output_event_queue->get_manipulator_environment();
      const auto* motion = front_input_event.get_event().get_if<pointing_motion>();
      if (!condition_manager_.is_fulfilled(context, environment)) {
        // Another device's input can fail a device condition while the
        // source of a pending scroll still fulfills it.
        std::erase_if(scrolls_, [&](const auto& entry) {
          const auto& [device, scroll] = entry;
          return (motion && device == context.device_id) ||
                 !condition_manager_.is_fulfilled({device, scroll.source_state}, environment);
        });
        return manipulate_result::passed;
      }

      if (motion) {
        const auto device = context.device_id;
        auto& scroll = scrolls_[device];
        if (scroll.output_queue.expired()) {
          scroll.motion_connection.reset();
          scroll.motion_counter = std::make_unique<counter>(weak_dispatcher_, parameters_, options_);
          scroll.motion_connection = scroll.motion_counter->scroll_event_arrived.connect([this, device](const auto& motion) {
            post_events(device, motion);
          });
        }

        scroll.output_queue = output_event_queue;
        scroll.source_state = context.state;
        scroll.motion_counter->update(*motion, when_now());
        front_input_event.set_validity(validity::invalid);

        return manipulate_result::manipulated;
      }
    }

    return manipulate_result::passed;
  }

  bool needs_virtual_hid_pointing() const override {
    return true;
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const override {
    return false;
  }

  void handle_device_ungrabbed_event(device_id device_id,
                                     const event_queue::queue& output_event_queue,
                                     absolute_time_point time_stamp) override {
    stop_action_timers_for_device(device_id);
  }

  void stop_action_timers_for_device(device_id device) override {
    scrolls_.erase(device);
  }

private:
  struct device_scroll final {
    std::unique_ptr<counter> motion_counter;
    std::weak_ptr<event_queue::queue> output_queue;
    event_queue::state source_state{event_queue::state::original};
    pqrs::signal_slot::scoped_connection motion_connection;
  };

  void post_events(device_id device, const pointing_motion& pointing_motion) {
    const auto scroll = scrolls_.find(device);
    if (scroll == scrolls_.end()) {
      return;
    }
    if (auto output_event_queue = scroll->second.output_queue.lock()) {
      auto& queue = *output_event_queue;
      const auto modifiers = from_modifiers_definition_.test_modifiers(queue.get_regular_matching_modifier_flag_manager());
      if (!modifiers ||
          !condition_manager_.is_fulfilled({device, scroll->second.source_state}, queue.get_manipulator_environment())) {
        // This runs in the counter's signal handler. Invalidate the stream
        // now and destroy the counter after its signal has returned.
        scroll->second.output_queue.reset();
        enqueue_to_dispatcher([this, device] {
          if (auto current = scrolls_.find(device);
              current != scrolls_.end() && current->second.output_queue.expired()) {
            scrolls_.erase(current);
          }
        });
        return;
      }
      event_queue::event_time_stamp event_time_stamp(pqrs::osx::chrono::mach_absolute_time_point());
      absolute_time_duration time_stamp_delay(0);

      const pipeline_output_state::modifier_output_context context{
          .device_id = device,
          .time_stamp = event_time_stamp,
          .delay = time_stamp_delay,
          .queue = queue,
      };
      pipeline_output_state::with_suppressed_regular_modifiers(
          *modifiers,
          context,
          [&] {
            auto t = event_time_stamp;
            t.set_time_stamp(t.get_time_stamp() + time_stamp_delay++);

            queue.emplace_back_entry({
                .device_id = device,
                .event_time_stamp = t,
                .event = event_queue::event(pointing_motion),
                .event_type = event_type::single,
                .state = event_queue::state::manipulated,
            });
          });

      krbn_notification_center::get_instance().enqueue_input_event_arrived(*this);
    }
  }

  pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters_;
  from_modifiers_definition from_modifiers_definition_;
  options options_;
  std::unordered_map<device_id, device_scroll> scrolls_;
};
} // namespace krbn::manipulator::manipulators::mouse_motion_to_scroll
