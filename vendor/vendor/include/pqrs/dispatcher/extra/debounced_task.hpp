#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::dispatcher::extra::debounced_task` can be used safely in a multi-threaded environment.

#include "../dispatcher_client.hpp"
#include <cstdint>
#include <functional>
#include <utility>

namespace pqrs::dispatcher::extra {

// Usage Note:
//
// We must not destroy a debounced_task before dispatcher_client is detached.
// (It causes that dispatcher might access the released debounced_task.)
// debounced_task calls `abort` if you destroy debounced_task while
// dispatcher_client is attached in order to avoid the above case.

class debounced_task final {
public:
  explicit debounced_task(dispatcher_client& client) noexcept
      : client_(client) {
  }

  ~debounced_task() {
    if (client_.attached()) {
      // Do not release debounced_task before `client_` is detached.
      abort();
    }
  }

  // An empty function cancels pending work and returns whether cancellation
  // was accepted by the dispatcher.
  bool debounce_at(std::function<void()> function,
                   time_point when) {
    if (!function) {
      return enqueue_cancel();
    }

    return client_.enqueue_to_dispatcher([this, function = std::move(function), when] mutable {
      // Release the old callback after updating state and scheduling the new one.
      // Its captures may destroy the owner.
      auto previous_function = std::exchange(function_, std::move(function));
      auto generation = ++generation_;

      auto scheduled = client_.enqueue_to_dispatcher(
          [this, generation] {
            if (generation_ != generation) {
              return;
            }

            // The callback may destroy the owner. Do not access members after it.
            auto function = std::exchange(function_, nullptr);
            function();
          },
          when);
      if (!scheduled) {
        // Detach can reject the delayed callback after accepting this update.
        // Release its captures even if no deadline will be reached.
        auto rejected_function = std::exchange(function_, nullptr);
      }
    });
  }

  bool debounce_after(std::function<void()> function,
                      duration delay) {
    if (!function) {
      return enqueue_cancel();
    }

    return debounce_at(std::move(function), client_.when_now() + delay);
  }

  void cancel() {
    enqueue_cancel();
  }

private:
  bool enqueue_cancel() {
    return client_.enqueue_to_dispatcher([this] {
      auto previous_function = std::exchange(function_, nullptr);
      ++generation_;
    });
  }

  dispatcher_client& client_;
  uint64_t generation_{0};
  std::function<void()> function_;
};
} // namespace pqrs::dispatcher::extra
