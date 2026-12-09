#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::hitoolbox::secure_event_input_monitor` can be used safely in a multi-threaded environment.

#include <Carbon/Carbon.h>
#include <chrono>
#include <functional>
#include <memory>
#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <utility>

namespace pqrs::osx::hitoolbox {

class secure_event_input_monitor : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(bool enabled)> secure_event_input_enabled_changed{};
  };

  // Omitted handlers are ignored. Changes are delivered on the dispatcher
  // thread. Callbacks must not let exceptions escape.
  // Lvalues are copied. Rvalues are cleared when their handlers are taken.
  // Keep the connection while notifications are needed and reset or destroy
  // it outside its callback.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    return connect(handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    std::function<void(bool)> callback;
    callback.swap(callbacks.secure_event_input_enabled_changed);
    return secure_event_input_enabled_changed_.connect(std::move(callback));
  }

  secure_event_input_monitor(const secure_event_input_monitor&) = delete;
  secure_event_input_monitor& operator=(const secure_event_input_monitor&) = delete;

  secure_event_input_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                             std::chrono::milliseconds check_interval = std::chrono::milliseconds(200))
      : dispatcher_client(std::move(weak_dispatcher)),
        check_interval_(check_interval) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~secure_event_input_monitor() noexcept override {
    detach_from_dispatcher([this] {
      stop();
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      timer_.start(
          [this] {
            auto enabled = IsSecureEventInputEnabled();
            if (secure_event_input_enabled_ != enabled) {
              secure_event_input_enabled_ = enabled;
              secure_event_input_enabled_changed_(secure_event_input_enabled_);
            }
          },
          check_interval_);
    });
  }

  void async_stop() {
    enqueue_to_dispatcher([this] {
      stop();
    });
  }

private:
  void stop() {
    timer_.stop();
  }

  const std::chrono::milliseconds check_interval_;

  bool secure_event_input_enabled_{IsSecureEventInputEnabled() != 0};
  signal_slot::signal<void(bool)> secure_event_input_enabled_changed_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer timer_{*this};
};

} // namespace pqrs::osx::hitoolbox
