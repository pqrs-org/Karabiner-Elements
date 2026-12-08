#pragma once

#include "manipulator/manipulator_factory.hpp"

namespace krbn::manipulator {
class manipulator_manager final {
private:
  struct manipulator_store final {
    std::vector<pqrs::not_null_shared_ptr_t<manipulators::base>> manipulators;

    pipeline_output_state output_state;

    // A router can synchronously access its own stage's output state while
    // manipulate already holds this mutex.
    std::recursive_mutex mutex;
  };

public:
  manipulator_manager(const manipulator_manager&) = delete;

  manipulator_manager() = default;

  ~manipulator_manager() {
  }

  void push_back_manipulator(const nlohmann::json& json,
                             pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters) {
    try {
      auto m = manipulator_factory::make_manipulator(json,
                                                     parameters);

      push_back_manipulator(m);

    } catch (const pqrs::json::unmarshal_error& e) {
      logger::get_logger()->error(fmt::format("karabiner.json error: {0}", e.what()));

    } catch (const std::exception& e) {
      logger::get_logger()->error(e.what());
    }
  }

  void push_back_manipulator(pqrs::not_null_shared_ptr_t<manipulators::base> ptr) {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

    manipulator_store_->manipulators.push_back(ptr);
    manipulator_store_->output_state.add_rule(*ptr);
  }

  /**
   * Return true if caller needs to `manipulate` again.
   */
  bool manipulate(std::weak_ptr<event_queue::queue> weak_input_event_queue,
                  std::weak_ptr<event_queue::queue> weak_output_event_queue,
                  absolute_time_point now,
                  pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration,
                  std::shared_ptr<const pipeline_output_router> output_router = nullptr) {
    auto input_queue = weak_input_event_queue.lock();
    auto output_queue = weak_output_event_queue.lock();
    if (!input_queue || !output_queue) {
      return false;
    }
    if (input_queue->empty()) {
      remove_invalid_manipulators();
      return false;
    }

    {
      std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);
      auto& input = input_queue->get_front_event();
      const auto result = process_input(input, *input_queue, output_queue, now, std::move(output_router));
      if (result == input_result::waiting) {
        remove_invalid_manipulators();
        return false;
      }
      finish_input(input, *output_queue, result);
    }

    if (core_configuration->get_global_configuration().get_reorder_same_timestamp_input_events_to_prioritize_modifiers()) {
      output_queue->sort_events();
    }
    input_queue->erase_front_event();
    return true;
  }

  void invalidate_manipulators() {
    {
      std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

      for (auto&& m : manipulator_store_->manipulators) {
        m->set_validity(validity::invalid);
      }
    }

    remove_invalid_manipulators();
  }

  [[nodiscard]] size_t get_manipulators_size() {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

    return manipulator_store_->manipulators.size();
  }

  [[nodiscard]] bool has_input_to_interrupt(device_id device, const event_queue::queue* output) const {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);
    return manipulator_store_->output_state.has_active_sources_from_device(device) ||
           (output && std::ranges::any_of(manipulator_store_->manipulators, [&](const auto& manipulator) {
              return manipulator->has_input_to_interrupt(device, *output);
            }));
  }

  void stop_action_timers_for_device(device_id device) {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);
    for (const auto& manipulator : manipulator_store_->manipulators) {
      manipulator->stop_action_timers_for_device(device);
    }
  }

  [[nodiscard]] pipeline_output_router::callbacks make_output_router_callbacks() const {
    std::weak_ptr<manipulator_store> weak_store = manipulator_store_;

    return {
        .post_deferred_modifier_key_up_events = [weak_store](const event_queue::entry& event,
                                                             event_queue::queue& queue,
                                                             const deferred_modifier_key_up_event_filter& filter,
                                                             bool is_current_stage) {
          if (auto store = weak_store.lock()) {
            std::lock_guard<std::recursive_mutex> lock(store->mutex);

            store->output_state.post_early_key_ups(event, queue, filter, is_current_stage);
          }
        },
        .cancel_to_if_alone = [weak_store](const event_queue::entry& event) {
          if (auto store = weak_store.lock()) {
            std::lock_guard<std::recursive_mutex> lock(store->mutex);

            store->output_state.cancel_to_if_alone(event);
          }
        },
        .collect_active_deferred_modifier_sources = [weak_store](event_queue::output_press_ids& ids) {
          if (auto store = weak_store.lock()) {
            std::lock_guard<std::recursive_mutex> lock(store->mutex);

            store->output_state.collect_active_deferred_modifier_sources(ids);
          }
        },
    };
  }

  [[nodiscard]] bool needs_virtual_hid_pointing() const {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

    // Include invalid manipulators that remain active after a configuration reload because they
    // might still need the virtual pointing device to finish delayed actions or release events.
    return std::any_of(std::begin(manipulator_store_->manipulators),
                       std::end(manipulator_store_->manipulators),
                       [](auto& m) {
                         return m->needs_virtual_hid_pointing();
                       });
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

    // Unlike `needs_virtual_hid_pointing`, only the current configuration may control the LED.
    // Exclude invalid manipulators so that their delayed actions cannot keep an old override active.
    return std::any_of(std::begin(manipulator_store_->manipulators),
                       std::end(manipulator_store_->manipulators),
                       [](auto& m) {
                         return m->get_validity() == validity::valid &&
                                m->uses_caps_lock_led_override();
                       });
  }

