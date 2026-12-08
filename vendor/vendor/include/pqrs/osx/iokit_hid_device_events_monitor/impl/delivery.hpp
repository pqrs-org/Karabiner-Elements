#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <exception>
#include <pqrs/signal_slot/signal.hpp>
#include <tuple>
#include <utility>
#include <variant>

namespace pqrs::osx {
// Hold signals separately from the public object so an in-flight callback
// can finish even if it releases the last owner of the monitor.
struct iokit_hid_device_events_monitor::delivery final : dispatcher::extra::dispatcher_client,
                                                         std::enable_shared_from_this<delivery> {
  dispatcher::extra::dispatcher_client_constructor_exception_guard guard{*this};

  explicit delivery(std::weak_ptr<dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
    guard.initialize();
  }

  ~delivery() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] bool can_deliver() const {
    if (auto dispatcher = weak_dispatcher_.lock(); dispatcher && active) {
      // Attaching the existing ID is idempotent and checks for termination
      // under the dispatcher lock without adding work to its queue.
      return dispatcher->attach(object_id_);
    }
    return false;
  }

  template <typename Function>
  bool post(Function function) {
    if (!active) {
      return false;
    }
    // Keep the client attached until queued work releases its captures.
    // Detaching earlier would destroy captures under the dispatcher lock.
    return enqueue_to_dispatcher([self = shared_from_this(), function = std::move(function)] {
      if (self->active) {
        function(*self);
      }
    });
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers& callbacks) {
    if (!callbacks.started && !callbacks.stopped && !callbacks.device_removed &&
        !callbacks.input_values_arrived && !callbacks.input_report_arrived && !callbacks.error_occurred) {
      return {};
    }

    auto stored = std::make_shared<handlers>();
    stored->started.swap(callbacks.started);
    stored->stopped.swap(callbacks.stopped);
    stored->device_removed.swap(callbacks.device_removed);
    stored->input_values_arrived.swap(callbacks.input_values_arrived);
    stored->input_report_arrived.swap(callbacks.input_report_arrived);
    stored->error_occurred.swap(callbacks.error_occurred);

    if (!active) {
      return {};
    }

    return notifications_.connect([weak = weak_from_this(), stored = std::move(stored)](const notification& event, std::exception_ptr& first_error) {
      if (auto self = weak.lock(); self && self->active) {
        try {
          std::visit([&](const auto& payload) { payload.deliver(*stored); }, event);
        } catch (...) {
          if (!first_error) {
            first_error = std::current_exception();
          }
        }
      }
    });
  }

  void started(const started_event& event) {
    deliver(started_notification{{event}});
  }

  void stopped(const stopped_event& event) {
    deliver(stopped_notification{{event}});
  }

  void device_removed() {
    deliver(removed_notification{});
  }

  void input_values_arrived(const input_values& event) {
    deliver(values_notification{{event}});
  }

  void input_report_arrived(const input_report& event) {
    deliver(report_notification{{event}});
  }

  void error_occurred(const error_event& event) {
    deliver(error_notification{{event}});
  }

  std::atomic<bool> active{true};
  std::atomic<bool> seized{false};

private:
  // Notification payloads are borrowed only for synchronous delivery.
  template <auto Member, typename... Args>
  struct handler_notification final {
    std::tuple<const Args&...> args;

    void deliver(const handlers& callbacks) const {
      if (const auto& handler = callbacks.*Member) {
        std::apply(handler, args);
      }
    }
  };

  using started_notification = handler_notification<&handlers::started, started_event>;
  using stopped_notification = handler_notification<&handlers::stopped, stopped_event>;
  using removed_notification = handler_notification<&handlers::device_removed>;
  using values_notification = handler_notification<&handlers::input_values_arrived, input_values>;
  using report_notification = handler_notification<&handlers::input_report_arrived, input_report>;
  using error_notification = handler_notification<&handlers::error_occurred, error_event>;
  using notification = std::variant<started_notification, stopped_notification, removed_notification,
                                    values_notification, report_notification, error_notification>;

  void deliver(const notification& event) {
    std::exception_ptr first_error;
    notifications_(event, first_error);
    if (first_error) {
      std::rethrow_exception(first_error);
    }
  }

  signal_slot::signal<void(const notification&, std::exception_ptr&)> notifications_;
};
} // namespace pqrs::osx
