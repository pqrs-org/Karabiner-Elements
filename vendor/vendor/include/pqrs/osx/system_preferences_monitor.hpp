#pragma once

// pqrs::osx::system_preferences_monitor v2.0.0

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <chrono>
#include <cstdio>
#include <exception>
#include <functional>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/system_preferences.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <stdexcept>
#include <utility>

namespace pqrs::osx {
class system_preferences_monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(system_preferences::properties)> system_preferences_changed{};
  };

  // Handlers run on the dispatcher thread. Keep the returned connection while
  // notifications are needed and reset or destroy it outside its callbacks.
  // Each handler receives its own copy of the current preferences.
  // Handler exceptions are reported to stderr and delivery continues.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    return connect(handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    if (!callbacks.system_preferences_changed) {
      return {};
    }

    std::function<void(system_preferences::properties)> callback;
    callback.swap(callbacks.system_preferences_changed);
    return system_preferences_changed_.connect([callback = std::move(callback)](system_preferences::properties properties) {
      try {
        callback(std::move(properties));
      } catch (const std::exception& error) {
        std::fprintf(stderr, "cpp-osx-system_preferences_monitor: system_preferences_changed handler threw: %s\n", error.what());
      } catch (...) {
        std::fputs("cpp-osx-system_preferences_monitor: system_preferences_changed handler threw an unknown exception\n", stderr);
      }
    });
  }

  // Methods

  system_preferences_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~system_preferences_monitor() override {
    detach_from_dispatcher([this] {
      timer_.stop();
    });
  }

  // The first periodic poll reports the current preferences even after a manual refresh.
  // Subsequent polls report changes only.
  // Throws std::invalid_argument if check_interval is not positive.
  void async_start(std::chrono::milliseconds check_interval) {
    if (check_interval <= std::chrono::milliseconds::zero()) {
      throw std::invalid_argument("check_interval must be positive");
    }

    timer_.start(
        [this] {
          auto p = make_current_properties();

          const bool should_notify = !has_polled_ || last_properties_ != p;
          has_polled_ = true;
          if (should_notify) {
            emit_system_preferences_changed(p);
          }
        },
        check_interval);
  }

  // A method for forcibly retrieving the current value in case of missed events, such as during user account switches.
  void async_trigger_system_preferences_changed() {
    enqueue_to_dispatcher([this] {
      emit_system_preferences_changed(make_current_properties());
    });
  }

private:
  [[nodiscard]] system_preferences::properties make_current_properties() const {
    system_preferences::properties p;
    p.update();
    return p;
  }

  void emit_system_preferences_changed(system_preferences::properties properties) {
    last_properties_ = properties;

    enqueue_to_dispatcher([this, properties] {
      system_preferences_changed_(properties);
    });
  }

  signal_slot::signal<void(system_preferences::properties)> system_preferences_changed_;
  std::optional<system_preferences::properties> last_properties_;
  bool has_polled_{false};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer timer_{*this};
};
} // namespace pqrs::osx
