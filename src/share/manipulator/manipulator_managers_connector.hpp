#pragma once

// `krbn::manipulator::manipulator_managers_connector` can be used safely in a multi-threaded environment.

#include "event_queue.hpp"
#include "logger.hpp"
#include "manipulator/manipulator_manager.hpp"
#include <mutex>
#include <pqrs/gsl.hpp>
#include <unordered_set>

namespace krbn::manipulator {
class manipulator_managers_connector final {
public:
  class connection final {
    friend class manipulator_managers_connector;

  public:
    connection(std::weak_ptr<manipulator_manager> weak_manipulator_manager,
               std::weak_ptr<event_queue::queue> weak_input_event_queue,
               std::weak_ptr<event_queue::queue> weak_output_event_queue) : weak_manipulator_manager_(weak_manipulator_manager),
                                                                            weak_input_event_queue_(weak_input_event_queue),
                                                                            weak_output_event_queue_(weak_output_event_queue) {
    }

  private:
    [[nodiscard]] std::weak_ptr<event_queue::queue> get_weak_output_event_queue() const {
      return weak_output_event_queue_;
    }

    [[nodiscard]] std::weak_ptr<manipulator_manager> get_weak_manipulator_manager() const {
      return weak_manipulator_manager_;
    }

    void manipulate(absolute_time_point now,
                    pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration,
                    std::shared_ptr<const pipeline_output_state::session> output_session,
                    std::unordered_set<device_id>& queued_interruptions) const {
      if (auto manipulator_manager = weak_manipulator_manager_.lock()) {
        while (true) {
          auto processed = manipulator_manager->manipulate(weak_input_event_queue_,
                                                           weak_output_event_queue_,
                                                           now,
                                                           core_configuration,
                                                           output_session);
          if (!processed) {
            break;
          }
        }

        if (auto queue = weak_input_event_queue_.lock()) {
          using event = event_queue::event;
          for (const auto& entry : queue->get_entries()) {
            const auto type = entry.get_event().get_type();
            if ((type == event::type::device_ungrabbed ||
                 type == event::type::cgeventtap_fallback_secure_input_started) &&
                entry.get_validity() == validity::valid) {
              queued_interruptions.insert(entry.get_device_id());
            }
          }
        }
        // A queued press can start an action timer after the interruption was
        // prepared. Stop timers in this stage and downstream while the
        // interruption waits behind earlier input.
        for (auto device : queued_interruptions) {
          manipulator_manager->stop_action_timers_for_device(device);
        }
      }
    }

    void invalidate_manipulators() const {
      if (auto manipulator_manager = weak_manipulator_manager_.lock()) {
        manipulator_manager->invalidate_manipulators();
      }
    }

    void set_manipulator_environment_core_configuration(pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration) {
      if (auto queue = weak_input_event_queue_.lock()) {
        queue->get_manipulator_environment().set_core_configuration(core_configuration);
      }
      if (auto queue = weak_output_event_queue_.lock()) {
        queue->get_manipulator_environment().set_core_configuration(core_configuration);
      }
    }

    [[nodiscard]] bool needs_virtual_hid_pointing() const {
      if (auto manipulator_manager = weak_manipulator_manager_.lock()) {
        return manipulator_manager->needs_virtual_hid_pointing();
      }
      return false;
    }

    [[nodiscard]] bool uses_caps_lock_led_override() const {
      if (auto manipulator_manager = weak_manipulator_manager_.lock()) {
        return manipulator_manager->uses_caps_lock_led_override();
      }
      return false;
    }

    [[nodiscard]] std::optional<absolute_time_point> make_input_event_time_stamp_with_input_delay() const {
      if (auto input_event_queue = weak_input_event_queue_.lock()) {
        if (!input_event_queue->get_entries().empty()) {
          return input_event_queue->get_entries().front().get_event_time_stamp().make_time_stamp_with_input_delay();
        }
      }
      return std::nullopt;
    }

    [[nodiscard]] bool has_input_to_interrupt(device_id device) const {
      const auto output = weak_output_event_queue_.lock();
      if (auto manager = weak_manipulator_manager_.lock(); manager && manager->has_input_to_interrupt(device, output.get())) {
        return true;
      }
      if (auto queue = weak_input_event_queue_.lock()) {
        return std::ranges::any_of(queue->get_entries(), [device](const event_queue::entry& entry) {
          if (entry.get_validity() == validity::invalid ||
              !entry.get_event().get_if<momentary_switch_event>() ||
              entry.get_event_type() == event_type::single) {
            return false;
          }
          const auto sources = entry.get_press_tracking().get_source_devices();
          return sources ? sources->contains(device) : entry.get_device_id() == device;
        });
      }
      return false;
    }

