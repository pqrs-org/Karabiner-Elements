#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <pqrs/gsl.hpp>
#include <utility>

namespace pqrs::signal_slot::detail {
// The handle can observe disconnection and destruction without owning the slot.
class handler_lifetime final {
public:
  [[nodiscard]] bool connected() const noexcept {
    return status_.load() == status::connected;
  }

  void disable() noexcept {
    auto expected = status::connected;
    status_.compare_exchange_strong(expected, status::disabled);
  }

  bool mark_disconnected() noexcept {
    return status_.exchange(status::disconnected) != status::disconnected;
  }

  void begin_destruction() noexcept {
    destruction_.store(&thread_token_);
  }

  void finish_destruction() noexcept {
    destruction_.store(&finished_token_);
    destruction_.notify_all();
  }

  void abort_if_destroying_on_this_thread() const noexcept {
    if (destruction_.load() == &thread_token_) {
      std::abort();
    }
  }

  void wait_until_destroyed() const noexcept {
    auto phase = destruction_.load();
    while (phase != &finished_token_) {
      if (phase == &thread_token_) {
        std::abort();
      }
      destruction_.wait(phase);
      phase = destruction_.load();
    }
  }

private:
  enum class status {
    connected,
    disabled,
    disconnected,
  };

  inline static thread_local char thread_token_{0};
  inline static char finished_token_{0};
  std::atomic<status> status_{status::connected};
  std::atomic<const char*> destruction_{nullptr};
};

struct connection_state {
  virtual ~connection_state() = default;
  virtual void disconnect() noexcept = 0;
  virtual void destroy_handler() noexcept = 0;

  const not_null_shared_ptr_t<handler_lifetime> lifetime = std::make_shared<handler_lifetime>();

  class invocation final {
  public:
    explicit invocation(connection_state& state)
        : lifetime_(*state.lifetime),
          lock_(state.invocation_mutex_),
          previous_(std::exchange(current_, this)) {
    }

    ~invocation() {
      current_ = previous_;
    }

    [[nodiscard]] static bool includes(const handler_lifetime& lifetime) noexcept {
      for (auto active = current_; active; active = active->previous_) {
        if (&active->lifetime_ == &lifetime) {
          return true;
        }
      }
      return false;
    }

  private:
    inline static thread_local const invocation* current_ = nullptr;
    const handler_lifetime& lifetime_;
    std::lock_guard<std::recursive_mutex> lock_;
    const invocation* const previous_;
  };

protected:
  std::recursive_mutex invocation_mutex_;
};
} // namespace pqrs::signal_slot::detail
