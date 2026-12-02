#pragma once

#include "event_queue.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace krbn::manipulator {

// Select which pending modifier key_up events can be sent early. A remapping
// may keep its generated modifiers pressed for key repeat. Releasing them
// before an unrelated key or click keeps those modifiers off the new output.
// The exception scopes recognize press ancestry and the current stage's
// pending replacement trigger.
enum class deferred_modifier_key_up_event_scope {
  // Before starting a new output operation, release every modifier eligible
  // for early release, including modifiers from the same source.
  all,

  // When forwarding an event as-is, release modifiers from other sources only
  // for a key_down that interrupts repeat or a pointing button press.
  except_front_input_event,

  // A downstream rule can retain same-origin modifiers while releasing the
  // same-origin modifiers it consumes. The filter identifies those releases.
  except_same_origin,

  // After a tap, release only the selected modifiers carried by that output.
  selected_releases,
};

struct deferred_modifier_key_up_event_filter final {
  deferred_modifier_key_up_event_scope scope{deferred_modifier_key_up_event_scope::all};
  event_queue::output_press_ids release_ids;
  event_queue::output_press_ids protected_release_ids;
};

// Routes requests through the stages up to and including the current stage.
// Each stage owns its pending releases. The router protects presses needed
// by later stages and updates queues that an early release bypasses.
// Callbacks and queues refer weakly to live stages so delayed output can
// retain its routing without keeping the stages alive.
class pipeline_output_router final {
public:
  struct callbacks final {
    std::function<void(const event_queue::entry&,
                       event_queue::queue&,
                       const deferred_modifier_key_up_event_filter&,
                       bool is_current_stage)>
        post_deferred_modifier_key_up_events;
    std::function<void(const event_queue::entry&)> cancel_to_if_alone;
    std::function<void(event_queue::output_press_ids&)> collect_active_deferred_modifier_sources;
  };

  struct stage final {
    callbacks handlers;
    std::weak_ptr<event_queue::queue> output_queue;
  };

  explicit pipeline_output_router(std::vector<stage> stages)
      : stages_(std::move(stages)) {
  }

  explicit pipeline_output_router(callbacks handlers)
      : pipeline_output_router(std::vector<stage>{{.handlers = std::move(handlers)}}) {
  }

  void cancel_to_if_alone(const event_queue::entry& front_input_event) const {
    // Cancel synchronously, before a queued source key_up can emit to_if_alone.
    for (const auto& stage : stages_) {
      if (stage.handlers.cancel_to_if_alone) {
        stage.handlers.cancel_to_if_alone(front_input_event);
      }
    }
  }

  void post_deferred_modifier_key_up_events(const event_queue::entry& input,
                                            event_queue::queue& target_queue,
                                            const deferred_modifier_key_up_event_filter& filter = {}) const {
    for (std::size_t owner = 0; owner < stages_.size(); ++owner) {
      const auto& post_key_ups = stages_[owner].handlers.post_deferred_modifier_key_up_events;
      if (!post_key_ups) {
        continue;
      }

      auto routed_filter = filter;
      protect_downstream_presses(owner, routed_filter.protected_release_ids);

      // Post releases directly in the current stage, then apply their
      // modifier changes to every queue they would otherwise have passed.
      const auto first_new_entry = target_queue.get_entries().size();
      post_key_ups(input, target_queue, routed_filter, owner + 1 == stages_.size());

      const auto& entries = target_queue.get_entries();
      for (auto entry = first_new_entry; entry < entries.size(); ++entry) {
        apply_to_bypassed_queues(owner, entries[entry]);
      }
    }
  }

private:
  void protect_downstream_presses(std::size_t owner, event_queue::output_press_ids& ids) const {
    // A stage that consumed a modifier down must process its key_up. Leave
    // that release pending rather than bypassing the remap that owns it.
    for (auto downstream = owner + 1; downstream < stages_.size(); ++downstream) {
      if (const auto& collect = stages_[downstream].handlers.collect_active_deferred_modifier_sources) {
        collect(ids);
      }
    }

    // A modifier press can still be queued while an intermediate stage waits
    // for a simultaneous match. This includes generated Caps Lock state events.
    for (auto skipped = owner; skipped + 1 < stages_.size(); ++skipped) {
      if (auto queue = stages_[skipped].output_queue.lock()) {
        for (const auto& pending : queue->get_entries()) {
          const auto& id = pending.get_output_press_id();
          const bool pressed = pending.get_event().get_caps_lock_matching_modifier().value_or(
              pending.get_event_type() == event_type::key_down);
          if (pressed && pending.get_validity() == validity::valid &&
              event_queue::is_deferred_modifier_press(id)) {
            ids.insert(id);
          }
        }
      }
    }
  }

  void apply_to_bypassed_queues(std::size_t owner, const event_queue::entry& release) const {
    // The target queue already applied this entry when the owner posted it.
    for (auto skipped = owner; skipped + 1 < stages_.size(); ++skipped) {
      if (auto queue = stages_[skipped].output_queue.lock()) {
        queue->apply_modifier_state(release);
      }
    }
  }

  std::vector<stage> stages_;
};

} // namespace krbn::manipulator
