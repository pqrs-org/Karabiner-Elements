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
#include <utility>

namespace pqrs::osx::detail {
class iokit_service_monitor_shared_run_loop_thread final {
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
    friend class iokit_service_monitor_shared_run_loop_thread;

    lease(iokit_service_monitor_shared_run_loop_thread& owner,
          std::shared_ptr<cf::run_loop_thread> thread)
        : owner_(&owner),
          thread_(std::move(thread)) {
    }

    iokit_service_monitor_shared_run_loop_thread* owner_{nullptr};
    std::shared_ptr<cf::run_loop_thread> thread_;
  };

  [[nodiscard]] static iokit_service_monitor_shared_run_loop_thread& instance() {
    static iokit_service_monitor_shared_run_loop_thread value;
    return value;
  }

  ~iokit_service_monitor_shared_run_loop_thread() {
    // The caller must terminate the worker before process-wide state is torn down.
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
      if (!thread_ || active_states_ != 0) {
        std::abort();
      }
      if (stopping_) {
        std::abort();
      }
      thread = std::exchange(thread_, {});
      stopping_ = true;
    }
    if (CFRunLoopGetCurrent() == thread->get_run_loop()) {
      std::abort();
    }
    thread->terminate();
    {
      std::lock_guard lock(mutex_);
      stopping_ = false;
    }
  }

  [[nodiscard]] lease acquire() {
    std::lock_guard lock(mutex_);
    if (!thread_) {
      return {};
    }
    ++active_states_;
    return lease(*this, thread_);
  }

  // Used by the library's native-thread tests.
  [[nodiscard]] std::shared_ptr<cf::run_loop_thread> get() const {
    std::lock_guard lock(mutex_);
    return thread_;
  }

private:
  void release() {
    std::lock_guard lock(mutex_);
    --active_states_;
  }

  mutable std::mutex mutex_;
  std::shared_ptr<cf::run_loop_thread> thread_;
  std::size_t active_states_{0};
  bool stopping_{false};
};
} // namespace pqrs::osx::detail
