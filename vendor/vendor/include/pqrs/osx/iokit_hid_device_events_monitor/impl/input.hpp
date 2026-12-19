#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <IOKit/hid/IOHIDValue.h>

namespace pqrs::osx {
inline void iokit_hid_device_events_monitor::run_loop_state::schedule_device() {
  if (auto device = device_.get_device()) {
    if (!report_buffer_.empty()) {
      IOHIDDeviceRegisterInputReportCallback(*device,
                                             report_buffer_.data(),
                                             static_cast<CFIndex>(report_buffer_.size()),
                                             static_input_report_callback,
                                             this);
    }
    IOHIDDeviceRegisterRemovalCallback(*device, static_removal_callback, this);
    IOHIDDeviceScheduleWithRunLoop(*device, run_loop_lease_.thread()->get_run_loop(), kCFRunLoopCommonModes);
    scheduled_ = true;
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::unschedule_device() {
  if (!scheduled_) {
    return;
  }

  auto device = device_.get_device();
  IOHIDDeviceUnscheduleFromRunLoop(*device, run_loop_lease_.thread()->get_run_loop(), kCFRunLoopCommonModes);

  // IOKit removes callbacks by context. Removing a report callback
  // leaves the native report buffer installed, so also replace it with
  // a zero-length buffer that remains valid if the device is rescheduled.
  IOHIDDeviceRegisterRemovalCallback(*device, nullptr, this);
  if (!report_buffer_.empty()) {
    static uint8_t unused_buffer;
    IOHIDDeviceRegisterInputReportCallback(*device, report_buffer_.data(),
                                           static_cast<CFIndex>(report_buffer_.size()), nullptr, this);
    IOHIDDeviceRegisterInputReportCallback(*device, &unused_buffer, 0, ignore_input_report, this);
    IOHIDDeviceRegisterInputReportCallback(*device, &unused_buffer, 0, nullptr, this);
  }
  scheduled_ = false;
}

inline bool iokit_hid_device_events_monitor::run_loop_state::make_values_queue() {
  values_queue_ = device_.make_queue(values_queue_capacity_);
  if (!values_queue_) {
    return false;
  }
  for (const auto& element : device_.make_elements()) {
    IOHIDQueueAddElement(*values_queue_, *element);
  }
  IOHIDQueueRegisterValueAvailableCallback(*values_queue_, static_values_callback, this);
  IOHIDQueueScheduleWithRunLoop(*values_queue_, run_loop_lease_.thread()->get_run_loop(), kCFRunLoopCommonModes);
  IOHIDQueueStart(*values_queue_);
  return true;
}

inline void iokit_hid_device_events_monitor::run_loop_state::pause_values_queue() {
  if (values_queue_) {
    IOHIDQueueStop(*values_queue_);
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::release_values_queue() {
  if (values_queue_) {
    IOHIDQueueUnscheduleFromRunLoop(*values_queue_, run_loop_lease_.thread()->get_run_loop(), kCFRunLoopCommonModes);
    values_queue_ = nullptr;
  }
  drain_scheduled_ = false;
}

inline void iokit_hid_device_events_monitor::run_loop_state::drain_values() {
  if (!connection_ || !values_queue_ || !notifications_->active || automatic_release_) {
    return;
  }

  auto values = std::make_shared<std::vector<cf::cf_ptr<IOHIDValueRef>>>();
  size_t input_bytes = 0;
  while (values->size() < values_queue_capacity_) {
    auto value = cf::adopt_cf_ptr(IOHIDQueueCopyNextValueWithTimeout(*values_queue_, 0.0));
    if (!value) {
      break;
    }
    const auto length = IOHIDValueGetLength(*value);
    if (length > 0) {
      input_bytes += static_cast<size_t>(length);
      if (input_bytes > maximum_pending_input_bytes_) {
        note_input_overrun();
        return;
      }
    }
    values->emplace_back(std::move(value));
  }
  const bool batch_full = values->size() == values_queue_capacity_;
  if (!values->empty()) {
    if (!can_queue_input(input_bytes)) {
      return;
    }
    post_input([event = input_values{std::move(values), *connection_}](delivery& output) {
      output.input_values_arrived(event);
    },
               input_bytes);
  }
  if (batch_full && !drain_scheduled_) {
    drain_scheduled_ = true;
    auto weak = weak_from_this();
    auto id = connection_->id;
    run_loop_lease_.thread()->enqueue(^{
      if (auto self = weak.lock(); self && self->connection_ && self->connection_->id == id) {
        self->drain_scheduled_ = false;
        self->drain_values();
      }
    });
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::note_input_overrun() {
  publish_error({error_source::input_overrun, kIOReturnOverrun});
  schedule_automatic_release(stop_reason::input_overrun);
}

inline bool iokit_hid_device_events_monitor::run_loop_state::can_queue_input(size_t input_bytes) {
  if (automatic_release_) {
    return false;
  }
  if (queued_input_sequence_ - completed_input_sequence_.load() >= maximum_pending_input_batches_ ||
      input_bytes > maximum_pending_input_bytes_ - pending_input_bytes_.load()) {
    note_input_overrun();
    return false;
  }

  return true;
}

template <typename Function>
inline void iokit_hid_device_events_monitor::run_loop_state::post_input(Function function, size_t input_bytes) {
  pending_input_bytes_ += input_bytes;
  auto weak = weak_from_this();
  auto sequence = queued_input_sequence_ + 1;
  if (notifications_->post([weak, sequence, input_bytes, function = std::move(function)](delivery& output) {
        try {
          function(output);
        } catch (...) {
          if (auto self = weak.lock()) {
            self->input_delivered(sequence, input_bytes);
          }
          throw;
        }
        if (auto self = weak.lock()) {
          self->input_delivered(sequence, input_bytes);
        }
      })) {
    queued_input_sequence_ = sequence;
  } else {
    pending_input_bytes_ -= input_bytes;
    schedule_release_after_delivery_failure();
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::input_delivered(uint64_t sequence, size_t input_bytes) {
  pending_input_bytes_ -= input_bytes;
  completed_input_sequence_ = sequence;
  if (watching_stop_ && !stop_wakeup_pending_.exchange(true)) {
    auto weak = weak_from_this();
    run_loop_lease_.thread()->enqueue(^{
      if (auto self = weak.lock()) {
        self->stop_wakeup_pending_ = false;
        self->try_pending_stop();
      }
    });
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::static_values_callback(void* context, IOReturn result, void*) {
  auto self = static_cast<run_loop_state*>(context);
  if (result == kIOReturnSuccess && !self->drain_scheduled_) {
    self->drain_values();
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::ignore_input_report(void*, IOReturn, void*, IOHIDReportType, uint32_t, uint8_t*, CFIndex) {}

inline void iokit_hid_device_events_monitor::run_loop_state::static_input_report_callback(void* context,
                                                                                          IOReturn result,
                                                                                          void*,
                                                                                          IOHIDReportType type,
                                                                                          uint32_t report_id,
                                                                                          uint8_t* report,
                                                                                          CFIndex length) {
  auto self = static_cast<run_loop_state*>(context);
  if (!self->connection_ || !self->notifications_->active || self->automatic_release_) {
    return;
  }
  if (result != kIOReturnSuccess) {
    self->post_report_error({error_source::input_report_callback, result});
  } else if (type == kIOHIDReportTypeInput && report && length >= 0 &&
             static_cast<size_t>(length) <= self->report_buffer_.size()) {
    self->handle_report(report_id, {report, static_cast<size_t>(length)});
  }
}

inline void iokit_hid_device_events_monitor::run_loop_state::handle_report(uint32_t id, std::span<const uint8_t> report) {
  auto time_stamp = chrono::mach_absolute_time_point();
  if (parameters_.input_report_filter) {
    try {
      if (!parameters_.input_report_filter(id, report)) {
        return;
      }
    } catch (...) {
      post_report_error({error_source::input_report_filter, kIOReturnError});
      return;
    }
  }

  if (!can_queue_input(report.size())) {
    return;
  }
  auto bytes = std::make_shared<const std::vector<uint8_t>>(report.begin(), report.end());
  post_input([event = input_report{id, std::move(bytes), time_stamp, *connection_}](delivery& output) {
    output.input_report_arrived(event);
  },
             report.size());
}

inline void iokit_hid_device_events_monitor::run_loop_state::post_report_error(error_event error) {
  if (can_queue_input()) {
    post_input([error](delivery& output) {
      output.error_occurred(error);
    });
  }
}
} // namespace pqrs::osx
