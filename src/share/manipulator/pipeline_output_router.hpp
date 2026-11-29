#pragma once

#include "event_queue.hpp"
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace krbn::manipulator {

struct deferred_modifier_key_up_event_filter;

// Sends deferred releases to the current stage and updates the upstream
// queues those events bypass. Callbacks and queues refer weakly to live stages
// so a delayed action can retain its routing after a manager goes away.
class pipeline_output_router final {
public:
  struct callbacks final {
    std::function<void(const event_queue::entry&,
                       event_queue::queue&,
                       const deferred_modifier_key_up_event_filter&,
                       bool is_current_stage)>
        post_deferred_modifier_key_up_events;
    std::function<void(const event_queue::entry&)> cancel_to_if_alone;
  };

  struct stage final {
    callbacks handlers;
    std::weak_ptr<event_queue::queue> output_queue;
  };

  explicit pipeline_output_router(std::vector<stage> stages)
      : stages_(std::move(stages)) {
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
                                            const deferred_modifier_key_up_event_filter& filter) const {
    for (std::size_t owner = 0; owner < stages_.size(); ++owner) {
      const auto& post_key_ups = stages_[owner].handlers.post_deferred_modifier_key_up_events;
      if (!post_key_ups) {
        continue;
      }

      const auto first_new_entry = target_queue.get_entries().size();
      post_key_ups(input, target_queue, filter, owner + 1 == stages_.size());

      // Post releases directly in the current stage, then apply their
      // modifier changes to every queue they would otherwise have passed.
      const auto& entries = target_queue.get_entries();
      for (auto entry = first_new_entry; entry < entries.size(); ++entry) {
        for (auto skipped = owner; skipped + 1 < stages_.size(); ++skipped) {
          if (auto queue = stages_[skipped].output_queue.lock()) {
            queue->apply_modifier_state(entries[entry]);
          }
        }
      }
    }
  }

private:
  std::vector<stage> stages_;
};

} // namespace krbn::manipulator
