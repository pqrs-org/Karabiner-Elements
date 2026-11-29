#pragma once

#include "base.hpp"

namespace krbn::manipulator::manipulators::shared_event_sender {
// Emit one complete tap, including its temporary output modifiers.
inline void post_tap(const to_event_definition& to,
                     device_id device_id,
                     const event_queue::event_time_stamp& event_time_stamp,
                     absolute_time_duration& time_stamp_delay,
                     const event_queue::event& original_event,
                     event_queue::queue& output_event_queue,
                     bool output_only_modifier = false) {
  if (auto event = to.get_event_definition().to_event()) {
    auto to_modifier_events = to.make_modifier_events();
    const bool output_event_is_output_only_modifier = output_only_modifier && pipeline_output_state::is_hid_modifier(*event);
    const bool lazy = pipeline_output_state::is_lazy(pipeline_output_state::configured_modifier_report(to));

    const pipeline_output_state::modifier_output_context context{
        .device_id = device_id,
        .time_stamp = event_time_stamp,
        .delay = time_stamp_delay,
        .original_event = original_event,
        .queue = output_event_queue,
    };
    auto releases = pipeline_output_state::press_accompanying_modifiers(
        to_modifier_events,
        context,
        {.output_only = output_only_modifier});

    //
    // Post key_down event
    //

    {
      auto t = event_time_stamp;
      t.set_time_stamp(t.get_time_stamp() + time_stamp_delay++);

      output_event_queue.emplace_back_entry({
          .device_id = device_id,
          .event_time_stamp = t,
          .event = *event,
          .event_type = event_type::key_down,
          .original_event = original_event,
          .state = event_queue::state::manipulated,
          .lazy = lazy,
          .output_only_modifier = output_event_is_output_only_modifier,
      });
    }

    //
    // Post key_up event
    //

    {
      time_stamp_delay += pqrs::osx::chrono::make_absolute_time_duration(to.get_hold_down_milliseconds());

      auto t = event_time_stamp;
      t.set_time_stamp(t.get_time_stamp() + time_stamp_delay++);

      output_event_queue.emplace_back_entry({
          .device_id = device_id,
          .event_time_stamp = t,
          .event = *event,
          .event_type = event_type::key_up,
          .original_event = original_event,
          .state = event_queue::state::manipulated,
          .lazy = lazy,
          .output_only_modifier = output_event_is_output_only_modifier,
      });
    }

    for (const auto& release : releases) {
      release.post(event_time_stamp, time_stamp_delay, output_event_queue, pipeline_output_state::release_timing::source_key_up);
    }
  }
}
} // namespace krbn::manipulator::manipulators::shared_event_sender
