#pragma once

#include "../types.hpp"
#include "base.hpp"

namespace krbn::manipulator::manipulators {
class nop final : public base {
public:
  ~nop() override {
  }

  manipulate_result manipulate(event_queue::entry& front_input_event,
                               const event_queue::queue& input_event_queue,
                               std::shared_ptr<event_queue::queue> output_event_queue,
                               absolute_time_point now,
                               pipeline_output_state&,
                               std::shared_ptr<const pipeline_output_router> output_router = nullptr) override {
    return manipulate_result::passed;
  }

  bool needs_virtual_hid_pointing() const override {
    return false;
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const override {
    return false;
  }
};
} // namespace krbn::manipulator::manipulators
