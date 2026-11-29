#pragma once

#include "../../types.hpp"
#include "../shared_event_sender.hpp"
#include "event_queue.hpp"
#include "types.hpp"

namespace krbn::manipulator::manipulators::basic::event_sender {

// Describes whether `post_events_at_key_down` produced an effective output
// that should interrupt a pending `to_if_alone`.
// `not_required` includes empty or filtered output and invalid events such as `vk_none`.
// `required` includes valid events and output modifiers.
enum class to_if_alone_cancellation {
  not_required,
  required,
};

struct key_down_output final {
  to_if_alone_cancellation cancellation{to_if_alone_cancellation::not_required};
  bool ends_with_tap{false};
};

inline to_event_definitions filter_and_replace_events(const to_event_definitions& to_events,
                                                      const conditions::condition_context& condition_context,
                                                      manipulator_environment& manipulator_environment,
                                                      pipeline_output_state::match& current_manipulated_original_event) {
  to_event_definitions result;

  for (const auto& to : to_events) {
    //
    // Filter
    //

    if (!to->get_condition_manager().is_fulfilled(condition_context,
                                                  manipulator_environment)) {
      continue;
    }

    //
    // Replace
    //

    // If no replacement is needed, copy it as-is.
    if (to->get_event_definition().get_type() != event_definition::type::from_event) {
      result.push_back(to);
      continue;
    }

    for (const auto& from_event : current_manipulated_original_event.get_from_events()) {
      if (auto e = from_event.get_event().get_if<momentary_switch_event>()) {
        result.push_back(to_event_definition::make_from_momentary_switch_event(*e, *to));
      }
    }
  }

  return result;
}

template <typename F>
decltype(auto) post_output(
    const to_event_definitions& to_events,
    const conditions::condition_context& condition_context,
    pipeline_output_state::match& current_manipulated_original_event,
    const std::shared_ptr<const pipeline_output_state::session>& output_session,
    const event_queue::entry& front_input_event,
    event_queue::queue& output_event_queue,
    F&& post_events,
    const deferred_modifier_key_up_event_filter& filter = {}) {
  if (output_session &&
      pipeline_output_state::starts_new_output(
          current_manipulated_original_event.get_output(),
          [&] {
            return filter_and_replace_events(to_events,
                                             condition_context,
                                             output_event_queue.get_manipulator_environment(),
                                             current_manipulated_original_event);
          })) {
    return output_session->post(front_input_event,
                                output_event_queue,
                                std::forward<F>(post_events),
                                filter);
  }

  return std::forward<F>(post_events)(output_event_queue);
}

[[nodiscard]] inline key_down_output post_events_at_key_down(const to_event_definitions& to_events,
                                                             pipeline_output_state::match& current_manipulated_original_event,
                                                             const conditions::condition_context& condition_context,
                                                             device_id device_id,
                                                             const event_queue::event_time_stamp& event_time_stamp,
                                                             absolute_time_duration& time_stamp_delay,
                                                             const event_queue::event& original_event,
                                                             const event_queue::output_press_id& parent_output_press_id,
                                                             event_queue::queue& output_event_queue) {
  if (current_manipulated_original_event.get_halted()) {
    return {};
  }

  key_down_output result;

  auto filtered_to_events = filter_and_replace_events(to_events,
                                                      condition_context,
                                                      output_event_queue.get_manipulator_environment(),
                                                      current_manipulated_original_event);

  for (auto it = std::begin(filtered_to_events); it != std::end(filtered_to_events); std::advance(it, 1)) {
    auto to = *it;
    if (auto event = to->get_event_definition().to_event()) {
      // to_modifier down, to_key down, to_key up, to_modifier up

      auto to_modifier_events = to->make_modifier_events();

      if (!to_modifier_events.empty() || pipeline_output_state::cancels_to_if_alone(*event)) {
        result.cancellation = to_if_alone_cancellation::required;
      }

      const pipeline_output_state::key_down_event handling{
          .event = *event,
          .definition = *to,
          .last_output = it == std::end(filtered_to_events) - 1,
          .transforms_generated_modifier = current_manipulated_original_event.get_output().transforms_generated_modifier(),
      };
      if (auto completed = handling.tap_completion()) {
        result.ends_with_tap = *completed;
      }

      const bool key_is_lazy = pipeline_output_state::is_lazy(pipeline_output_state::configured_modifier_report(*to));
      const auto output_press = pipeline_output_state::make_key_output_press(
          *event,
          parent_output_press_id,
          pipeline_output_state::key_output_press_policy{
              .output_only_modifier = handling.key_is_output_only(),
              .defers_modifier_release = handling.keeps_key_pressed(),
          });
      const pipeline_output_state::modifier_output_context context{
          .device_id = device_id,
          .time_stamp = event_time_stamp,
          .delay = time_stamp_delay,
          .original_event = original_event,
          .queue = output_event_queue,
          .output_press_id = output_press.associated_press_id,
      };
      auto modifier_releases = pipeline_output_state::press_accompanying_modifiers(
          to_modifier_events,
          context,
          handling.accompanying_modifiers());

      auto key_event = pipeline_output_state::make_key_output_event_parameters(
          *event,
          output_press.event,
          key_is_lazy,
          context);
      pipeline_output_state::post_key_output_event(key_event,
                                                   context);
      if (to->get_halt()) {
        current_manipulated_original_event.set_halted();
      }

      key_event.event_type = event_type::key_up;
      if (handling.keeps_key_pressed()) {
        current_manipulated_original_event.get_output().pending_key_ups.push_back({
            .event = std::move(key_event),
            .timing = handling.key_release_timing(),
        });
      } else {
        time_stamp_delay += pqrs::osx::chrono::make_absolute_time_duration(to->get_hold_down_milliseconds());
        pipeline_output_state::post_key_output_event(std::move(key_event),
                                                     context);
      }

      for (auto& release : modifier_releases) {
        if (handling.keeps_modifiers_pressed()) {
          current_manipulated_original_event.get_output().pending_key_ups.push_back(std::move(release));
        } else {
          release.post(event_time_stamp, time_stamp_delay, output_event_queue, pipeline_output_state::release_timing::source_key_up);
        }
      }
    }
  }

  return result;
}

[[nodiscard]] inline to_if_alone_cancellation post_key_down_output(
    const to_event_definitions& definitions,
    const conditions::condition_context& condition_context,
    pipeline_output_state::match& match,
    const std::shared_ptr<const pipeline_output_state::session>& session,
    const event_queue::entry& input,
    device_id output_device_id,
    absolute_time_duration& delay,
    event_queue::queue& queue) {
  const auto context = pipeline_output_state::modifier_output_context::from_entry(
      input,
      delay,
      queue);
  auto change_mandatory_modifiers = [&](event_type type) {
    pipeline_output_state::post_mandatory_modifier_change(match.get_output(),
                                                           type,
                                                           context);
  };
  auto post_events = [&] {
    change_mandatory_modifiers(event_type::key_up);
    auto result = post_events_at_key_down(definitions,
                                          match,
                                          condition_context,
                                          output_device_id,
                                          input.get_event_time_stamp(),
                                          delay,
                                          input.get_original_event(),
                                          input.get_associated_output_press_id(),
                                          queue);
    if (pipeline_output_state::restores_mandatory_modifiers_after_key_down(definitions)) {
      change_mandatory_modifiers(event_type::key_down);
    }
    return result;
  };

  if (session) {
    return session->post_key_down(
                      match.get_output(),
                      input,
                      queue,
                      delay,
                      [&] {
                        return filter_and_replace_events(definitions, condition_context, queue.get_manipulator_environment(), match);
                      },
                      post_events)
        .cancellation;
  }
  return post_events().cancellation;
}

inline void post_extra_to_events(const to_event_definitions& to_events,
                                 pipeline_output_state::match& current_manipulated_original_event,
                                 const conditions::condition_context& condition_context,
                                 device_id device_id,
                                 const event_queue::event_time_stamp& event_time_stamp,
                                 absolute_time_duration& time_stamp_delay,
                                 const event_queue::event& original_event,
                                 const event_queue::output_press_id& parent_output_press_id,
                                 event_queue::queue& output_event_queue) {
  if (current_manipulated_original_event.get_halted()) {
    return;
  }

  auto filtered_to_events = filter_and_replace_events(to_events,
                                                      condition_context,
                                                      output_event_queue.get_manipulator_environment(),
                                                      current_manipulated_original_event);

  for (auto it = std::begin(filtered_to_events); it != std::end(filtered_to_events); std::advance(it, 1)) {
    auto to = *it;
    manipulators::shared_event_sender::post_tap(*to,
                                                device_id,
                                                event_time_stamp,
                                                time_stamp_delay,
                                                original_event,
                                                output_event_queue,
                                                current_manipulated_original_event.get_output().transforms_generated_modifier(),
                                                parent_output_press_id);

    if (to->get_halt() &&
        to->get_event_definition().to_event()) {
      current_manipulated_original_event.set_halted();
    }
  }
}

inline void post_extra_output(
    const to_event_definitions& definitions,
    const conditions::condition_context& condition_context,
    pipeline_output_state::match& match,
    const std::shared_ptr<const pipeline_output_state::session>& session,
    const event_queue::entry& input,
    absolute_time_duration& delay,
    event_queue::queue& queue,
    pipeline_output_state::extra_output_modifiers modifiers = pipeline_output_state::extra_output_modifiers::live) {
  post_output(
      definitions,
      condition_context,
      match,
      session,
      input,
      queue,
      [&](event_queue::queue& output) {
        const auto context = pipeline_output_state::modifier_output_context::from_entry(
            input,
            delay,
            output);
        pipeline_output_state::with_extra_output_modifiers(
            match.get_output(),
            context,
            modifiers,
            [&] {
              post_extra_to_events(definitions,
                                   match,
                                   condition_context,
                                   context.device_id,
                                   context.time_stamp,
                                   context.delay,
                                   context.original_event,
                                   context.output_press_id,
                                   context.queue);
            });
      });
}

} // namespace krbn::manipulator::manipulators::basic::event_sender
