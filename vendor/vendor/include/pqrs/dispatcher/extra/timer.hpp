#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::dispatcher::extra::timer` can be used safely in a multi-threaded environment.

#include "../dispatcher_client.hpp"
#include <atomic>
#include <utility>

namespace pqrs::dispatcher::extra {

// Usage Note:
//
// We must not destroy a timer before dispatcher_client is detached.
// (It causes that dispatcher might access the released timer.)
// timer calls `abort` if you destroy timer while
// dispatcher_client is attached in order to avoid the above case.

class timer final {
public:
  timer(dispatcher_client& client) noexcept
      : client_(client) {
  }

  ~timer() {
    if (client_.attached()) {
      // Do not release timer before `client_` is detached.
      abort();
    }
  }

  // First, `function` is called once, and then `function` is called every interval specified by `interval`.
  // An empty function or a zero or negative interval stops the timer.
  void start(std::function<void()> function,
             duration interval) {
    if (!function || interval <= duration::zero()) {
      stop();
      return;
    }

    enabled_ = client_.enqueue_to_dispatcher([this, function = std::move(function), interval] mutable {
      // The old callback can own the timer. Release it after the update.
      auto previous_function = std::exchange(function_, std::move(function));
      ++current_function_id_;
      interval_ = interval;

      call_function(current_function_id_, callback_kind::initial);
    });
  }

  void stop() {
    enabled_ = false;

    client_.enqueue_to_dispatcher([this] {
      // The old callback can own the timer. Release it after the update.
      auto previous_function = std::exchange(function_, nullptr);
      ++current_function_id_;
      interval_ = duration::zero();
    });
  }

  [[nodiscard]] bool enabled() const {
    // `enabled_` represents the last requested state from the caller thread.
    return enabled_;
  }

  // Update the interval on the dispatcher. Once the change is processed,
  // pending periodic callbacks from the old interval are canceled and the
  // next tick is scheduled using the new interval. The initial callback
  // queued by start() still runs.
  //
  // Special cases:
  // - A zero or negative interval stops the timer.
  // - If `interval` is same as the current interval, this method does nothing.
  // - While stopped, a positive interval is stored without scheduling callbacks.
  //   A subsequent `start` uses the interval passed to it.
  void set_interval(duration interval) {
    if (interval <= duration::zero()) {
      stop();
    } else {
      if (!client_.enqueue_to_dispatcher([this, interval] {
            if (interval_ == interval) {
              return;
            }

            ++current_function_id_;
            interval_ = interval;

            if (function_ && !enqueue(current_function_id_)) {
              enabled_ = false;
            }
          })) {
        enabled_ = false;
      }
    }
  }

private:
  enum class callback_kind {
    initial,
    periodic,
  };

  // This method is executed in the dispatcher thread.
  void call_function(int function_id, callback_kind kind) {
    if (current_function_id_ != function_id || !function_) {
      return;
    }

    // Run the callback separately so it can destroy the timer safely.
    if (!client_.enqueue_to_dispatcher([this, function = function_, function_id, kind] {
          if (kind == callback_kind::initial || current_function_id_ == function_id) {
            function();
          }
        })) {
      enabled_ = false;
      return;
    }

    if (!enqueue(function_id)) {
      enabled_ = false;
    }
  }

  bool enqueue(int function_id) {
    return client_.enqueue_to_dispatcher(
        [this, function_id] {
          call_function(function_id, callback_kind::periodic);
        },
        client_.when_now() + interval_);
  }

  dispatcher_client& client_;
  int current_function_id_{0};
  std::function<void()> function_;
  duration interval_{duration::zero()};

  std::atomic<bool> enabled_{false};
};
} // namespace pqrs::dispatcher::extra
