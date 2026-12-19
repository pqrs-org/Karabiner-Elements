#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <IOKit/hid/IOHIDQueue.h>
#include <atomic>
#include <mutex>
#include <pqrs/osx/iokit_hid_device.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor/impl/delivery.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor/impl/shared_run_loop_thread.hpp>
#include <utility>
#include <variant>

namespace pqrs::osx {
struct iokit_hid_device_events_monitor::start_request final {
  IOOptionBits options;
  std::chrono::milliseconds retry_interval;
  iokit_return last_error{kIOReturnSuccess};
};

struct iokit_hid_device_events_monitor::stop_request final {
  std::function<bool()> can_close;
  bool shutdown{false};
  std::optional<uint64_t> fence{};
};

// All IOKit resources and transitions belong to the device run loop. The
// other threads only submit commands, deliver notifications, and acknowledge
// the input delivered by the dispatcher.
class iokit_hid_device_events_monitor::run_loop_state final : public std::enable_shared_from_this<run_loop_state> {
  using operation = std::variant<start_request, stop_request>;

  enum class availability {
    available,
    removed,
    shut_down,
  };

  struct request final {
    operation action;
    completion_handler completion;
    uint64_t generation{0};
  };

public:
  run_loop_state(detail::iokit_hid_device_events_monitor_shared_run_loop_thread::lease run_loop_lease,
                 IOHIDDeviceRef device,
                 const parameters& options,
                 std::shared_ptr<delivery> notifications)
      : run_loop_lease_(std::move(run_loop_lease)),
        device_(device),
        parameters_(options),
        notifications_(std::move(notifications)) {
    if (!run_loop_lease_) {
      std::abort();
    }
    if (parameters_.observe_input_reports) {
      constexpr size_t minimum_buffer_size = 1024;
      auto size = device_.find_max_input_report_size();
      if (size && *size > static_cast<int64_t>(maximum_pending_input_bytes_)) {
        report_buffer_size_exceeded_ = true;
      } else {
        report_buffer_.resize(size && *size > static_cast<int64_t>(minimum_buffer_size)
                                  ? static_cast<size_t>(*size)
                                  : minimum_buffer_size);
      }
    }
  }

  void register_device() {
    auto self = shared_from_this();
    run_loop_lease_.thread()->enqueue(^{
      if (self->notifications_->active) {
        self->schedule_device();
      }
    });
  }

  submission_status submit(operation action, completion_handler completion) {
    const auto can_deliver = notifications_->can_deliver();
    auto submitted = std::make_shared<request>(request{std::move(action), {}});
    if (can_deliver) {
      submitted->completion.swap(completion);
    }
    auto self = shared_from_this();

    const auto stop = std::get_if<stop_request>(&submitted->action);
    const auto shutdown = stop && stop->shutdown;
    std::lock_guard lock(submit_mutex_);
    if (shutdown_requested_ && !shutdown) {
      return submission_status::shutdown;
    }

    // Additional shutdown requests use the same generation so they cannot
    // supersede an earlier close. If that close fails, the next request retries.
    if (shutdown_requested_) {
      submitted->generation = latest_generation_;
    } else {
      submitted->generation = ++latest_generation_;
      shutdown_requested_ = shutdown;
    }
    run_loop_lease_.thread()->enqueue(^{
      self->accept(std::move(*submitted));
    });

    return can_deliver ? submission_status::accepted : submission_status::cleanup_only;
  }

  void reevaluate_stop() {
    auto weak = weak_from_this();
    run_loop_lease_.thread()->enqueue(^{
      if (auto self = weak.lock()) {
        self->try_pending_stop();
      }
    });
  }

  void dispose() {
    notifications_->active = false;
    auto self = shared_from_this();
    run_loop_lease_.thread()->enqueue(^{
      self->cancel_pending();
      self->discard_connection(true);
      self->unschedule_device();
    });
  }

private:
  void schedule_device();
  void unschedule_device();

