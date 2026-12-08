#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <pqrs/osx/iokit_hid_device_events_monitor/impl/delivery.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor/impl/run_loop_state.hpp>

namespace pqrs::osx {
inline iokit_hid_device_events_monitor::iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                                                        not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                                                        IOHIDDeviceRef device)
    : iokit_hid_device_events_monitor(std::move(dispatcher), std::move(run_loop_thread), device, parameters{}) {
}

inline iokit_hid_device_events_monitor::iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                                                        not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                                                        IOHIDDeviceRef device,
                                                                        const parameters& parameters)
    : delivery_(std::make_shared<delivery>(std::move(dispatcher))),
      run_loop_state_(std::make_shared<run_loop_state>(std::move(run_loop_thread), device, parameters, delivery_)) {
  run_loop_state_->register_device();
}

inline iokit_hid_device_events_monitor::~iokit_hid_device_events_monitor() {
  run_loop_state_->dispose();
}

inline signal_slot::scoped_connection iokit_hid_device_events_monitor::connect(const handlers& callbacks) {
  auto weak = std::weak_ptr(delivery_);
  auto copy = callbacks;
  if (auto state = weak.lock()) {
    return state->connect(copy);
  }
  return {};
}

inline signal_slot::scoped_connection iokit_hid_device_events_monitor::connect(handlers&& callbacks) {
  auto state = delivery_;
  return state->connect(callbacks);
}

inline iokit_hid_device_events_monitor::submission_status iokit_hid_device_events_monitor::async_start(IOOptionBits options,
                                                                                                       std::chrono::milliseconds retry_interval,
                                                                                                       completion_handler completion) {
  return run_loop_state_->submit(start_request{options, retry_interval}, std::move(completion));
}

inline iokit_hid_device_events_monitor::submission_status iokit_hid_device_events_monitor::async_stop(completion_handler completion) {
  return run_loop_state_->submit(stop_request{}, std::move(completion));
}

inline iokit_hid_device_events_monitor::submission_status iokit_hid_device_events_monitor::async_stop_when(std::function<bool()> can_close,
                                                                                                           completion_handler completion) {
  return run_loop_state_->submit(stop_request{std::move(can_close)}, std::move(completion));
}

inline void iokit_hid_device_events_monitor::async_reevaluate_stop() {
  run_loop_state_->reevaluate_stop();
}

inline iokit_hid_device_events_monitor::submission_status iokit_hid_device_events_monitor::async_shutdown(completion_handler completion) {
  return run_loop_state_->submit(stop_request{.shutdown = true}, std::move(completion));
}

inline bool iokit_hid_device_events_monitor::seized() const noexcept {
  return delivery_->seized;
}

inline bool iokit_hid_device_events_monitor::dispatcher_thread() const {
  return delivery_->dispatcher_thread();
}
} // namespace pqrs::osx
