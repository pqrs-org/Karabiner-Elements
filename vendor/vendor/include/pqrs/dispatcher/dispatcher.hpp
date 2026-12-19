#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::dispatcher::dispatcher` can be used safely in a multi-threaded environment.

#include "detail/object_id.hpp"
#include "time_source.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pqrs::dispatcher {
class dispatcher_client;
namespace detail {
class dispatcher_test_access;
}

class dispatcher final {
  friend class dispatcher_client;
  friend class detail::dispatcher_test_access;

public:
  // `execution_wrapper` must invoke the supplied function exactly once,
  // synchronously, and return after the function has finished. Violations abort.
  using execution_wrapper = std::function<void(const std::function<void()>&)>;

  dispatcher(const dispatcher&) = delete;
  dispatcher& operator=(const dispatcher&) = delete;

  explicit dispatcher(std::weak_ptr<time_source> weak_time_source)
      : dispatcher(std::move(weak_time_source), {}) {
  }

  dispatcher(std::weak_ptr<time_source> weak_time_source,
             execution_wrapper execution_wrapper)
      : weak_time_source_(std::move(weak_time_source)),
        execution_wrapper_(std::move(execution_wrapper)) {
  }

  ~dispatcher() noexcept {
    if (worker_thread_.joinable()) {
      terminate();
    }

    // Release captures before destroying the state they may call back into.
    decltype(queue_) canceled_entries;
    canceled_entries.swap(queue_);
    canceled_entries.clear();
    execution_wrapper_ = nullptr;
  }

  [[nodiscard]] bool dispatcher_thread() const noexcept {
    return current_dispatcher_ == this;
  }

  // All attached objects must be detached before termination. Pending
  // ordinary tasks are canceled, and accepted cleanup runs before the worker exits.
  void terminate() {
    if (dispatcher_thread() || cleanup_detach_reservation::active_for(this)) {
      // Neither the worker nor a cleanup detach can wait for itself to finish.
      abort();
    }

    std::lock_guard<std::mutex> termination_lock(termination_mutex_);

    if (worker_thread_.joinable()) {
      {
        std::unique_lock<std::mutex> lock(mutex_);

        // An attached object could no longer run its cleanup on the worker.
        // A detach that already removed its ID may still be running cleanup.
        if (!object_ids_.empty()) {
          abort();
        }
        state_ = state::stopping;
        pending_cleanup_detaches_cv_.wait(lock, [this] {
          return pending_cleanup_detaches_ == 0;
        });
        state_ = state::stopped;
      }

      cv_.notify_all();
      worker_thread_.join();
    }
  }

  void invoke() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++time_update_count_;
    }
    cv_.notify_all();
  }

  static constexpr time_point when_immediately() noexcept {
    return time_point(duration(1));
  }

