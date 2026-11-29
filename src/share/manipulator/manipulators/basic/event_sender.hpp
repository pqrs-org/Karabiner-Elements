#pragma once

#include "../../types.hpp"
#include "event_queue.hpp"
#include "manipulator/pipeline_output_state.hpp"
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

template <typename MatchPointer>
struct pending_action_context final {
  event_queue::entry input;
  MatchPointer match;
  std::weak_ptr<event_queue::queue> queue;
  std::shared_ptr<const pipeline_output_state::session> session;
};

[[nodiscard]] inline to_event_definitions resolve_output_definitions(
    const to_event_definitions& definitions,
    const conditions::condition_context& condition_context,
    manipulator_environment& environment,
    const pipeline_output_state::match& match) {
  to_event_definitions result;
  for (const auto& to : definitions) {
    if (!to->get_condition_manager().is_fulfilled(condition_context, environment)) {
      continue;
    }

    if (to->get_event_definition().get_type() != event_definition::type::from_event) {
      result.push_back(to);
      continue;
    }

    for (const auto& from_event : match.get_from_events()) {
      if (auto e = from_event.get_event().get_if<momentary_switch_event>()) {
        result.push_back(to_event_definition::make_from_momentary_switch_event(*e, *to));
      }
    }
  }

  return result;
}

[[nodiscard]] inline key_down_output post_events_at_key_down(
    const to_event_definitions& resolved_definitions,
    pipeline_output_state::match& match,
    const pipeline_output_state::modifier_output_context& context) {
  key_down_output result;

  for (auto it = std::begin(resolved_definitions); it != std::end(resolved_definitions); std::advance(it, 1)) {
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
          .last_output = it == std::end(resolved_definitions) - 1,
          .transforms_generated_modifier = match.transforms_generated_modifier(),
      };
      if (auto completed = handling.tap_completion()) {
        result.ends_with_tap = *completed;
      }

      pipeline_output_state::post_key_down_event(handling, to_modifier_events, context, match);
      if (to->get_halt()) {
        match.set_halted();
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
    pipeline_output_state::post_mandatory_modifier_change(match,
                                                          type,
                                                          context);
  };
  const auto resolve = [&] {
    return resolve_output_definitions(definitions, condition_context, queue.get_manipulator_environment(), match);
  };
  const auto post_events = [&] {
    change_mandatory_modifiers(event_type::key_up);
    auto output_context = context;
    output_context.device_id = output_device_id;
    auto result = match.get_halted() ? key_down_output{} : post_events_at_key_down(resolve(), match, output_context);
    if (pipeline_output_state::restores_mandatory_modifiers_after_key_down(definitions)) {
      change_mandatory_modifiers(event_type::key_down);
    }
    return result;
  };

  if (session) {
    return session->post_key_down(match, input, queue, delay, resolve, post_events).cancellation;
  }
  return post_events().cancellation;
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
  const auto resolve = [&] {
    return resolve_output_definitions(definitions, condition_context, queue.get_manipulator_environment(), match);
  };
  const auto post_events = [&](event_queue::queue& output) {
    const auto context = pipeline_output_state::modifier_output_context::from_entry(input, delay, output);
    pipeline_output_state::with_extra_output_modifiers(match, context, modifiers, [&] {
      if (match.get_halted()) {
        return;
      }

      for (const auto& to : resolve()) {
        const bool emitted = pipeline_output_state::post_tap(*to, context, match.transforms_generated_modifier());
        if (emitted && to->get_halt()) {
          match.set_halted();
        }
      }
    });
  };

  if (session && pipeline_output_state::starts_new_output(match, resolve)) {
    session->post(input, queue, post_events);
  } else {
    post_events(queue);
  }
}

} // namespace krbn::manipulator::manipulators::basic::event_sender
