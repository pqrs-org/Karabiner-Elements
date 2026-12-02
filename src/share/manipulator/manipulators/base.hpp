#pragma once

#include "../condition_manager.hpp"
#include "../types.hpp"
#include "event_queue.hpp"
#include "manipulator/pipeline_output_state.hpp"
#include "modifier_flag_manager.hpp"

namespace krbn::manipulator::manipulators {
class base {
protected:
  base() = default;

public:
  virtual ~base() {
  }

  virtual manipulate_result manipulate(event_queue::entry& front_input_event,
                                       const event_queue::queue& input_event_queue,
                                       std::shared_ptr<event_queue::queue> output_event_queue,
                                       absolute_time_point now,
                                       pipeline_output_state&,
                                       std::shared_ptr<const pipeline_output_state::session> output_session = nullptr) = 0;

  [[nodiscard]] virtual bool active() const {
    return false;
  }

  virtual bool needs_virtual_hid_pointing() const = 0;

  [[nodiscard]] virtual bool uses_led_override(led_type type) const = 0;

  virtual void handle_device_keys_and_pointing_buttons_are_released_event(const event_queue::entry& front_input_event,
                                                                          event_queue::queue& output_event_queue) = 0;

  virtual void handle_cgeventtap_fallback_secure_input_started_event(const event_queue::entry&,
                                                                     event_queue::queue&) {
  }

  virtual void stop_action_timers_for_device(device_id) {
  }

  [[nodiscard]] virtual bool has_input_to_interrupt(device_id, const event_queue::queue&) const {
    return false;
  }

  virtual void handle_device_ungrabbed_event(device_id device_id,
                                             const event_queue::queue& output_event_queue,
                                             absolute_time_point time_stamp) = 0;

  virtual void handle_pointing_device_event_from_event_tap(const event_queue::entry& front_input_event,
                                                           event_queue::queue& output_event_queue) = 0;

  [[nodiscard]] validity get_validity() const {
    return validity_;
  }
  // manipulator_manager::invalidate_manipulators calls this with validity::invalid
  // when replacing existing manipulators, for example after a configuration reload.
  // Normal event processing in manipulate does not call this setter, even when
  // input conditions stop matching or modifier keys are released. The manipulator
  // remains available for later matching input.
  // This is separate from event_queue::entry::set_validity, which manipulate may
  // call to mark an input event as consumed.
  virtual void set_validity(validity value) {
    validity_ = value;
  }

  void push_back_condition(std::shared_ptr<manipulator::conditions::base> condition) {
    condition_manager_.push_back_condition(condition);
  }

protected:
  // Invalidation stops new manipulations without immediately destroying state
  // needed to finish existing ones. For example, if configuration is reloaded
  // while a key is held, basic rejects new key_down events but retains the state
  // needed to handle the matching key_up and release its output keys.
  // manipulator_manager keeps invalid manipulators while active() is true and
  // removes them once active() becomes false.
  validity validity_{validity::valid};
  condition_manager condition_manager_;
};
} // namespace krbn::manipulator::manipulators