private:
  std::shared_ptr<time_source> lock_weak_time_source() const {
    return weak_time_source_.lock();
  }

  enum class state {
    running,
    stopping,
    stopped,
  };

  bool attach(const detail::object_id& object_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (state_ != state::running) {
      return false;
    }

    object_ids_.insert(object_id.get());
    return true;
  }

  class cleanup_detach_reservation final {
  public:
    explicit cleanup_detach_reservation(dispatcher& dispatcher) noexcept
        : dispatcher_(dispatcher) {
    }

    cleanup_detach_reservation(const cleanup_detach_reservation&) = delete;
    cleanup_detach_reservation& operator=(const cleanup_detach_reservation&) = delete;

    ~cleanup_detach_reservation() {
      if (active_) {
        if (current_ != this) {
          abort();
        }
        current_ = previous_;
        dispatcher_.finish_cleanup_detach();
      }
    }

    void activate() noexcept {
      previous_ = current_;
      current_ = this;
      active_ = true;
    }

    [[nodiscard]] static bool active_for(const dispatcher* dispatcher) noexcept {
      for (auto current = current_; current; current = current->previous_) {
        if (&current->dispatcher_ == dispatcher) {
          return true;
        }
      }
      return false;
    }

  private:
    dispatcher& dispatcher_;
    cleanup_detach_reservation* previous_{nullptr};
    bool active_{false};
    inline static thread_local cleanup_detach_reservation* current_{nullptr};
  };

  // Returns false if the ID is no longer attached. That result does not wait
  // for another detach of the same ID or for its running callback to finish.
  bool detach(const detail::object_id& object_id) {
    return detach_impl(object_id, nullptr);
  }

  bool detach_impl(const detail::object_id& object_id,
                   cleanup_detach_reservation* reservation) {
    // Erase `object_id` from object_ids_ if exists.

    const auto id = object_id.get();
    std::vector<std::unique_ptr<entry>> canceled_entries;

    {
      std::lock_guard<std::mutex> lock(mutex_);

      if (!object_ids_.contains(id)) {
        return false;
      }

      canceled_entries.reserve(queue_.size());
      if (reservation) {
        reservation->activate();
        ++pending_cleanup_detaches_;
      }
      object_ids_.erase(id);

      std::erase_if(queue_, [&](auto& e) {
        if (e->object_id_value != id) {
          return false;
        }
        canceled_entries.push_back(std::move(e));
        return true;
      });
    }

    // Captured objects may call back into the dispatcher when destroyed.
    canceled_entries.clear();

    if (!dispatcher_thread()) {
      // Wait the running function if the running function is owned by object_id.

      std::unique_lock<std::mutex> lock(mutex_);

      running_function_object_id_cv_.wait(lock, [this, id] {
        return running_function_object_id_ != id;
      });
    }

    return true;
  }

  // Note:
  // - Returns true if the object was detached and `function` finished.
  //   Returns false if the object was already detached.
  //   An already detached result does not wait for another detach to finish.
  // - Exceptions from cleanup propagate to the caller of detach.
  // - An empty function detaches without running cleanup.
  // - Do not wait (thread::join, etc.) in `function` in order to avoid a deadlock.
  // - If `detach` is called from the dispatcher thread, `function` is executed inline.
  //   Termination waits for an accepted detach to finish preparing cleanup.
  bool detach(const detail::object_id& object_id,
              std::function<void()> function) {
    if (!function) {
      return detach(object_id);
    }

    cleanup_detach_reservation reservation(*this);
    if (!detach_impl(object_id, &reservation)) {
      return false;
    }

    if (dispatcher_thread()) {
      function();
      return true;
    }

    auto completion = std::make_shared<std::promise<void>>();
    auto result = completion->get_future();
    auto cleanup = std::make_unique<entry>(
        std::nullopt,
        [completion, function = std::move(function)]() mutable {
          try {
            function();
          } catch (...) {
            auto exception = std::current_exception();
            function = nullptr;
            completion->set_exception(exception);
            return;
          }
          // Release cleanup captures before waking the detaching thread.
          function = nullptr;
          completion->set_value();
        });

    {
      std::lock_guard<std::mutex> lock(mutex_);
      cleanup_queue_.push_back(std::move(cleanup));
    }

    cv_.notify_all();
    result.get();
    return true;
  }

  void finish_cleanup_detach() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      --pending_cleanup_detaches_;
    }
    pending_cleanup_detaches_cv_.notify_all();
  }

  [[nodiscard]] bool attached(const detail::object_id& object_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    return object_ids_.contains(object_id.get());
  }

  // Note:
  // - Returns false if `function` is empty, the dispatcher is terminating or
  //   already terminated, or `object_id` is not attached.
  // - Do not wait (thread::join, etc.) in `function` in order to avoid a deadlock.
  bool enqueue(const detail::object_id& object_id,
               std::function<void()> function,
               time_point when = when_immediately()) {
    if (!function) {
      return false;
    }

    auto id = object_id.get();
    std::unique_ptr<entry> new_entry;

    {
      std::lock_guard<std::mutex> lock(mutex_);

      if (state_ != state::running || !object_ids_.contains(id)) {
        return false;
      }

      new_entry = std::make_unique<entry>(id, std::move(function), when);
      auto it = std::ranges::upper_bound(
          queue_,
          when,
          std::less<>{},
          [](const auto& e) {
            return e->when;
          });
      queue_.insert(it, std::move(new_entry));
    }

    cv_.notify_all();
    return true;
  }

  struct entry final {
    std::optional<uint64_t> object_id_value;
    std::function<void()> function;
    time_point when{};
  };

  void run_worker() {
    while (true) {
      std::unique_ptr<entry> e;

      {
        std::unique_lock<std::mutex> lock(mutex_);

        cv_.wait(lock, [this] {
          return state_ == state::stopped || !cleanup_queue_.empty() || !queue_.empty();
        });

        // Accepted cleanup functions must finish before terminate joins the worker.
        if (!cleanup_queue_.empty()) {
          e = std::move(cleanup_queue_.front());
          cleanup_queue_.pop_front();
        } else if (state_ == state::stopped) {
          break;
        } else {
          // A custom time source can call back into the dispatcher.
          const auto time_update_count = time_update_count_;
          lock.unlock();
          auto now = when_immediately();
          if (auto s = lock_weak_time_source()) {
            now = std::max(now, s->now());
          }
          lock.lock();

          // Recheck shutdown and queue state after sampling the clock. An
          // invoke during the sample can also make the sampled time stale.
          if (state_ == state::stopped || !cleanup_queue_.empty() || queue_.empty() ||
              time_update_count_ != time_update_count) {
            continue;
          }
          auto when = queue_.front()->when;
          if (now < when) {
            cv_.wait_for(lock, when - now);
            continue;
          }
          e = std::move(queue_.front());
          queue_.pop_front();
        }
        // Publish the running ID before releasing the lock used by detach.
        running_function_object_id_ = e->object_id_value;
      }

      const auto call_function = [this, &e] {
        try {
          bool should_call = true;
          if (e->object_id_value) {
            std::lock_guard<std::mutex> lock(mutex_);
            should_call = object_ids_.contains(*e->object_id_value);
          }
          if (should_call) {
            e->function();
          }
        } catch (...) {
          // Release captures inside execution_wrapper before propagating.
          e.reset();
          throw;
        }

        // Release captures inside execution_wrapper, even for canceled work.
        e.reset();
      };

      if (execution_wrapper_) {
        enum class wrapper_call_state {
          not_called,
          running,
          completed,
        };
        auto state = std::make_shared<std::atomic<wrapper_call_state>>(wrapper_call_state::not_called);
        const auto checked_call_function = [state, &call_function] {
          auto expected = wrapper_call_state::not_called;
          if (!state->compare_exchange_strong(expected, wrapper_call_state::running)) {
            abort();
          }

          try {
            call_function();
          } catch (...) {
            state->store(wrapper_call_state::completed);
            throw;
          }
          state->store(wrapper_call_state::completed);
        };

        execution_wrapper_(checked_call_function);
        if (state->load() != wrapper_call_state::completed) {
          abort();
        }
      } else {
        call_function();
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        running_function_object_id_.reset();
      }
      running_function_object_id_cv_.notify_all();
    }
  }

  const std::weak_ptr<time_source> weak_time_source_;

  // Each thread has its own copy, initially null. A worker sets its copy once
  // before entering run_worker() and clears it when the loop exits, even if
  // the dispatcher instance is still alive. Other threads keep a null copy.
  //
  // With two dispatcher instances A and B:
  //
  // Calling thread | current_dispatcher_ | A.dispatcher_thread() | B.dispatcher_thread()
  // ---------------|---------------------|-----------------------|----------------------
  // Main thread    | nullptr             | false                 | false
  // A's worker     | &A                  | true                  | false
  // B's worker     | &B                  | false                 | true
  inline static thread_local const dispatcher* current_dispatcher_{nullptr};

  std::deque<std::unique_ptr<entry>> queue_;
  std::deque<std::unique_ptr<entry>> cleanup_queue_;
  state state_{state::running};
  uint64_t time_update_count_{0};

  // Protects both queues, registered IDs, the running ID, and wakeup state.
  std::mutex mutex_;

  std::condition_variable cv_;
  size_t pending_cleanup_detaches_{0};
  std::condition_variable pending_cleanup_detaches_cv_;

  std::unordered_set<uint64_t> object_ids_;

  std::optional<uint64_t> running_function_object_id_;
  std::condition_variable running_function_object_id_cv_;

  // This member must be initialized before worker_thread_ starts.
  execution_wrapper execution_wrapper_;

  // Serializes joining the worker without holding its queue mutex.
  std::mutex termination_mutex_;

  // Start the worker after all members it uses have been initialized.
  std::thread worker_thread_{[this] {
    current_dispatcher_ = this;
    run_worker();
    current_dispatcher_ = nullptr;
  }};
};
} // namespace pqrs::dispatcher
