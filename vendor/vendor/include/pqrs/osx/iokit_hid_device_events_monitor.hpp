#pragma once

// pqrs::osx::iokit_hid_device_events_monitor v7.0.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <IOKit/hid/IOHIDDevice.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/chrono.hpp>
#include <pqrs/osx/iokit_return.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace pqrs::osx {
class iokit_hid_device_events_monitor final {
public:
  struct connection final {
    // Unique within this monitor, including across reopens in the same mode.
    uint64_t id;
    IOOptionBits open_options;

    [[nodiscard]] bool seized() const noexcept {
      return (open_options & kIOHIDOptionsTypeSeizeDevice) != 0;
    }
  };

  struct started_event final {
    connection opened;
  };

  enum class stop_reason {
    requested,
    reopen,
    device_removal,
    shutdown,
    input_overrun,
  };

  struct stopped_event final {
    connection closed;
    stop_reason reason;
  };

  enum class request_status {
    started,
    already_started,
    stopped,
    already_stopped,
    deferred, // A single-attempt start was declined by can_open.
    superseded,
    device_removed, // A removed device cannot be opened again by this monitor.
    shutdown,       // The monitor has already been shut down.
    failed,
  };

  enum class error_source {
    invalid_retry_interval,
    open_retry_timer,
    dispatcher_watch_timer,
    report_size_limit,
    can_open,
    create_input_queue,
    open_device,
    input_report_filter_started,
    input_report_filter,
    can_close,
    close_device,
    input_overrun,
    input_report_callback,
  };

  struct error_event final {
    error_source source;
    iokit_return code;

    [[nodiscard]] std::string_view message() const noexcept {
      switch (source) {
        case error_source::invalid_retry_interval:
          return "Invalid HID open retry interval";
        case error_source::open_retry_timer:
          return "Create HID open retry timer";
        case error_source::dispatcher_watch_timer:
          return "Create HID dispatcher watch timer";
        case error_source::report_size_limit:
          return "HID maximum input report size exceeds the monitor limit";
        case error_source::can_open:
          return "can_open";
        case error_source::create_input_queue:
          return "IOHIDQueueCreate";
        case error_source::open_device:
          return "IOHIDDeviceOpen";
        case error_source::input_report_filter_started:
          return "input_report_filter_started";
        case error_source::input_report_filter:
          return "input_report_filter";
        case error_source::can_close:
          return "can_close";
        case error_source::close_device:
          return "IOHIDDeviceClose";
        case error_source::input_overrun:
          return "HID input delivery backlog exceeded";
        case error_source::input_report_callback:
          return "input report callback";
      }
      return "Unknown HID monitor error";
    }
  };

  struct request_result final {
    request_status status;
    // The published connection involved in the operation or still open
    // after a failure. Cleaning up an unpublished IOKit open has no ID.
    std::optional<connection> device_connection{};
    std::optional<error_event> error{};
  };

  // An IOKit call already in progress can finish before a newer request
  // takes effect. Start and stop requests can be superseded.
  using completion_handler = std::function<void(const request_result&)>;

  enum class submission_status {
    accepted,     // Keep both workers and the monitor alive through completion.
    cleanup_only, // Native cleanup can proceed, but no completion will be delivered.
    shutdown,     // A shutdown was already requested. This request was not queued.
  };

  struct input_values final {
    not_null_shared_ptr_t<const std::vector<cf::cf_ptr<IOHIDValueRef>>> values;
    connection source;
  };

  struct input_report final {
    uint32_t report_id;
    not_null_shared_ptr_t<const std::vector<uint8_t>> report;
    chrono::absolute_time_point time_stamp;
    connection source;
  };

  struct parameters final {
    bool observe_input_values{true};
    // A device declaring a larger report than the monitor's input byte budget
    // fails to start with kIOReturnMessageTooLarge.
    bool observe_input_reports{false};

    // These callbacks run synchronously on the device run loop. They may
    // submit requests and must return without running a nested run loop or
    // waiting for monitor work.
    std::function<bool(uint32_t, std::span<const uint8_t>)> input_report_filter;
    // Reset filter state after each native open. Throwing fails the start
    // before the connection is published.
    std::function<void()> input_report_filter_started;
    // Returning false preserves any existing connection.
    std::function<bool(IOOptionBits)> can_open;
  };

private:
  struct delivery;
  class run_loop_state;
  struct start_request;
  struct stop_request;

