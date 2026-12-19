#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <cstdlib>
#include <memory>
#include <mutex>
#include <pqrs/signal_slot/detail/connection_state.hpp>
#include <utility>

namespace pqrs::signal_slot {
template <typename Signature>
class signal;

// Destruction and reset disconnect the subscription, wait for its callback
// to finish, and destroy the handler and its captures before returning.
// Calling either from that callback or its handler's destruction calls
// std::abort(). Avoid circular waits involving callbacks or capture destructors.
// Destroy or reset the connection before destroying objects the callback borrows.
class scoped_connection final {
public:
  scoped_connection() noexcept = default;

  scoped_connection(scoped_connection&& other) noexcept
      : subscription_(other.take_subscription()) {
  }

  // The incoming subscription can already receive callbacks while this handle
  // still refers to the outgoing subscription during teardown. An incoming
  // callback can use this handle to disconnect itself only after assignment
  // completes.
  scoped_connection& operator=(scoped_connection&& other) noexcept {
    if (this != &other) {
      replace(other.take_subscription());
    }
    return *this;
  }

  ~scoped_connection() {
    disconnect_and_wait(snapshot());
  }

  [[nodiscard]] bool connected() const noexcept {
    const auto current = snapshot();
    return current.lifetime && current.lifetime->connected();
  }

  // Normally, let the destructor disconnect and wait for the callback.
  // This does not wait for callback completion and can be called from the
  // callback itself. A selected callback may still run.
  // The handler and its captures may be destroyed synchronously on the calling
  // thread. Release any locks their destructors may need before calling this.
  // Before destroying those objects, reset or destroy this connection from
  // outside its callback.
  void unsafe_disconnect() const noexcept {
    const auto current = snapshot();
    if (auto state = current.state.lock()) {
      state->disconnect();
    }
  }

  void reset() noexcept {
    replace({});
  }

private:
  template <typename>
  friend class signal;
  friend class scoped_connections;

  struct subscription final {
    std::weak_ptr<detail::connection_state> state;
    std::shared_ptr<detail::handler_lifetime> lifetime;
  };

  explicit scoped_connection(const std::shared_ptr<detail::connection_state>& state) noexcept
      : subscription_{.state = state, .lifetime = state->lifetime.get()} {
  }

  [[nodiscard]] subscription take_subscription() noexcept {
    std::lock_guard lock(mutex_);
    return std::move(subscription_);
  }

  void replace(subscription next) noexcept {
    for (;;) {
      const auto previous = snapshot();
      // Keep the retiring subscription visible to callbacks until teardown ends.
      disconnect_and_wait(previous);
      std::lock_guard lock(mutex_);
      if (subscription_.lifetime == previous.lifetime) {
        subscription_ = std::move(next);
        return;
      }
    }
  }

  // Release mutex_ before disconnecting, destroying a handler, or waiting.
  [[nodiscard]] subscription snapshot() const noexcept {
    std::lock_guard lock(mutex_);
    return subscription_;
  }

  void abort_if_active_on_this_thread() const noexcept {
    abort_if_active_on_this_thread(snapshot());
  }

  static void abort_if_active_on_this_thread(const subscription& current) noexcept {
    if (current.lifetime) {
      current.lifetime->abort_if_destroying_on_this_thread();
      if (detail::connection_state::invocation::includes(*current.lifetime)) {
        std::abort();
      }
    }
  }

  static void disconnect_and_wait(const subscription& current) noexcept {
    abort_if_active_on_this_thread(current);
    if (auto state = current.state.lock()) {
      state->disconnect();
      state->destroy_handler();
    }
    if (current.lifetime) {
      current.lifetime->wait_until_destroyed();
    }
  }

  void disable() const noexcept {
    if (const auto current = snapshot(); current.lifetime) {
      current.lifetime->disable();
    }
  }

  mutable std::mutex mutex_;
  subscription subscription_;
};
} // namespace pqrs::signal_slot
