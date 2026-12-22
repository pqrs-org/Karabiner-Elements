#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "application.hpp"
#include "focused_ui_element.hpp"
#include "impl/impl.h"
#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <utility>
#include <variant>

namespace pqrs::osx::accessibility {
class monitor final : public dispatcher::dispatcher_client {
public:
  // Selects the Accessibility features used by the monitor.
  struct configuration final {
    // Supplements NSWorkspace frontmost-application detection by polling the
    // system-wide Accessibility focused application and focused UI element.
    // When disabled, frontmost-application changes are still detected through
    // NSWorkspace. If all three features are disabled, the monitor performs no
    // Accessibility queries and uses NSWorkspace alone.
    bool frontmost_application{true};

    // Reads focused-element attributes such as role, subrole, title,
    // description, and identifier, and registers
    // kAXFocusedUIElementChangedNotification on applications.
    bool focused_ui_element{true};

    // Reads the focused window's title, position, and size, and registers the
    // relevant focused-window, main-window, move, resize, and title
    // notifications. No per-application AXObserver is created when this and
    // focused_ui_element are both disabled.
    bool focused_window{true};

    bool operator==(const configuration&) const = default;
  };

  using application_snapshot = pqrs::not_null_shared_ptr_t<const application>;
  using focused_ui_element_snapshot = pqrs::not_null_shared_ptr_t<const focused_ui_element>;

  struct handlers final {
    std::function<void(application_snapshot)> frontmost_application_changed{};
    std::function<void(focused_ui_element_snapshot)> focused_ui_element_changed{};
  };

private:
  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    if (!callbacks.frontmost_application_changed && !callbacks.focused_ui_element_changed) {
      return {};
    }

    auto stored = std::make_shared<handlers>();
    // Moving a std::function can leave the source holding its target.
    stored->frontmost_application_changed.swap(callbacks.frontmost_application_changed);
    stored->focused_ui_element_changed.swap(callbacks.focused_ui_element_changed);
    if (!active_.load()) {
      return {};
    }

    return notifications_.connect([callbacks = std::move(stored)](const notification& event) {
      if (const auto* snapshot = std::get_if<application_snapshot>(&event)) {
        if (callbacks->frontmost_application_changed) {
          callbacks->frontmost_application_changed(*snapshot);
        }
      } else if (callbacks->focused_ui_element_changed) {
        callbacks->focused_ui_element_changed(std::get<focused_ui_element_snapshot>(event));
      }
    });
  }

  using notification = std::variant<application_snapshot, focused_ui_element_snapshot>;

  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

  monitor(const monitor&) = delete;

  monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  void register_callback(const configuration& configuration) {
    pqrs_osx_accessibility_monitoring monitoring{
        .frontmost_application = configuration.frontmost_application,
        .focused_ui_element = configuration.focused_ui_element,
        .focused_window = configuration.focused_window,
    };
    pqrs_osx_accessibility_monitor_set_callback(static_cpp_callback,
                                                &monitoring,
                                                generation_);
  }

  void unregister_callback() {
    pqrs_osx_accessibility_monitor_unset_callback(generation_);
  }

  void activate(const configuration& configuration) {
    register_callback(configuration);
    active_.store(true);
  }

public:
  ~monitor() override {
    detach_from_dispatcher();
  }

