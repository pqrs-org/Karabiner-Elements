#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot/detail/connection_state.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <type_traits>
#include <utility>
#include <vector>

namespace pqrs::signal_slot {
namespace detail {
template <typename Handler>
[[nodiscard]] bool is_empty_handler(const Handler& handler) noexcept {
  if constexpr (std::is_pointer_v<Handler> || std::is_member_pointer_v<Handler>) {
    return handler == nullptr;
  }
  return false;
}

template <typename Signature>
[[nodiscard]] bool is_empty_handler(const std::function<Signature>& handler) noexcept {
  return !handler;
}

#if defined(__cpp_lib_move_only_function)
template <typename Signature>
[[nodiscard]] bool is_empty_handler(const std::move_only_function<Signature>& handler) noexcept {
  return !handler;
}
#endif

template <typename Member, typename Class, typename Receiver>
decltype(auto) member_receiver(Member Class::*, Receiver&& receiver) {
  using receiver_type = std::decay_t<Receiver>;
  if constexpr (std::is_same_v<Class, receiver_type> ||
                std::is_base_of_v<Class, receiver_type>) {
    return std::forward<Receiver>(receiver);
  } else if constexpr (!std::is_same_v<receiver_type, std::unwrap_reference_t<receiver_type>>) {
    return receiver.get();
  } else {
    return *std::forward<Receiver>(receiver);
  }
}
} // namespace detail

// Delivers synchronously on the calling thread in registration order.
// Each signal serializes emissions. Callbacks may emit recursively on the same
// thread, and subscription operations can run concurrently with delivery.
// A recursive emission can retain disconnected handlers until the outermost
// emission has released the delivery lock.
// Avoid circular waits between threads during delivery. For example, if two
// callbacks on different threads synchronously emit each other's active
// signals, both threads deadlock.
template <typename... Args>
class signal<void(Args...)> final {
  static_assert(((!std::is_rvalue_reference_v<Args> &&
                  (std::is_reference_v<Args> || std::copy_constructible<Args>)) &&
                 ...),
                "Multicast arguments must be lvalue references or copyable values");

  struct state;

  struct slot_base : detail::connection_state {
    explicit slot_base(std::weak_ptr<state> owner)
        : owner_(std::move(owner)) {
    }

    void disconnect() noexcept override {
      if (this->lifetime->mark_disconnected()) {
        if (auto owner = owner_.lock()) {
          // The caller retains this slot until after unlocking.
          std::lock_guard lock(owner->mutex);
          // Each removal scans and compacts the vector, so disconnecting all n
          // slots one at a time takes O(n^2). This cost is acceptable
          // because signals rarely have thousands of slots in typical use.
          if (std::erase_if(owner->slots,
                            [this](const auto& slot) {
                              return std::addressof(*slot) == this;
                            }) != 0) {
            owner->slots_changed = true;
          }
        }
      }
    }

    virtual void invoke(const Args&... args) = 0;

  private:
    std::weak_ptr<state> owner_;
  };

  template <typename Handler>
  struct slot final : slot_base {
    template <typename Function>
    slot(std::weak_ptr<state> owner, Function&& function)
        : slot_base(std::move(owner)),
          handler_(std::make_unique<stored_handler>(*this->lifetime, std::forward<Function>(function))) {
    }

    void invoke(const Args&... args) override {
      if constexpr (std::is_member_function_pointer_v<Handler>) {
        invoke_member<Args...>(args...);
      } else {
        (*handler_->function)(static_cast<Args>(args)...);
      }
    }

    void destroy_handler() noexcept override {
      // Release the invocation lock before running user capture destructors.
      auto removed = [&] {
        std::lock_guard lock(this->invocation_mutex_);
        return std::move(handler_);
      }();
    }

  private:
    template <typename Receiver, typename... Parameters>
    void invoke_member(const std::type_identity_t<Receiver>& receiver,
                       const std::type_identity_t<Parameters>&... args) {
      const auto member = *handler_->function;
      // Construct the value arguments directly in the member function's parameters.
      (detail::member_receiver(member, static_cast<Receiver>(receiver)).*member)(static_cast<Parameters>(args)...);
    }

    struct stored_handler final {
      template <typename Function>
      stored_handler(detail::handler_lifetime& lifetime, Function&& function)
          : lifetime(lifetime),
            function(std::in_place, std::forward<Function>(function)) {
      }

      ~stored_handler() {
        lifetime.begin_destruction();
        function.reset();
        lifetime.finish_destruction();
      }

      detail::handler_lifetime& lifetime;
      std::optional<Handler> function;
    };

    std::unique_ptr<stored_handler> handler_;
  };

