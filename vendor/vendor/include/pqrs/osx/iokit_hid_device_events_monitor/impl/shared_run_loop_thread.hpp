#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/thread_wait.hpp>
#include <utility>

namespace pqrs::osx::detail {
class iokit_hid_device_events_monitor_shared_run_loop_thread final {
public:
  class lease final {
  public:
    lease() = default;
    lease(const lease&) = delete;
    lease& operator=(const lease&) = delete;

    lease(lease&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)),
          thread_(std::move(other.thread_)) {
    }

    lease& operator=(lease&&) = delete;

    ~lease() {
      if (owner_) {
        thread_.reset();
        owner_->release();
      }
    }

    [[nodiscard]] explicit operator bool() const noexcept {
      return static_cast<bool>(thread_);
    }

    [[nodiscard]] const std::shared_ptr<cf::run_loop_thread>& thread() const noexcept {
      return thread_;
    }

  private:
    friend class iokit_hid_device_events_monitor_shared_run_loop_thread;

    lease(iokit_hid_device_events_monitor_shared_run_loop_thread& owner,
          std::shared_ptr<cf::run_loop_thread> thread)
        : owner_(&owner),
          thread_(std::move(thread)) {
    }

    iokit_hid_device_events_monitor_shared_run_loop_thread* owner_{nullptr};
    std::shared_ptr<cf::run_loop_thread> thread_;
  };

  [[nodiscard]] static iokit_hid_device_events_monitor_shared_run_loop_thread& instance() {
    static iokit_hid_device_events_monitor_shared_run_loop_thread value;
    return value;
  }

  ~iokit_hid_device_events_monitor_shared_run_loop_thread() {
    if (thread_ || active_states_) {
      std::abort();
    }
  }

  void initialize(cf::run_loop_thread::failure_policy failure_policy) {
    std::lock_guard lock(mutex_);
    if (thread_ || stopping_) {
      std::abort();
    }
    thread_ = std::make_shared<cf::run_loop_thread>(
        failure_policy,
        autorelease_pool::execute_with_autorelease_pool);
  }

  void terminate() {
    std::shared_ptr<cf::run_loop_thread> thread;
    {
      std::lock_guard lock(mutex_);
      if (!thread_ || stopping_) {
        std::abort();
      }
      thread = thread_;
      stopping_ = true;
    }
    if (CFRunLoopGetCurrent() == thread->get_run_loop()) {
      std::abort();
    }

    // Monitor destruction queues native cleanup. Wait for those blocks before
    // checking leases, so callers can terminate immediately after destruction.
    auto drained = make_thread_wait();
    thread->enqueue(^{ drained->notify(); });
    drained->wait_notice();

    {
      std::lock_guard lock(mutex_);
      if (active_states_ != 0) {
        std::abort();
      }
      thread_.reset();
    }
    thread->terminate();
    {
      std::lock_guard lock(mutex_);
      stopping_ = false;
    }
  }

  [[nodiscard]] lease acquire() {
    std::lock_guard lock(mutex_);
    if (!thread_ || stopping_) {
      return {};
    }
    ++active_states_;
    return lease(*this, thread_);
  }

private:
  void release() {
    std::lock_guard lock(mutex_);
    if (active_states_ == 0) {
      std::abort();
    }
    --active_states_;
  }

  mutable std::mutex mutex_;
  std::shared_ptr<cf::run_loop_thread> thread_;
  std::size_t active_states_{0};
  bool stopping_{false};
};
} // namespace pqrs::osx::detail