  void accept(request submitted) {
    if (!notifications_->active) {
      return;
    }
    if (pending_) {
      finish_pending({request_status::superseded});
    }

    if (availability_ == availability::removed) {
      complete(std::move(submitted.completion), {request_status::device_removed});
    } else if (availability_ == availability::shut_down) {
      complete(std::move(submitted.completion), {request_status::shutdown});
    } else if (submitted.generation != latest_generation_) {
      complete(std::move(submitted.completion), {request_status::superseded});
    } else {
      pending_ = std::move(submitted);
      if (std::holds_alternative<start_request>(pending_->action)) {
        try_start();
      } else {
        try_pending_stop();
      }
    }
  }

  [[nodiscard]] bool is_current_request() const {
    return notifications_->active && pending_ && pending_->generation == latest_generation_;
  }

  void complete(completion_handler completion, request_result result) {
    if (completion) {
      notifications_->post([completion = std::move(completion), result](delivery&) {
        completion(result);
      });
    }
  }

  void finish_pending(request_result result) {
    auto completion = std::move(pending_->completion);
    cancel_pending();
    complete(std::move(completion), result);
  }

  void cancel_pending() {
    cancel_retry();
    watching_stop_ = false;
    pending_.reset();
  }

  void cancel_retry() {
    if (retry_timer_) {
      CFRunLoopTimerInvalidate(*retry_timer_);
      retry_timer_ = nullptr;
    }
  }

  void schedule_retry(std::chrono::milliseconds interval) {
    auto weak = weak_from_this();
    auto generation = pending_->generation;
    auto fire_at = CFAbsoluteTimeGetCurrent() + std::chrono::duration<double>(interval).count();
    retry_timer_ = cf::adopt_cf_ptr(CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, fire_at, 0, 0, 0, ^(CFRunLoopTimerRef timer) {
          if (auto self = weak.lock(); self && self->retry_timer_ &&
                                       *self->retry_timer_ == timer &&
                                       self->pending_->generation == generation) {
            self->cancel_retry();
            self->try_start();
          }
        }));
    if (!retry_timer_) {
      report_failure({error_source::open_retry_timer, kIOReturnNoResources});
      return;
    }
    CFRunLoopAddTimer(run_loop_lease_.thread()->get_run_loop(), *retry_timer_, kCFRunLoopCommonModes);
  }

