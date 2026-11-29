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
                     bool output_only_modifier = false,
                     const event_queue::output_press_id& parent_output_press_id = {}) {
  if (auto event = to.get_event_definition().to_event()) {
    auto to_modifier_events = to.make_modifier_events();
    const bool lazy = pipeline_output_state::is_lazy(pipeline_output_state::configured_modifier_report(to));
    const auto output_press = pipeline_output_state::make_key_output_press(
        *event,
        parent_output_press_id,
        pipeline_output_state::key_output_press_policy{
            .output_only_modifier = output_only_modifier && pipeline_output_state::is_hid_modifier(*event),
        });

    const pipeline_output_state::modifier_output_context context{
        .device_id = device_id,
        .time_stamp = event_time_stamp,
        .delay = time_stamp_delay,
        .original_event = original_event,
        .queue = output_event_queue,
        .output_press_id = output_press.associated_press_id,
    };
    auto releases = pipeline_output_state::press_accompanying_modifiers(
        to_modifier_events,
        context,
        {.output_only = output_only_modifier});

    auto key_event = pipeline_output_state::make_key_output_event_parameters(
        *event,
        output_press.event,
        lazy,
        context);
    pipeline_output_state::post_key_output_event(key_event,
                                                 context);

    time_stamp_delay += pqrs::osx::chrono::make_absolute_time_duration(to.get_hold_down_milliseconds());
    key_event.event_type = event_type::key_up;
    pipeline_output_state::post_key_output_event(std::move(key_event),
                                                 context);

    for (const auto& release : releases) {
      release.post(event_time_stamp, time_stamp_delay, output_event_queue, pipeline_output_state::release_timing::source_key_up);
    }
  }
}
} // namespace krbn::manipulator::manipulators::shared_event_sender