  std::shared_ptr<delivery> delivery_;
  std::shared_ptr<run_loop_state> run_loop_state_;

public:
  struct handlers final {
    std::function<void(const started_event&)> started{};
    std::function<void(const stopped_event&)> stopped{};
    // Emitted once on removal, including when idle.
    std::function<void()> device_removed{};
    // Input delivery is bounded. On overrun the run loop attempts to close.
    std::function<void(const input_values&)> input_values_arrived{};
    std::function<void(const input_report&)> input_report_arrived{};
    std::function<void(const error_event&)> error_occurred{};
  };

  // The dispatcher invokes handlers. State notifications precede their
  // corresponding completion. Omitted handlers are ignored.
  // Reset or destroy the returned connection outside its callbacks.
  // If a handler throws, delivery continues and the first exception is rethrown.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks);
  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks);

  iokit_hid_device_events_monitor(const iokit_hid_device_events_monitor&) = delete;
  iokit_hid_device_events_monitor& operator=(const iokit_hid_device_events_monitor&) = delete;

  // Initialize once before creating monitors, then terminate after destroying
  // them. The shared run loop stays alive across monitor recreation. The
  // failure policy controls what happens if the run loop fails to start.
  // Duplicate initialization or termination, or termination with live
  // monitors or in-flight delivery, aborts. Queued destruction cleanup
  // finishes before termination.
  static void initialize_shared_run_loop_thread(cf::run_loop_thread::failure_policy failure_policy);
  static void terminate_shared_run_loop_thread();

  // The shared run loop must be initialized before constructing a monitor.
  // Keep the dispatcher alive through completion delivery. Shut down a
  // monitor before reusing its device reference.
  iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                  IOHIDDeviceRef device);

  iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                  IOHIDDeviceRef device,
                                  const parameters& parameters);

  // Best-effort cleanup is queued on the run loop. Pending notifications are canceled,
  // and a callback already being dispatched may run after destruction.
  ~iokit_hid_device_events_monitor();

  // Zero means a single attempt. A positive interval retries retryable open
  // errors and can_open deferrals until a newer request or device removal.
  // A negative interval fails with kIOReturnBadArgument.
  [[nodiscard]] submission_status async_start(IOOptionBits options,
                                              std::chrono::milliseconds retry_interval,
                                              completion_handler completion = {});

  // An idle stop completes with already_stopped. A close failure preserves
  // the monitor's connection state so the caller can try again.
  [[nodiscard]] submission_status async_stop(completion_handler completion = {});

  // A seized connection stays open until delivery through the first input
  // fence completes and can_close succeeds. New deliveries reevaluate the
  // guard. Call async_reevaluate_stop when its external state changes.
  // When the dispatcher stops accepting work, close can proceed without
  // waiting for input delivery or the guard.
  // The guard runs on the device run loop and follows the same restrictions
  // as the callbacks in parameters.
  [[nodiscard]] submission_status async_stop_when(std::function<bool()> can_close,
                                                  completion_handler completion = {});

  void async_reevaluate_stop();

  // Supersede pending work, then close and unregister the device. Once queued,
  // shutdown rejects new start and stop requests. A shutdown can be retried
  // after a close error. Wait for successful shutdown before terminating
  // the workers if cleanup must be confirmed.
  [[nodiscard]] submission_status async_shutdown(completion_handler completion = {});

  // A snapshot of the current mode. Use the connection in an event when
  // interpreting an asynchronously delivered notification. While seized,
  // the run loop periodically checks the dispatcher and attempts to close
  // the device if the dispatcher stops. It retries a failed automatic close
  // a limited number of times. An explicit stop can still retry afterward.
  [[nodiscard]] bool seized() const noexcept;

  [[nodiscard]] bool dispatcher_thread() const;
};
} // namespace pqrs::osx

#include <pqrs/osx/iokit_hid_device_events_monitor/impl/iokit_hid_device_events_monitor.hpp>