  [[nodiscard]] bool watch_dispatcher() {
    // Poll while the native device is seized, even before publication.
    // Reuse the timer for bounded close retries after an input overrun.
    auto weak = weak_from_this();
    dispatcher_watch_timer_ = cf::adopt_cf_ptr(CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + dispatcher_watch_interval_, dispatcher_watch_interval_, 0, 0,
        ^(CFRunLoopTimerRef) {
          if (auto self = weak.lock(); self && self->notifications_->active && self->native_open_options()) {
            if (self->automatic_release_) {
              // A release with zero attempts is already queued by the input path.
              if (self->automatic_release_->attempts > 0) {
                self->try_automatic_release();
              }
            } else if (!self->notifications_->can_deliver()) {
              self->automatic_release_ = {stop_reason::requested, 0};
              self->try_automatic_release();
            }
          }
        }));
    if (!dispatcher_watch_timer_) {
      return false;
    }
    CFRunLoopAddTimer(run_loop_lease_.thread()->get_run_loop(), *dispatcher_watch_timer_, kCFRunLoopCommonModes);
    return true;
  }

  void stop_watching_dispatcher() {
    if (dispatcher_watch_timer_) {
      CFRunLoopTimerInvalidate(*dispatcher_watch_timer_);
      dispatcher_watch_timer_ = nullptr;
    }
  }

  void try_start() {
    if (!is_current_request()) {
      return;
    }

    if (!notifications_->can_deliver()) {
      schedule_release_after_delivery_failure();
      cancel_pending();
      return;
    }

    auto& start = std::get<start_request>(pending_->action);
    if (start.retry_interval < std::chrono::milliseconds::zero()) {
      finish_pending({request_status::failed, connection_, error_event{error_source::invalid_retry_interval, kIOReturnBadArgument}});
      return;
    }
    if (connection_ && connection_->open_options == start.options && !automatic_release_) {
      finish_pending({request_status::already_started, connection_});
      return;
    }
    auto device = device_.get_device();
    if (!device) {
      handle_removal(false);
      return;
    }

    if (report_buffer_size_exceeded_) {
      report_failure({error_source::report_size_limit, kIOReturnMessageTooLarge});
      return;
    }

    if (parameters_.can_open) {
      bool allowed;
      try {
        allowed = parameters_.can_open(start.options);
      } catch (...) {
        if (is_current_request()) {
          report_failure({error_source::can_open, kIOReturnError});
        }
        return;
      }
      if (!is_current_request()) {
        return;
      }
      if (!allowed) {
        if (start.retry_interval == std::chrono::milliseconds::zero()) {
          finish_pending({request_status::deferred, connection_});
        } else {
          schedule_retry(start.retry_interval);
        }
        return;
      }
    }

    if (native_open_options() && !close_connection(stop_reason::reopen)) {
      return;
    }
    if (!is_current_request()) {
      return;
    }

    // Prepare the queue before opening so it is ready for the first values.
    if (parameters_.observe_input_values && !make_values_queue()) {
      report_failure({error_source::create_input_queue, kIOReturnNoResources});
      return;
    }

    if (!notifications_->can_deliver()) {
      pause_values_queue();
      release_values_queue();
      cancel_pending();
      return;
    }
    if ((start.options & kIOHIDOptionsTypeSeizeDevice) && !watch_dispatcher()) {
      pause_values_queue();
      release_values_queue();
      report_failure({error_source::dispatcher_watch_timer, kIOReturnNoResources});
      return;
    }
    if (!is_current_request()) {
      stop_watching_dispatcher();
      pause_values_queue();
      release_values_queue();
      return;
    }
    iokit_return result = IOHIDDeviceOpen(*device, start.options);
    if (!result) {
      pause_values_queue();
      release_values_queue();
      // IOKit can leave its user client open on kIOReturnExclusiveAccess.
      // Keep watching the dispatcher if rollback cannot close it.
      if (result.exclusive_access()) {
        unannounced_open_options_ = start.options;
        if (!close_connection(stop_reason::requested)) {
          return;
        }
      } else {
        stop_watching_dispatcher();
      }
      if (is_device_gone(result)) {
        handle_removal(false);
      } else if (start.retry_interval == std::chrono::milliseconds::zero() ||
                 is_permanent_open_error(result)) {
        report_failure({error_source::open_device, result});
      } else if (is_current_request()) {
        if (start.last_error != result) {
          start.last_error = result;
          publish_error({error_source::open_device, result});
        }
        schedule_retry(start.retry_interval);
      }
      return;
    }

    if (!report_buffer_.empty() && parameters_.input_report_filter_started) {
      try {
        parameters_.input_report_filter_started();
      } catch (...) {
        const error_event error{error_source::input_report_filter_started, kIOReturnError};
        publish_error(error);

        // Keep watching the dispatcher until the unpublished native open
        // is closed. It must not deliver input even if rollback fails.
        unannounced_open_options_ = start.options;
        pause_values_queue();
        release_values_queue();
        if (close_connection(stop_reason::requested)) {
          finish_pending({request_status::failed, {}, error});
        }
        return;
      }
    }
    connection_ = connection{++last_connection_id_, start.options};
    notifications_->seized = connection_->seized();
    if (!notifications_->post([event = started_event{*connection_}](delivery& output) {
          output.started(event);
        })) {
      // The dispatcher may have stopped while IOKit was opening the device.
      if (close_connection(stop_reason::requested)) {
        cancel_pending();
      }
      return;
    }
    finish_pending({request_status::started, connection_});
  }

  void try_pending_stop() {
    if (!is_current_request()) {
      return;
    }
    auto stop = std::get_if<stop_request>(&pending_->action);
    if (!stop) {
      return;
    }

    auto closed = connection_;
    if (closed && closed->seized() && stop->can_close && notifications_->can_deliver()) {
      if (!stop->fence) {
        drain_values();
        stop->fence = queued_input_sequence_;
        watching_stop_ = true;
      }
      if (completed_input_sequence_ < *stop->fence) {
        return;
      }

      bool allowed;
      try {
        allowed = stop->can_close();
      } catch (...) {
        if (is_current_request()) {
          const error_event error{error_source::can_close, kIOReturnError};
          if (publish_error(error)) {
            finish_pending({request_status::failed, connection_, error});
          } else {
            schedule_release_after_delivery_failure();
          }
        }
        return;
      }
      if (!is_current_request() || (!allowed && notifications_->can_deliver())) {
        return;
      }
      if (allowed) {
        // Hand off values collected while the guard ran. The original fence
        // stays fixed even if the device continues producing input.
        drain_values();
      }
    }

    if (!is_current_request()) {
      return;
    }
    const auto shutdown = stop->shutdown;
    const auto was_open = native_open_options().has_value();
    if (was_open && !close_connection(shutdown ? stop_reason::shutdown : stop_reason::requested)) {
      return;
    }
    if (shutdown) {
      availability_ = availability::shut_down;
      unschedule_device();
    }
    finish_pending({was_open ? request_status::stopped : request_status::already_stopped, closed});
  }

  void schedule_release_after_delivery_failure() {
    if (connection_ && connection_->seized()) {
      schedule_automatic_release(stop_reason::requested);
    }
  }

  void schedule_automatic_release(stop_reason reason) {
    if (!connection_ || !notifications_->active || automatic_release_) {
      return;
    }

    automatic_release_ = {reason, 0};
    auto weak = weak_from_this();
    auto id = connection_->id;
    // Close outside the IOKit input callback. Subsequent attempts use the
    // dispatcher watch timer instead of retrying on every rejected input.
    run_loop_lease_.thread()->enqueue(^{
      if (auto self = weak.lock(); self && self->notifications_->active &&
                                   self->connection_ && self->connection_->id == id) {
        self->try_automatic_release();
      }
    });
  }

  void try_automatic_release() {
    const auto reason = automatic_release_->reason;
    ++automatic_release_->attempts;
    if (close_connection(reason)) {
      if (reason == stop_reason::input_overrun && pending_) {
        finish_pending({request_status::failed, {}, error_event{error_source::input_overrun, kIOReturnOverrun}});
      } else {
        cancel_pending();
      }
    } else if (automatic_release_ && automatic_release_->attempts == maximum_automatic_release_attempts_) {
      stop_watching_dispatcher();
    } else if (automatic_release_ && (dispatcher_watch_timer_ || watch_dispatcher())) {
      CFRunLoopTimerSetNextFireDate(*dispatcher_watch_timer_, CFAbsoluteTimeGetCurrent() + dispatcher_watch_interval_);
    }
  }

  [[nodiscard]] std::optional<IOOptionBits> native_open_options() const {
    return connection_ ? std::optional{connection_->open_options} : unannounced_open_options_;
  }

  [[nodiscard]] bool close_connection(stop_reason reason) {
    pause_values_queue();
    iokit_return result = IOHIDDeviceClose(*device_.get_device(), *native_open_options());
    if (is_device_gone(result)) {
      handle_removal(false);
      return false;
    }
    if (!result && result.get() != kIOReturnNotOpen) {
      // The previous connection remains in effect. Resume the same queue
      // so a failed close does not silently disable value observation.
      if (values_queue_) {
        IOHIDQueueStart(*values_queue_);
        drain_values();
      }
      report_failure({error_source::close_device, result});
      return false;
    }

    clear_connection(reason);
    return true;
  }

  void clear_connection(stop_reason reason) {
    stop_watching_dispatcher();
    release_values_queue();
    unannounced_open_options_.reset();
    automatic_release_.reset();
    if (auto closed = std::exchange(connection_, std::nullopt)) {
      notifications_->seized = false;
      notifications_->post([event = stopped_event{*closed, reason}](delivery& output) {
        output.stopped(event);
      });
    }
  }

  void discard_connection(bool attempt_close) {
    if (auto options = native_open_options(); attempt_close && options) {
      pause_values_queue();
      IOHIDDeviceClose(*device_.get_device(), *options);
    }
    clear_connection(availability_ == availability::removed ? stop_reason::device_removal : stop_reason::shutdown);
  }

  void handle_removal(bool attempt_close) {
    if (availability_ != availability::available) {
      return;
    }
    availability_ = availability::removed;
    discard_connection(attempt_close);
    unschedule_device();
    notifications_->post([](delivery& output) {
      output.device_removed();
    });
    if (pending_) {
      finish_pending({request_status::device_removed});
    }
  }

  static void static_removal_callback(void* context, IOReturn result, void*) {
    if (result == kIOReturnSuccess) {
      static_cast<run_loop_state*>(context)->handle_removal(true);
    }
  }

  static bool is_device_gone(iokit_return result) {
    return result.get() == kIOReturnNoDevice || result.get() == kIOReturnNotAttached;
  }

  static bool is_permanent_open_error(iokit_return result) {
    switch (result.get()) {
      case kIOReturnBadArgument:
      case kIOReturnNotPermitted:
      case kIOReturnNotPrivileged:
      case kIOReturnUnsupported:
      case kIOReturnUnsupportedMode:
        return true;
      default:
        return false;
    }
  }

  void report_failure(error_event error) {
    publish_error(error);
    if (pending_) {
      finish_pending({request_status::failed, connection_, error});
    }
  }

  bool publish_error(error_event error) {
    return notifications_->post([error](delivery& output) {
      output.error_occurred(error);
    });
  }

  bool make_values_queue();
  void pause_values_queue();
  void release_values_queue();
  void drain_values();
  template <typename Function>
  void post_input(Function function, size_t input_bytes = 0);
  void note_input_overrun();
  [[nodiscard]] bool can_queue_input(size_t input_bytes = 0);
  void input_delivered(uint64_t sequence, size_t input_bytes);
  static void static_values_callback(void* context, IOReturn result, void*);
  static void ignore_input_report(void*, IOReturn, void*, IOHIDReportType, uint32_t, uint8_t*, CFIndex);
  static void static_input_report_callback(void* context,
                                           IOReturn result,
                                           void*,
                                           IOHIDReportType type,
                                           uint32_t report_id,
                                           uint8_t* report,
                                           CFIndex length);
  void handle_report(uint32_t id, std::span<const uint8_t> report);
  void post_report_error(error_event error);

  detail::iokit_hid_device_events_monitor_shared_run_loop_thread::lease run_loop_lease_;
  iokit_hid_device device_;
  parameters parameters_;
  std::shared_ptr<delivery> notifications_;
  std::vector<uint8_t> report_buffer_;
  bool report_buffer_size_exceeded_{false};

  // Serialize enqueueing with generation assignment. An in-flight guard can
  // detect newer requests without waiting for their run-loop blocks.
  std::mutex submit_mutex_;
  bool shutdown_requested_{false};
  std::atomic<uint64_t> latest_generation_{0};
  std::atomic<uint64_t> completed_input_sequence_{0};
  std::atomic<size_t> pending_input_bytes_{0};
  std::atomic<bool> watching_stop_{false};
  std::atomic<bool> stop_wakeup_pending_{false};

  bool scheduled_{false};
  availability availability_{availability::available};
  std::optional<request> pending_;
  cf::cf_ptr<CFRunLoopTimerRef> retry_timer_;
  static constexpr CFTimeInterval dispatcher_watch_interval_ = 0.25;
  static constexpr unsigned int maximum_automatic_release_attempts_ = 3;
  cf::cf_ptr<CFRunLoopTimerRef> dispatcher_watch_timer_;
  struct automatic_release final {
    stop_reason reason;
    unsigned int attempts;
  };
  std::optional<automatic_release> automatic_release_;
  std::optional<connection> connection_;
  // Native open options retained while rolling back an unpublished connection.
  std::optional<IOOptionBits> unannounced_open_options_;
  uint64_t last_connection_id_{0};
  uint64_t queued_input_sequence_{0};
  static constexpr size_t values_queue_capacity_ = 1024;
  static constexpr size_t maximum_pending_input_batches_ = 64;
  static constexpr size_t maximum_pending_input_bytes_ = 8 * 1024 * 1024;
  cf::cf_ptr<IOHIDQueueRef> values_queue_;
  bool drain_scheduled_{false};
};
} // namespace pqrs::osx

#include <pqrs/osx/iokit_hid_device_events_monitor/impl/input.hpp>
