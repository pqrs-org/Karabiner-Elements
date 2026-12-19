#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// The shared dispatcher can be used safely in a multi-threaded environment.

#include "../dispatcher.hpp"
#include <condition_variable>

namespace pqrs::dispatcher::extra::detail {
class shared_dispatcher final {
public:
  ~shared_dispatcher() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      shutting_down_ = true;
    }
    terminate();
  }

  void initialize(dispatcher::execution_wrapper execution_wrapper = {}) {
    std::unique_lock<std::mutex> lock(mutex_);

    // A callback on the old worker must not wait for its own termination.
    if (terminating_ && dispatcher_->dispatcher_thread()) {
      return;
    }
    cv_.wait(lock, [this] {
      return !terminating_;
    });

    if (shutting_down_) {
      return;
    }

    if (!dispatcher_) {
      auto time_source = std::make_shared<hardware_time_source>();
      auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source,
                                                                       std::move(execution_wrapper));
      time_source_ = std::move(time_source);
      dispatcher_ = std::move(dispatcher);
    }
  }

  void terminate() {
    std::unique_lock<std::mutex> lock(mutex_);

    if (terminating_ && dispatcher_->dispatcher_thread()) {
      return;
    }
    cv_.wait(lock, [this] {
      return !terminating_;
    });

    if (dispatcher_) {
      terminating_ = true;
      auto dispatcher = dispatcher_;
      lock.unlock();
      dispatcher->terminate();
      lock.lock();
      dispatcher_.reset();
      time_source_.reset();
      terminating_ = false;
      lock.unlock();
      cv_.notify_all();
      return;
    }
  }

  [[nodiscard]] std::shared_ptr<dispatcher> get_dispatcher() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return dispatcher_;
  }

  [[nodiscard]] static shared_dispatcher& instance() {
    static auto holder = [] {
      // Pending callbacks can own object IDs. Keep the registry alive
      // through the holder's destructor, which can release those callbacks.
      (void)pqrs::dispatcher::detail::active_object_id_count();
      return shared_dispatcher{};
    }();
    return holder;
  }

private:
  std::shared_ptr<time_source> time_source_;
  std::shared_ptr<dispatcher> dispatcher_;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool terminating_{false};
  bool shutting_down_{false};
};

} // namespace pqrs::dispatcher::extra::detail

namespace pqrs::dispatcher::extra {
inline void initialize_shared_dispatcher(dispatcher::execution_wrapper execution_wrapper = {}) {
  detail::shared_dispatcher::instance().initialize(std::move(execution_wrapper));
}

inline void terminate_shared_dispatcher() {
  detail::shared_dispatcher::instance().terminate();
}

[[nodiscard]] inline std::shared_ptr<dispatcher> get_shared_dispatcher() {
  return detail::shared_dispatcher::instance().get_dispatcher();
}
} // namespace pqrs::dispatcher::extra