  // initialize_shared_monitor and terminate_shared_monitor must be called
  // serially during application lifecycle transitions.
  // Every successful initialization must be paired with termination before
  // the shared dispatcher is terminated or the last monitor reference is
  // released.
  // Calls to connect_shared, async_trigger_shared, and set_shared_configuration
  // must not overlap termination.
  //
  // terminate_shared_monitor may synchronously wait for a running dispatcher
  // callback to finish. Signal handlers must therefore not synchronously wait
  // for the thread that calls terminate_shared_monitor. Also, do not call
  // termination directly from this monitor's signal handlers because that can
  // destroy the monitor while its dispatcher callback is still running.
  // Scheduling termination as a separate dispatcher task avoids both issues.
  static void initialize_shared_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher) {
    initialize_shared_monitor(weak_dispatcher,
                              configuration{});
  }

  static void initialize_shared_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                        const configuration& configuration) {
    auto m = std::shared_ptr<monitor>(new monitor(weak_dispatcher));

    {
      std::lock_guard<std::mutex> guard(shared_monitor_mutex_);

      if (shared_monitor_) {
        std::abort();
      }

      shared_monitor_ = m;
    }

    // register_callback must be called after assigning shared_monitor_ so that
    // a callback delivered immediately during registration can retrieve the
    // monitor. Swift currently schedules the initial refresh asynchronously,
    // but that is an implementation detail and must not be relied upon by
    // moving register_callback into the constructor.
    //
    // Registering the callback synchronously enters Swift on MainActor. Do not
    // hold shared_monitor_mutex_ here because the callback can re-enter
    // static_cpp_callback and acquire it via get_shared_monitor().
    m->activate(configuration);
  }

  static void terminate_shared_monitor() {
    std::shared_ptr<monitor> m;

    {
      std::lock_guard<std::mutex> guard(shared_monitor_mutex_);

      // Stop new Swift callbacks from retrieving the monitor before detaching
      // it from Swift and the dispatcher.
      m = std::move(shared_monitor_);
    }

    if (m) {
      m->active_.store(false);
      // This synchronizes with the Swift MainActor callback. Once it returns,
      // no callback there can retain the monitor or enqueue more work.
      m->unregister_callback();
      // The public operations must be serialized with termination. After the
      // MainActor callback has returned, this must be the last reference.
      if (m.use_count() != 1) {
        std::abort();
      }
      // The destructor detaches and drains dispatcher work before destroying
      // the notification handlers on this thread.
    }
  }

  // Keep monitor ownership inside the library. Even a public weak_ptr would
  // let callers lock it and retain the monitor past terminate_shared_monitor().
  // Its destructor would then detach on whichever thread drops the last
  // reference, rather than during the controlled shutdown above.
  // Omitted handlers are ignored. Both handlers run on the dispatcher thread.
  // Lvalues are copied. Rvalues are cleared when their handlers are taken.
  // Keep the connection while notifications are needed and reset or destroy
  // it outside its callbacks. Handler captures are destroyed synchronously
  // by the thread that releases the last reference to them.
  [[nodiscard]] static signal_slot::scoped_connection connect_shared(const handlers& callbacks) {
    return connect_shared(handlers(callbacks));
  }

  [[nodiscard]] static signal_slot::scoped_connection connect_shared(handlers&& callbacks) {
    if (auto m = get_shared_monitor()) {
      return m->connect(std::move(callbacks));
    }
    return {};
  }

  static void async_trigger_shared() {
    if (auto m = get_shared_monitor()) {
      m->async_trigger();
    }
  }

  static void set_shared_configuration(const configuration& configuration) {
    if (auto m = get_shared_monitor()) {
      m->set_configuration(configuration);
    }
  }

private:
  // Schedules snapshot retrieval on MainActor, then delivers the snapshot on
  // the dispatcher. Requests are scoped to the current monitor generation.
  // A typical use is to call this immediately after subscribing.
  void async_trigger() {
    if (active_.load()) {
      pqrs_osx_accessibility_monitor_trigger(generation_);
    }
  }

  // Rebuilds the Swift monitoring internals while preserving this C++ monitor
  // and its signal connections. Existing AX observers, Workspace observers,
  // polling tasks, and cached snapshots are synchronously cleared before the
  // new configuration is applied.
  void set_configuration(const configuration& configuration) {
    // Do not reactivate the process-wide Swift monitor during termination.
    if (!active_.load()) {
      return;
    }

    pqrs_osx_accessibility_monitoring monitoring{
        .frontmost_application = configuration.frontmost_application,
        .focused_ui_element = configuration.focused_ui_element,
        .focused_window = configuration.focused_window,
    };
    pqrs_osx_accessibility_monitor_set_monitoring(&monitoring,
                                                  generation_);
  }

