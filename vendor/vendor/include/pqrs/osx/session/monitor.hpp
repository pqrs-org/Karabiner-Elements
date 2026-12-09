#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::session::monitor` can be used safely in a multi-threaded environment.

#include "session.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <functional>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <stdexcept>
#include <utility>

namespace pqrs::osx::session {
class monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(bool)> on_console_changed{};
  };

  // Handlers run on the dispatcher thread. Keep the returned connection while
  // notifications are needed and reset or destroy it outside its callbacks.
  // Handler exceptions are reported to stderr and delivery continues.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    return connect(handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    if (!callbacks.on_console_changed) {
      return {};
    }

    std::function<void(bool)> callback;
    callback.swap(callbacks.on_console_changed);
    return on_console_changed_.connect([callback = std::move(callback)](bool on_console) {
      try {
        callback(on_console);
      } catch (const std::exception& error) {
        std::fprintf(stderr, "cpp-osx-session: on_console_changed handler threw: %s\n", error.what());
      } catch (...) {
        std::fputs("cpp-osx-session: on_console_changed handler threw an unknown exception\n", stderr);
      }
    });
  }

  // Methods

  monitor(const monitor&) = delete;

  explicit monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~monitor() override {
    detach_from_dispatcher();
  }

  // The first poll after starting or resuming always reports the current state.
  // Starting while already running updates the interval and reports only changes.
  // Throws std::invalid_argument if check_interval is not positive.
  void async_start(std::chrono::milliseconds check_interval) {
    if (check_interval <= std::chrono::milliseconds::zero()) {
      throw std::invalid_argument("check_interval must be positive");
    }

    enqueue_to_dispatcher([this, check_interval] {
      poll(check_interval);
    });
  }

  // Stops notifications once the dispatcher processes the stop request.
  void async_stop() {
    enqueue_to_dispatcher([this] {
      on_console_.reset();
      poll_task_.cancel();
    });
  }

private:
  void poll(std::chrono::milliseconds check_interval) {
    auto on_console = false;
    if (auto attributes = find_cg_session_current_attributes()) {
      on_console = attributes->get_on_console().value_or(false);
    }

    const auto changed = on_console_ != on_console;
    on_console_ = on_console;

    // Keep periodic polls behind immediate start, stop, and cancellation tasks.
    const auto now = std::max(when_now(), dispatcher::dispatcher::when_immediately());
    const auto delay = std::min(check_interval, dispatcher::time_point::max() - now);
    if (delay > std::chrono::milliseconds::zero()) {
      poll_task_.debounce_at(
          [this, check_interval] {
            poll(check_interval);
          },
          now + delay);
    }

    if (changed) {
      on_console_changed_(on_console);
    }
  }

  signal_slot::signal<void(bool)> on_console_changed_;
  std::optional<bool> on_console_;

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::debounced_task poll_task_{*this};
};
} // namespace pqrs::osx::session