  using slot_list = std::vector<not_null_shared_ptr_t<slot_base>>;

  struct emission_snapshots final {
    slot_list outer;
    std::list<slot_list> nested;
  };

  struct state final {
    std::mutex mutex;
    std::recursive_mutex emission_mutex;
    slot_list slots;
    bool slots_changed{false}; // Protected by mutex.
    bool closed{false};
    emission_snapshots* active_emission{nullptr}; // Protected by emission_mutex.
  };

  class emission final {
  public:
    explicit emission(state& owner)
        : owner_(owner),
          lock_(owner_.emission_mutex) {
      if (!owner_.active_emission) {
        owner_.active_emission = &snapshots_;
      }
    }

    ~emission() {
      if (owner_.active_emission == &snapshots_) {
        owner_.active_emission = nullptr;
      }
    }

    [[nodiscard]] const slot_list& take_snapshot() {
      std::lock_guard lock(owner_.mutex);
      auto& active = *owner_.active_emission;
      if (&active == &snapshots_) {
        active.outer = owner_.slots;
      } else if (owner_.slots_changed) {
        active.nested.emplace_back(owner_.slots);
      }
      owner_.slots_changed = false;
      return active.nested.empty() ? active.outer : active.nested.back();
    }

  private:
    state& owner_;
    // Retain nested snapshots until the outermost emission releases its lock.
    // Each changed slot list seen by a nested emission adds a full copy.
    // The memory cost is acceptable because changing subscriptions on every
    // recursive emission is rare in typical use.
    emission_snapshots snapshots_;
    std::lock_guard<std::recursive_mutex> lock_;
  };

public:
  signal() = default;
  signal(const signal&) = delete;
  signal& operator=(const signal&) = delete;

  // Stops future callback selection. A selected callback may outlive the signal.
  ~signal() {
    disconnect_slots(true);
  }

  // Handlers must return void. Keep the returned handle for as long as the
  // subscription should remain active. Null function and member function
  // pointers and empty std::function or std::move_only_function objects
  // yield a disconnected handle.
  template <typename Handler>
    requires std::constructible_from<std::decay_t<Handler>, Handler> &&
             std::same_as<std::invoke_result_t<std::decay_t<Handler>&, Args...>, void>
  [[nodiscard]] scoped_connection connect(Handler&& handler) {
    if (detail::is_empty_handler(handler)) {
      return {};
    }

    // Copying or moving a handler can destroy the publisher before registration.
    auto owner = state_;
    auto subscription = std::make_shared<slot<std::decay_t<Handler>>>(pqrs::make_weak(owner), std::forward<Handler>(handler));
    std::lock_guard lock(owner->mutex);
    if (owner->closed) {
      return {};
    }
    owner->slots.push_back(subscription);
    owner->slots_changed = true;
    return scoped_connection(subscription);
  }

  [[nodiscard]] bool empty() const {
    std::lock_guard lock(state_->mutex);
    return std::ranges::none_of(state_->slots, [](const auto& slot) {
      return slot->lifetime->connected();
    });
  }

  // Disconnects every subscription without waiting for callback completion.
  // Selected callbacks may still run.
  // Keep objects those callbacks borrow alive until they have finished.
  // Handlers and their captures may be destroyed synchronously on the calling
  // thread. Release any locks their destructors may need before calling this.
  void unsafe_disconnect_all_slots() noexcept {
    disconnect_slots(false);
  }

  // Return the number of handlers invoked. Callbacks connected during
  // delivery take part in subsequent emissions. A disconnected callback is
  // skipped if delivery has not selected it. Callback exceptions propagate.
  // The emission owns value arguments, and each invoked slot receives its
  // own copy. Keep explicitly referenced arguments alive until it returns.
  std::size_t operator()(Args... args) const {
    // Keep the emission mutex alive if a callback destroys the publisher.
    auto owner = state_;
    emission delivery(*owner);

    std::size_t invoked = 0;
    for (const auto& slot : delivery.take_snapshot()) {
      detail::connection_state::invocation invocation(*slot);
      if (slot->lifetime->connected()) {
        slot->invoke(args...);
        ++invoked;
      }
    }
    return invoked;
  }

private:
  void disconnect_slots(bool close) noexcept {
    // Callback captures can perform subscription operations during destruction.
    slot_list disconnected;
    {
      std::lock_guard lock(state_->mutex);
      state_->closed |= close;
      for (const auto& slot : state_->slots) {
        slot->lifetime->mark_disconnected();
      }
      state_->slots_changed |= !state_->slots.empty();
      disconnected.swap(state_->slots);
    }
  }

  const not_null_shared_ptr_t<state> state_ = std::make_shared<state>();
};
} // namespace pqrs::signal_slot