private:
  static std::shared_ptr<monitor> get_shared_monitor() {
    std::lock_guard<std::mutex> guard(shared_monitor_mutex_);
    return shared_monitor_;
  }

  static void static_cpp_callback(int32_t force,
                                  const pqrs_osx_accessibility_snapshot* snapshot) {
    if (auto m = get_shared_monitor()) {
      m->cpp_callback(force, snapshot);
    }
  }

  static application_snapshot make_application(const pqrs_osx_accessibility_snapshot& snapshot) {
    auto result = std::make_shared<application>();

    if (snapshot.application_name) {
      result->set_name(snapshot.application_name);
    }
    if (snapshot.bundle_identifier) {
      result->set_bundle_identifier(snapshot.bundle_identifier);
    }
    if (snapshot.bundle_path) {
      result->set_bundle_path(snapshot.bundle_path);
    }
    if (snapshot.file_path) {
      result->set_file_path(snapshot.file_path);
    }
    if (snapshot.pid != 0) {
      result->set_pid(snapshot.pid);
    }
    switch (snapshot.application_detection_source) {
      case 1:
        result->set_detection_source(application::detection_source::workspace);
        break;
      case 2:
        result->set_detection_source(application::detection_source::ax_observer);
        break;
      default:
        result->set_detection_source(application::detection_source::none);
        break;
    }

    return result;
  }

  static focused_ui_element_snapshot make_focused_ui_element(const pqrs_osx_accessibility_snapshot& snapshot) {
    auto result = std::make_shared<focused_ui_element>();

    if (snapshot.role) {
      result->set_role(snapshot.role);
    }
    if (snapshot.subrole) {
      result->set_subrole(snapshot.subrole);
    }
    if (snapshot.role_description) {
      result->set_role_description(snapshot.role_description);
    }
    if (snapshot.title) {
      result->set_title(snapshot.title);
    }
    if (snapshot.description) {
      result->set_description(snapshot.description);
    }
    if (snapshot.identifier) {
      result->set_identifier(snapshot.identifier);
    }
    if (snapshot.window_title) {
      result->set_window_title(snapshot.window_title);
    }
    if (snapshot.has_window_position != 0) {
      result->set_window_position_x(snapshot.window_position_x);
      result->set_window_position_y(snapshot.window_position_y);
    }
    if (snapshot.has_window_size != 0) {
      result->set_window_size_width(snapshot.window_size_width);
      result->set_window_size_height(snapshot.window_size_height);
    }

    return result;
  }

  void cpp_callback(int32_t force,
                    const pqrs_osx_accessibility_snapshot* snapshot) {
    if (!snapshot) {
      return;
    }

    const auto forced = force != 0;
    auto current_application = make_application(*snapshot);
    auto current_focused_ui_element = make_focused_ui_element(*snapshot);

    enqueue_to_dispatcher([this, forced, current_application, current_focused_ui_element] {
      // `force` is non-zero when async_trigger() explicitly requests callbacks even if the snapshot is unchanged.
      if (forced || *last_application_ != *current_application) {
        last_application_ = current_application;
        notifications_(current_application);
      }

      if (forced || *last_focused_ui_element_ != *current_focused_ui_element) {
        last_focused_ui_element_ = current_focused_ui_element;
        notifications_(current_focused_ui_element);
      }
    });
  }

  static inline std::shared_ptr<monitor> shared_monitor_;
  static inline std::mutex shared_monitor_mutex_;
  // Distinguishes delayed operations from a previous shared monitor instance.
  static inline std::atomic_uint64_t next_generation_{1};

  signal_slot::signal<void(const notification&)> notifications_;
  application_snapshot last_application_{std::make_shared<const application>()};
  focused_ui_element_snapshot last_focused_ui_element_{std::make_shared<const focused_ui_element>()};
  const uint64_t generation_{next_generation_.fetch_add(1)};
  std::atomic_bool active_{false};
};
} // namespace pqrs::osx::accessibility
