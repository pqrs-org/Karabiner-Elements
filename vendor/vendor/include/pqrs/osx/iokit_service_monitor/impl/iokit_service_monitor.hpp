#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <CoreFoundation/CFPropertyList.h>
#include <condition_variable>
#include <mutex>
#include <pqrs/osx/iokit_service_monitor/impl/dispatcher_state.hpp>
#include <pqrs/osx/iokit_service_monitor/impl/run_loop_state.hpp>

namespace pqrs::osx {
inline void iokit_service_monitor::initialize_shared_run_loop_thread(cf::run_loop_thread::failure_policy failure_policy) {
  detail::iokit_service_monitor_shared_run_loop_thread::instance().initialize(failure_policy);
}

inline void iokit_service_monitor::terminate_shared_run_loop_thread() {
  detail::iokit_service_monitor_shared_run_loop_thread::instance().terminate();
}

inline std::unique_ptr<iokit_service_monitor> iokit_service_monitor::make(
    std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
    CFDictionaryRef _Nullable matching_dictionary,
    handlers callbacks) {
  if (!matching_dictionary ||
      !CFPropertyListIsValid(matching_dictionary, kCFPropertyListBinaryFormat_v1_0)) {
    return nullptr;
  }

  auto snapshot = cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(
      CFPropertyListCreateDeepCopy(kCFAllocatorDefault, matching_dictionary, kCFPropertyListImmutable)));
  if (!snapshot) {
    return nullptr;
  }

  auto run_loop_lease = detail::iokit_service_monitor_shared_run_loop_thread::instance().acquire();
  if (!run_loop_lease) {
    return nullptr;
  }

  auto monitor = std::unique_ptr<iokit_service_monitor>(
      new iokit_service_monitor(std::move(weak_dispatcher), std::move(run_loop_lease), std::move(snapshot), std::move(callbacks)));
  if (!monitor->dispatcher_state_->attached()) {
    return nullptr;
  }
  auto state = monitor->run_loop_state_.get();
  state->run_loop_thread().enqueue(^{ state->start(); });
  return monitor;
}

inline iokit_service_monitor::iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                                    detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease,
                                                    cf::cf_ptr<CFDictionaryRef> matching_dictionary,
                                                    handlers callbacks)
    : dispatcher_state_(std::make_unique<dispatcher_state>(std::move(weak_dispatcher), *matching_dictionary, std::move(callbacks))),
      run_loop_state_(std::make_unique<run_loop_state>(std::move(run_loop_lease), *matching_dictionary, *dispatcher_state_)) {
}

inline iokit_service_monitor::~iokit_service_monitor() {
  dispatcher_state_->abort_if_in_notification_callback();
  auto state = run_loop_state_.get();
  if (CFRunLoopGetCurrent() == state->run_loop_thread().get_run_loop()) {
    std::abort();
  }
  dispatcher_state_->active_ = false;

  struct completion_state final {
    std::mutex mutex;
    std::condition_variable condition;
    bool done{false};
  };
  completion_state completion;
  // The wait below keeps completion alive until the block is done with it.
  auto completion_ptr = &completion;
  state->run_loop_thread().enqueue(^{
    state->dispose();
    {
      std::lock_guard lock(completion_ptr->mutex);
      completion_ptr->done = true;
      completion_ptr->condition.notify_one();
    }
  });
  std::unique_lock lock(completion.mutex);
  completion.condition.wait(lock, [&] {
    return completion.done;
  });
}
} // namespace pqrs::osx
