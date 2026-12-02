#pragma once

#include "../../types.hpp"
#include "event_queue.hpp"
#include "manipulator/pipeline_output_state.hpp"
#include "types.hpp"

namespace krbn::manipulator::manipulators::basic::event_sender {

template <typename MatchPointer>
struct pending_action_context final {
  event_queue::entry input;
  MatchPointer match;
  std::weak_ptr<event_queue::queue> queue;
  std::shared_ptr<const pipeline_output_router> router;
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

[[nodiscard]] inline pipeline_output_state::key_down_output post_events_at_key_down(
    const to_event_definitions& resolved_definitions,
    pipeline_output_state::match& match,
    const pipeline_output_state::modifier_output_context& context,
    const std::unordered_set<modifier_flag>& preserved) {
  pipeline_output_state::key_down_output result;

  for (auto it = std::begin(resolved_definitions); it != std::end(resolved_definitions); std::advance(it, 1)) {
    auto to = *it;
    if (auto event = to->get_event_definition().to_event()) {
      // to_modifier down, to_key down, to_key up, to_modifier up

      auto to_modifier_events = to->make_modifier_events();

      if (!to_modifier_events.empty() || pipeline_output_state::cancels_to_if_alone(*event)) {
        result.cancellation = pipeline_output_state::to_if_alone_cancellation::required;
      }

      if (!preserved.empty()) {
        std::erase_if(to_modifier_events, [&](const auto& modifier) {
          const auto flag = modifier.make_modifier_flag();
          return flag && preserved.contains(*flag);
        });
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

[[nodiscard]] inline pipeline_output_state::to_if_alone_cancellation post_key_down_output(
    const to_event_definitions& definitions,
    const conditions::condition_context& condition_context,
    pipeline_output_state::match& match,
    const std::shared_ptr<const pipeline_output_router>& router,
    const event_queue::entry& input,
    device_id output_device_id,
    absolute_time_duration& delay,
    event_queue::queue& queue) {
  const auto context = pipeline_output_state::modifier_output_context::from_entry(
      input,
      delay,
      queue);
  const auto resolve = [&] {
    return resolve_output_definitions(definitions, condition_context, queue.get_manipulator_environment(), match);
  };
  const auto releases = router ? pipeline_output_state::make_key_down_modifier_releases(match, input, queue)
                               : pipeline_output_state::key_down_modifier_releases{};
  if (router && pipeline_output_state::starts_new_output(match, resolve)) {
    router->post_deferred_modifier_key_up_events(input, queue, releases.before_output);
  }

  const auto resolved_definitions = match.get_halted() ? to_event_definitions{} : resolve();
  const auto output = pipeline_output_state::with_key_down_output_modifiers(
      match, definitions, resolved_definitions, context, [&](const auto& preserved) {
        auto output_context = context;
        output_context.device_id = output_device_id;
        if (output_device_id != context.device_id) {
          output_context.source_press_device_id = context.device_id;
        }
        output_context.source_devices = match.get_source_devices();
        return post_events_at_key_down(resolved_definitions, match, output_context, preserved);
      });

  if (router) {
    auto release_ids = pipeline_output_state::find_releases_after_key_down(output.ends_with_tap, match, releases, input, queue);
    if (!release_ids.empty()) {
      auto after_output = input;
      after_output.get_event_time_stamp().set_time_stamp(input.get_event_time_stamp().get_time_stamp() + delay);
      router->post_deferred_modifier_key_up_events(
          after_output,
          queue,
          {
              .scope = deferred_modifier_key_up_event_scope::selected_releases,
              .release_ids = std::move(release_ids),
          });
    }
  }
  return output.cancellation;
}

inline void post_extra_output(
    const to_event_definitions& definitions,
    const conditions::condition_context& condition_context,
    pipeline_output_state::match& match,
    const std::shared_ptr<const pipeline_output_router>& router,
    const event_queue::entry& input,
    absolute_time_duration& delay,
    event_queue::queue& queue,
    pipeline_output_state::extra_output_modifiers modifiers = pipeline_output_state::extra_output_modifiers::live) {
  const auto resolve = [&] {
    return resolve_output_definitions(definitions, condition_context, queue.get_manipulator_environment(), match);
  };
  if (router && pipeline_output_state::starts_new_output(match, resolve)) {
    router->post_deferred_modifier_key_up_events(input, queue);
  }

  auto context = pipeline_output_state::modifier_output_context::from_entry(input, delay, queue);
  context.source_devices = match.get_source_devices();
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
}

} // namespace krbn::manipulator::manipulators::basic::event_sender
