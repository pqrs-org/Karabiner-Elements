#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <mutex>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <utility>
#include <vector>

namespace pqrs::signal_slot {
// Owns subscriptions as a group. Reset and destruction disable all
// subscriptions before waiting for their callbacks and destroying their captures.
// They also wait for teardown from earlier resets before returning.
// Calling reset or destruction from a callback or its handler's destruction
// calls std::abort().
class scoped_connections final {
public:
  scoped_connections() = default;
  scoped_connections(const scoped_connections&) = delete;
  scoped_connections& operator=(const scoped_connections&) = delete;

  ~scoped_connections() {
    {
      std::lock_guard lock(mutex_);
      closing_ = true;
    }
    reset();
  }

  void add(scoped_connection subscription) {
    std::lock_guard lock(mutex_);
    if (!closing_) {
      subscriptions_.push_back(std::move(subscription));
    }
  }

  void reset() noexcept {
    reset_batch batch;
    {
      std::lock_guard lock(mutex_);
      abort_if_active_on_this_thread(subscriptions_);
      for (auto pending = first_pending_; pending; pending = pending->next) {
        abort_if_active_on_this_thread(pending->subscriptions);
      }
      batch.subscriptions.swap(subscriptions_);
      // Disable the batch under the group lock so a later reset cannot destroy
      // captures that emit these signals while the slots are still enabled.
      for (const auto& subscription : batch.subscriptions) {
        subscription.disable();
      }
      // Keep detached connections visible to callers checking for self-reset.
      if (last_pending_) {
        last_pending_->next = &batch;
      } else {
        first_pending_ = &batch;
        batch.can_finish.store(true);
      }
      last_pending_ = &batch;
    }

    for (const auto& subscription : batch.subscriptions) {
      subscription.unsafe_disconnect();
    }
    for (auto& subscription : batch.subscriptions) {
      subscription.reset();
    }

    // Retire batches in order so a reset also waits for all earlier teardowns.
    batch.can_finish.wait(false);
    std::lock_guard lock(mutex_);
    first_pending_ = batch.next;
    if (first_pending_) {
      first_pending_->can_finish.store(true);
      first_pending_->can_finish.notify_one();
    } else {
      last_pending_ = nullptr;
    }
  }

private:
  struct reset_batch final {
    std::vector<scoped_connection> subscriptions;
    std::atomic<bool> can_finish{false};
    reset_batch* next{nullptr};
  };

  static void abort_if_active_on_this_thread(const std::vector<scoped_connection>& subscriptions) noexcept {
    for (const auto& subscription : subscriptions) {
      subscription.abort_if_active_on_this_thread();
    }
  }

  std::mutex mutex_;
  std::vector<scoped_connection> subscriptions_;
  reset_batch* first_pending_{nullptr};
  reset_batch* last_pending_{nullptr};
  bool closing_{false};
};
} // namespace pqrs::signal_slot
