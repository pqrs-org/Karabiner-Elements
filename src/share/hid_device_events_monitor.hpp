#pragma once

#include "hid_report_only_events.hpp"
#include "types/device_identifiers.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_hid_value.hpp>
#include <pqrs/osx/iokit_return.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <string>
#include <vector>

namespace krbn {
// Publishes the values exposed by IOHIDQueue and, when a handler is supplied,
// events recovered directly from raw input reports through one chronologically consistent stream.
class hid_device_events_monitor final : public pqrs::dispatcher::extra::dispatcher_client {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  //
  // Signals (invoked from the shared dispatcher thread)
  //

  pqrs::signal_slot::signal<void(bool seized)> started;
  pqrs::signal_slot::signal<void()> stopped;
  // Input reported by physical HID elements through IOHIDQueue.
  // Values recovered from raw reports or posted by a caller do not emit this signal.
  pqrs::signal_slot::signal<void()> physical_input_values_arrived;
  pqrs::signal_slot::signal<void(pqrs::not_null_shared_ptr_t<std::vector<pqrs::osx::iokit_hid_value>>, bool seized)> values_arrived;
  pqrs::signal_slot::signal<void(const std::string&, pqrs::osx::iokit_return)> error_occurred;

  //
  // Methods
  //

  struct configuration final {
    std::shared_ptr<hid_report_only_events::report_handler> input_report_handler;
    std::function<void(uint32_t, std::span<const uint8_t>)> input_report_observer;
    std::function<bool(IOOptionBits)> can_open;
  };

  hid_device_events_monitor(const hid_device_events_monitor&) = delete;

  hid_device_events_monitor(
      std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher,
      pqrs::not_null_shared_ptr_t<pqrs::cf::run_loop_thread> run_loop_thread,
      IOHIDDeviceRef device,
      configuration configuration)
      : dispatcher_client(weak_dispatcher),
        weak_dispatcher_(weak_dispatcher),
        run_loop_thread_(run_loop_thread),
        device_(device),
        input_report_handler_(std::move(configuration.input_report_handler)),
        input_report_observer_(std::move(configuration.input_report_observer)),
        can_open_(std::move(configuration.can_open)) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          create_device_events_monitor();
        });
  }

  ~hid_device_events_monitor() override {
    detach_from_dispatcher([this] {
      device_events_subscription_.reset();
      device_events_monitor_ = nullptr;
    });
  }

  using submission_status = pqrs::osx::iokit_hid_device_events_monitor::submission_status;
  using completion_handler = pqrs::osx::iokit_hid_device_events_monitor::completion_handler;

  submission_status async_start(IOOptionBits open_options,
                                std::chrono::milliseconds open_timer_interval) {
    start_request_ = start_request{
        .open_options = open_options,
        .open_timer_interval = open_timer_interval,
    };
    return device_events_monitor_->async_start(open_options, open_timer_interval);
  }

  submission_status async_stop(std::function<bool()> can_close = {}, completion_handler completion = {}) {
    start_request_ = std::nullopt;
    if (can_close) {
      return device_events_monitor_->async_stop_when(std::move(can_close), std::move(completion));
    }
    return device_events_monitor_->async_stop(std::move(completion));
  }

  // This method should be called in the shared dispatcher thread.
  [[nodiscard]] const std::shared_ptr<hid_report_only_events::report_handler>& get_input_report_handler() const {
    return input_report_handler_;
  }

  // Replaces the raw input report handler, recreating the underlying monitor so
  // IOHIDDeviceRegisterInputReportCallback is registered only while needed.
  // This method should be called in the shared dispatcher thread.
  void set_input_report_handler(std::shared_ptr<hid_report_only_events::report_handler> handler) {
    if (input_report_handler_ == handler) {
      return;
    }

    input_report_handler_ = std::move(handler);
    device_events_subscription_.reset();
    device_events_monitor_ = nullptr;
    started_ = false;
    create_device_events_monitor();

    if (start_request_) {
      static_cast<void>(device_events_monitor_->async_start(start_request_->open_options,
                                                            start_request_->open_timer_interval));
    }
  }

  [[nodiscard]] bool seized() const {
    return device_events_monitor_->seized();
  }

  // This method should be called in the shared dispatcher thread.
  [[nodiscard]] bool is_started() const {
    return started_;
  }

  // Publishes values produced outside the raw report handler through values_arrived,
  // with the same time stamp normalization as other values.
  // This method should be called in the shared dispatcher thread.
  void post_input_values(
      pqrs::not_null_shared_ptr_t<std::vector<pqrs::osx::iokit_hid_value>> hid_values) {
    input_values_arrived(hid_values, seized());
  }

  [[nodiscard]] static std::vector<uint8_t> find_report_descriptor(IOHIDDeviceRef device) {
    std::vector<uint8_t> result;

    if (auto property = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDReportDescriptorKey))) {
      if (CFGetTypeID(property) == CFDataGetTypeID()) {
        auto data = static_cast<CFDataRef>(property);
        auto length = CFDataGetLength(data);
        if (length > 0) {
          result.resize(static_cast<size_t>(length));
          CFDataGetBytes(data, CFRangeMake(0, length), result.data());
        }
      }
    }

    return result;
  }

  [[nodiscard]] static std::shared_ptr<hid_report_only_events::report_handler> make_input_report_handler(
      IOHIDDeviceRef device,
      const device_identifiers& identifiers) {
    if (!hid_report_only_events::is_target_device(identifiers)) {
      return nullptr;
    }

    return hid_report_only_events::make_report_handler(
        identifiers,
        find_report_descriptor(device));
  }