    std::weak_ptr<manipulator_manager> weak_manipulator_manager_;
    std::weak_ptr<event_queue::queue> weak_input_event_queue_;
    std::weak_ptr<event_queue::queue> weak_output_event_queue_;
  };

  void emplace_back_connection(std::weak_ptr<manipulator_manager> weak_manipulator_manager,
                               std::weak_ptr<event_queue::queue> weak_input_event_queue,
                               std::weak_ptr<event_queue::queue> weak_output_event_queue) {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    connections_.emplace_back(weak_manipulator_manager,
                              weak_input_event_queue,
                              weak_output_event_queue);
  }

  void emplace_back_connection(std::weak_ptr<manipulator_manager> weak_manipulator_manager,
                               std::weak_ptr<event_queue::queue> weak_output_event_queue) {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    if (connections_.empty()) {
      throw std::runtime_error("manipulator_managers_connector::connections_ is empty");
    }

    connections_.emplace_back(weak_manipulator_manager,
                              connections_.back().get_weak_output_event_queue(),
                              weak_output_event_queue);
  }

  void manipulate(absolute_time_point now,
                  pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration) const {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    std::vector<pipeline_output_state::session::stage> stages;
    stages.reserve(connections_.size());
    std::unordered_set<device_id> queued_interruptions;
    for (const auto& connection : connections_) {
      pipeline_output_state::session::stage stage{
          .output_queue = connection.get_weak_output_event_queue(),
      };
      if (auto manager = connection.get_weak_manipulator_manager().lock()) {
        stage.handlers = manager->make_output_session_callbacks();
      }
      stages.push_back(std::move(stage));

      connection.manipulate(now,
                            core_configuration,
                            std::make_shared<pipeline_output_state::session>(stages),
                            queued_interruptions);
    }
  }

  void invalidate_manipulators() const {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    for (auto&& c : connections_) {
      c.invalidate_manipulators();
    }
  }

  void set_manipulator_environment_core_configuration(pqrs::not_null_shared_ptr_t<const core_configuration::core_configuration> core_configuration) {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    for (auto&& c : connections_) {
      c.set_manipulator_environment_core_configuration(core_configuration);
    }
  }

  [[nodiscard]] bool needs_virtual_hid_pointing() const {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    return std::any_of(std::begin(connections_),
                       std::end(connections_),
                       [](auto& c) {
                         return c.needs_virtual_hid_pointing();
                       });
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    return std::any_of(std::begin(connections_),
                       std::end(connections_),
                       [](auto& c) {
                         return c.uses_caps_lock_led_override();
                       });
  }

  // Call on the pipeline dispatcher before queueing the device lifecycle event.
  [[nodiscard]] event_queue::event prepare_device_ungrabbed(device_id device) const {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    stop_action_timers_for_device(device);
    return event_queue::event::make_device_ungrabbed_event();
  }

  // Call on the pipeline dispatcher, which owns the queues and delayed actions.
  [[nodiscard]] event_queue::event prepare_cgeventtap_fallback_secure_input_started(device_id device) const {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    stop_action_timers_for_device(device);
    const bool has_pending_input = std::ranges::any_of(connections_, [device](const auto& connection) {
      return connection.has_input_to_interrupt(device);
    });
    return event_queue::event::make_cgeventtap_fallback_secure_input_started_event(has_pending_input);
  }

  [[nodiscard]] std::optional<absolute_time_point> min_input_event_time_stamp() const {
    std::lock_guard<std::mutex> lock(connections_mutex_);

    std::optional<absolute_time_point> result;

    for (const auto& c : connections_) {
      if (auto t = c.make_input_event_time_stamp_with_input_delay()) {
        if (!result || *t < *result) {
          result = t;
        }
      }
    }

    return result;
  }

private:
  void stop_action_timers_for_device(device_id device) const {
    // An earlier queued key_down can still run to_delayed_action.to_if_canceled.
    for (const auto& connection : connections_) {
      if (auto manager = connection.get_weak_manipulator_manager().lock()) {
        manager->stop_action_timers_for_device(device);
      }
    }
  }

  std::vector<connection> connections_;
  mutable std::mutex connections_mutex_;
};
} // namespace krbn::manipulator
