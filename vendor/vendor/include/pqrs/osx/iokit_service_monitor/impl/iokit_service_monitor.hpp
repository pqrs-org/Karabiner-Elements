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
    CFDictionaryRef _Nullable matching_dictionary) {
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
      new iokit_service_monitor(std::move(weak_dispatcher), std::move(run_loop_lease), std::move(snapshot)));
  if (!monitor->dispatcher_state_->available()) {
    return nullptr;
  }
  return monitor;
}

inline iokit_service_monitor::iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                                    detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease,
                                                    cf::cf_ptr<CFDictionaryRef> matching_dictionary)
    : dispatcher_state_(std::make_shared<dispatcher_state>(std::move(weak_dispatcher), *matching_dictionary)),
      run_loop_state_(std::make_shared<run_loop_state>(std::move(run_loop_lease), *matching_dictionary, dispatcher_state_)) {
}

inline iokit_service_monitor::~iokit_service_monitor() {
  if (dispatcher_state_->abandon()) {
    auto state = run_loop_state_;
    if (CFRunLoopGetCurrent() == state->run_loop_thread().get_run_loop()) {
      state->dispose();
      return;
    }

    struct completion_state final {
      std::mutex mutex;
      std::condition_variable condition;
      bool disposed{false};
    } completion;
    auto* done = &completion;
    state->run_loop_thread().enqueue(^{
      state->dispose();
      {
        std::lock_guard lock(done->mutex);
        done->disposed = true;
      }
      done->condition.notify_one();
    });
    std::unique_lock lock(completion.mutex);
    completion.condition.wait(lock, [&] {
      return completion.disposed;
    });
  }
}

inline signal_slot::scoped_connection iokit_service_monitor::connect(const handlers& callbacks) {
  return connect(handlers(callbacks));
}

inline signal_slot::scoped_connection iokit_service_monitor::connect(handlers&& callbacks) {
  return dispatcher_state_->connect(callbacks);
}

inline void iokit_service_monitor::async_start(const start_completion_handler& completion) {
  async_start(start_completion_handler(completion));
}

inline void iokit_service_monitor::async_start(start_completion_handler&& completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(completion, [state](auto handler) {
    state->run_loop_thread().enqueue(^{
      state->start(handler);
    });
  });
}

inline void iokit_service_monitor::async_stop(const stop_completion_handler& completion) {
  async_stop(stop_completion_handler(completion));
}

inline void iokit_service_monitor::async_stop(stop_completion_handler&& completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(completion, [state](auto handler) {
    state->run_loop_thread().enqueue(^{
      state->stop(handler);
    });
  });
}

inline void iokit_service_monitor::async_shutdown(const shutdown_completion_handler& completion) {
  async_shutdown(shutdown_completion_handler(completion));
}

inline void iokit_service_monitor::async_shutdown(shutdown_completion_handler&& completion) {
  auto state = run_loop_state_;
  if (dispatcher_state_->begin_shutdown(completion)) {
    state->run_loop_thread().enqueue(^{
      state->shutdown();
    });
  }
}
} // namespace pqrs::osx