private:
  enum class input_result {
    complete,
    waiting,
    preserve_held_output,
  };

  // Dispatch the front entry while it is still in the input queue. A rule can
  // inspect the queued entries and leave this input in place while it waits.
  [[nodiscard]] input_result process_input(
      event_queue::entry& input,
      const event_queue::queue& input_queue,
      const std::shared_ptr<event_queue::queue>& output_queue,
      absolute_time_point now,
      std::shared_ptr<const pipeline_output_router> router) {
    using event = event_queue::event;
    switch (input.get_event().get_type()) {
      case event::type::device_keys_and_pointing_buttons_are_released:
      case event::type::cgeventtap_fallback_secure_input_started:
      case event::type::device_ungrabbed:
        return process_device_event(input, *output_queue);

      case event::type::pointing_device_event_from_event_tap:
      case event::type::scroll_event_from_event_tap:
        manipulator_store_->output_state.cancel_to_if_alone(input);
        for (const auto& manipulator : manipulator_store_->manipulators) {
          manipulator->handle_pointing_device_event_from_event_tap(input, *output_queue);
        }
        return input_result::complete;

      case event::type::caps_lock_matching_modifier:
      case event::type::none:
      case event::type::device_grabbed:
      case event::type::frontmost_application_changed:
      case event::type::input_source_changed:
      case event::type::set_variable:
      case event::type::virtual_hid_devices_state_changed:
        // Forward state events without running input rules.
        return input_result::complete;

      case event::type::momentary_switch_event:
      case event::type::pointing_motion:
      case event::type::shell_command:
      case event::type::send_user_command:
      case event::type::select_input_source:
      case event::type::set_notification_message:
      case event::type::set_caps_lock_led:
      case event::type::mouse_key:
      case event::type::sticky_modifier:
      case event::type::software_function:
      case event::type::stop_keyboard_repeat:
      case event::type::caps_lock_state_changed:
      case event::type::system_preferences_properties_changed:
        return run_manipulators(input, input_queue, output_queue, now, std::move(router));
    }

    return input_result::complete;
  }

  [[nodiscard]] input_result process_device_event(const event_queue::entry& input,
                                                  event_queue::queue& output_queue) {
    using event = event_queue::event;
    if (manipulator_store_->output_state.update_device_output(input, output_queue) ==
        event::released_device_output::preserve) {
      // Preserve the decision made here even if a later key_up changes this
      // stage's state before the next stage runs.
      return input_result::preserve_held_output;
    }

    // Handlers use the updated modifier and button state to post HID reports.
    const auto type = input.get_event().get_type();
    for (const auto& manipulator : manipulator_store_->manipulators) {
      if (type == event::type::device_ungrabbed) {
        manipulator->handle_device_ungrabbed_event(input.get_device_id(),
                                                   output_queue,
                                                   input.get_event_time_stamp().get_time_stamp());
      } else if (type == event::type::cgeventtap_fallback_secure_input_started) {
        manipulator->handle_cgeventtap_fallback_secure_input_started_event(input, output_queue);
      } else {
        manipulator->handle_device_keys_and_pointing_buttons_are_released_event(input, output_queue);
      }
    }
    return input_result::complete;
  }

  void finish_input(const event_queue::entry& input,
                    event_queue::queue& output_queue,
                    input_result result) {
    auto& output_state = manipulator_store_->output_state;
    const bool forwards_input = input.get_validity() == validity::valid;
    output_state.finish_input(input, output_queue, forwards_input);

    if (forwards_input) {
      if (result == input_result::preserve_held_output) {
        using event = event_queue::event;
        output_queue.push_back_entry_with_event(
            input,
            event::make_device_keys_and_pointing_buttons_are_released_event(event::released_device_output::preserve));
      } else {
        output_queue.push_back_entry(input);
      }
    }

    // A forwarded release updates this stage's modifier state on insertion.
    output_state.finish_modifier_release(input, output_queue);
  }

  [[nodiscard]] input_result run_manipulators(
      event_queue::entry& input,
      const event_queue::queue& input_queue,
      const std::shared_ptr<event_queue::queue>& output_queue,
      absolute_time_point now,
      std::shared_ptr<const pipeline_output_router> router) {
    auto& output_state = manipulator_store_->output_state;
    if (!output_queue->allows_rule_matching(input)) {
      return input_result::complete;
    }

    if (input.get_validity() == validity::valid && output_state.already_manipulated(input)) {
      input.set_validity(validity::invalid);
      return input_result::complete;
    }

    if (!router) {
      router = std::make_shared<pipeline_output_router>(make_output_router_callbacks());
    }

    bool should_cancel_to_if_alone = pipeline_output_state::cancels_to_if_alone(input.get_event());
    for (const auto& manipulator : manipulator_store_->manipulators) {
      switch (manipulator->manipulate(input, input_queue, output_queue, now, output_state, router)) {
        case manipulate_result::passed:
        case manipulate_result::manipulated:
          break;

        case manipulate_result::manipulated_without_cancelling_to_if_alone:
          should_cancel_to_if_alone = false;
          break;

        case manipulate_result::needs_wait_until_time_stamp:
          return input_result::waiting;
      }
    }

    if (should_cancel_to_if_alone) {
      output_state.cancel_to_if_alone(input);
    }
    return input_result::complete;
  }

  void remove_invalid_manipulators() {
    std::lock_guard<std::recursive_mutex> lock(manipulator_store_->mutex);

    auto& manipulators = manipulator_store_->manipulators;
    manipulators.erase(std::remove_if(std::begin(manipulators),
                                      std::end(manipulators),
                                      [&](const auto& it) {
                                        if (it->get_validity() == validity::invalid &&
                                            !it->active() &&
                                            !manipulator_store_->output_state.has_active_matches(*it)) {
                                          manipulator_store_->output_state.remove_rule(*it);
                                          return true;
                                        }
                                        return false;
                                      }),
                       std::end(manipulators));
  }

  std::shared_ptr<manipulator_store> manipulator_store_{std::make_shared<manipulator_store>()};
};
} // namespace krbn::manipulator