private:
  struct start_request final {
    IOOptionBits open_options;
    std::chrono::milliseconds open_timer_interval;
  };

  void create_device_events_monitor() {
    pqrs::osx::iokit_hid_device_events_monitor::parameters parameters;
    parameters.can_open = can_open_;

    if (input_report_handler_) {
      parameters.input_report_filter_started =
          [handler = input_report_handler_] {
            handler->reset_filter_state();
          };
    }

    if (input_report_observer_ || input_report_handler_) {
      parameters.observe_input_reports = true;

      parameters.input_report_filter =
          [observer = input_report_observer_,
           handler = input_report_handler_](auto report_id, auto report) {
            if (observer) {
              observer(report_id, report);
            }

            return handler && handler->should_accept_report(report_id, report);
          };
    }

    device_events_monitor_ =
        std::make_shared<pqrs::osx::iokit_hid_device_events_monitor>(
            weak_dispatcher_,
            run_loop_thread_,
            *device_,
            parameters);

    device_events_subscription_ = device_events_monitor_->connect({
        .started = [this](const auto& event) {
          started_ = true;

          if (input_report_handler_) {
            // The vendor monitor enqueues started before any input_report_arrived
            // notification from the newly opened device.
            input_report_handler_->reset();
          }

          started(event.opened.seized());
        },
        .stopped = [this](const auto&) {
          started_ = false;
          stopped();
        },
        // .device_removed is omitted because the owning HID manager removes
        // this monitor on .device_terminated.
        .input_values_arrived = [this](const auto& input) {
          auto hid_values = std::make_shared<std::vector<pqrs::osx::iokit_hid_value>>();
          hid_values->reserve(input.values->size());

          for (const auto& value : *input.values) {
            hid_values->emplace_back(*value);
          }

          if (!hid_values->empty()) {
            physical_input_values_arrived();
          }

          input_values_arrived(hid_values, input.source.seized());
        },
        .input_report_arrived = [this](const auto& input) {
          if (!input_report_handler_) {
            return;
          }

          auto hid_values = std::make_shared<std::vector<pqrs::osx::iokit_hid_value>>(
              input_report_handler_->handle(input.report_id, *input.report, input.time_stamp));
          if (hid_values->empty()) {
            return;
          }

          input_values_arrived(hid_values, input.source.seized());
        },
        .error_occurred = [this](const auto& error) {
          error_occurred(std::string(error.message()), error.code);
        },
    });
  }

  void input_values_arrived(
      pqrs::not_null_shared_ptr_t<std::vector<pqrs::osx::iokit_hid_value>> hid_values,
      bool seized) {
    normalize_time_stamps(*hid_values);
    values_arrived(hid_values, seized);
  }

  void normalize_time_stamps(
      std::vector<pqrs::osx::iokit_hid_value>& values) {
    for (auto& value : values) {
      // Some devices send events with a timestamp that is zero, fixed, or moves
      // backwards, possibly due to macOS input event handling.
      //
      // For example, Swiftpoint ProPoint sends pointing events with normal
      // timestamps, but consumer key-up events with a zero or fixed timestamp.
      // Correct backward movement so time-dependent features such as to_if_alone
      // continue to work correctly.
      //
      // The IOHIDQueue and raw-report callbacks can also arrive in either order,
      // even when their events originated in the same input report. Applying the
      // same correction to both sources keeps their combined stream monotonic.
      auto time_stamp = value.get_time_stamp();
      if (time_stamp < last_time_stamp_) {
        value.set_time_stamp(last_time_stamp_);
      } else {
        last_time_stamp_ = time_stamp;
      }
    }
  }

  std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher_;
  pqrs::not_null_shared_ptr_t<pqrs::cf::run_loop_thread> run_loop_thread_;
  pqrs::cf::cf_ptr<IOHIDDeviceRef> device_;
  std::shared_ptr<pqrs::osx::iokit_hid_device_events_monitor> device_events_monitor_;
  pqrs::signal_slot::scoped_connection device_events_subscription_;

  // should_accept_report and reset_filter_state access filter state from run_loop_thread, while
  // handle and reset access handler state from the shared dispatcher thread.
  std::shared_ptr<hid_report_only_events::report_handler> input_report_handler_;
  std::function<void(uint32_t, std::span<const uint8_t>)> input_report_observer_;
  std::function<bool(IOOptionBits)> can_open_;
  std::optional<start_request> start_request_;
  pqrs::osx::chrono::absolute_time_point last_time_stamp_{0};
  bool started_{false};
};
} // namespace krbn
