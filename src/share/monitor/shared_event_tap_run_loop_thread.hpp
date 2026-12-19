#pragma once

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <utility>

namespace krbn {
// Keep one dedicated run loop across EventTap recreation. The process must
// terminate it after all monitors have released their leases.
class shared_event_tap_run_loop_thread final {
public:
  class scoped_manager final {
  public:
    explicit scoped_manager(pqrs::cf::run_loop_thread::failure_policy failure_policy) {
      shared_event_tap_run_loop_thread::instance().initialize(failure_policy);
    }

    ~scoped_manager() {
      shared_event_tap_run_loop_thread::instance().terminate();
    }

    scoped_manager(const scoped_manager&) = delete;
    scoped_manager& operator=(const scoped_manager&) = delete;
  };

  class lease final {
  public:
    lease(const lease&) = delete;
    lease& operator=(const lease&) = delete;

    lease(lease&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)),
          thread_(std::move(other.thread_)) {}

    ~lease() {
      if (owner_) {
        thread_.reset();
        owner_->release();
      }
    }

    [[nodiscard]] const std::shared_ptr<pqrs::cf::run_loop_thread>& thread() const noexcept {
      return thread_;
    }

  private:
    friend class shared_event_tap_run_loop_thread;

    lease(shared_event_tap_run_loop_thread& owner,
          std::shared_ptr<pqrs::cf::run_loop_thread> thread)
        : owner_(&owner), thread_(std::move(thread)) {}

    shared_event_tap_run_loop_thread* owner_;
    std::shared_ptr<pqrs::cf::run_loop_thread> thread_;
  };

  [[nodiscard]] static shared_event_tap_run_loop_thread& instance() {
    static shared_event_tap_run_loop_thread value;
    return value;
  }

  ~shared_event_tap_run_loop_thread() {
    if (thread_ || active_monitors_) {
      std::abort();
    }
  }

  void initialize(pqrs::cf::run_loop_thread::failure_policy failure_policy) {
    std::lock_guard lock(mutex_);
    if (thread_ || stopping_) {
      std::abort();
    }
    thread_ = std::make_shared<pqrs::cf::run_loop_thread>(
        failure_policy,
        pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  }

  void terminate() {
    std::shared_ptr<pqrs::cf::run_loop_thread> thread;
    {
      std::lock_guard lock(mutex_);
      if (!thread_ || active_monitors_ || stopping_) {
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
    if (!thread_ || stopping_) {
      std::abort();
    }
    ++active_monitors_;
    return lease(*this, thread_);
  }

private:
  shared_event_tap_run_loop_thread() = default;

  void release() {
    std::lock_guard lock(mutex_);
    if (!active_monitors_) {
      std::abort();
    }
    --active_monitors_;
  }

  std::mutex mutex_;
  std::shared_ptr<pqrs::cf::run_loop_thread> thread_;
  std::size_t active_monitors_{0};
  bool stopping_{false};
};
} // namespace krbn
