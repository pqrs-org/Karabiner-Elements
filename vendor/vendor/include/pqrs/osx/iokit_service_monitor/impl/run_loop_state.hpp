#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <cstdlib>

namespace pqrs::osx {
struct iokit_service_monitor::run_loop_state final {
private:
  detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease_;

public:
  run_loop_state(detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease,
                 CFDictionaryRef _Nonnull matching_dictionary,
                 dispatcher_state& dispatcher_state)
      : run_loop_lease_(std::move(run_loop_lease)),
        matching_dictionary_(matching_dictionary),
        dispatcher_state_(dispatcher_state) {
  }

  [[nodiscard]] cf::run_loop_thread& run_loop_thread() const noexcept {
    return *run_loop_lease_.thread();
  }

  // This method is executed on the shared run loop thread.
  void start() {
    stop_start_retry();
    if (!dispatcher_state_.active_.load()) {
      return;
    }

    if (!dispatcher_state_.attached()) {
      dispose();
      return;
    }

    if (!notification_port_) {
      notification_port_ = IONotificationPortCreate(type_safe::get(iokit_mach_port::null));
      if (!notification_port_) {
        schedule_start_retry();
        dispatcher_state_.post([](dispatcher_state& output) {
          output.report_error("IONotificationPortCreate is failed.", kIOReturnError);
        });
        return;
      }

      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread().add_source(loop_source);
      } else {
        IONotificationPortDestroy(notification_port_);
        notification_port_ = nullptr;
        schedule_start_retry();

        dispatcher_state_.post([](dispatcher_state& output) {
          output.report_error("IONotificationPortGetRunLoopSource is failed.", kIOReturnError);
        });
        return;
      }
    }

    bool needs_fallback_scan = false;
    bool needs_registration_retry = false;

    // kIOMatchedNotification

    if (!matched_notification_.get() &&
        *matching_dictionary_) {
      io_iterator_t it = IO_OBJECT_NULL;
      CFRetain(*matching_dictionary_);
      kern_return r = IOServiceAddMatchingNotification(notification_port_,
                                                       kIOFirstMatchNotification,
                                                       *matching_dictionary_,
                                                       &static_matched_callback,
                                                       static_cast<void*>(this),
                                                       &it);
      if (r) {
        matched_notification_ = adopt_iokit_iterator(it);
        matched_callback(make_services(matched_notification_));
      } else {
        needs_fallback_scan = true;
        needs_registration_retry = true;
        dispatcher_state_.post([r](dispatcher_state& output) {
          output.report_error("IOServiceAddMatchingNotification is failed.", r);
        });
      }
    }

    // kIOTerminatedNotification

    if (!terminated_notification_.get() &&
        *matching_dictionary_) {
      io_iterator_t it = IO_OBJECT_NULL;
      CFRetain(*matching_dictionary_);
      kern_return r = IOServiceAddMatchingNotification(notification_port_,
                                                       kIOTerminatedNotification,
                                                       *matching_dictionary_,
                                                       &static_terminated_callback,
                                                       static_cast<void*>(this),
                                                       &it);
      if (r) {
        terminated_notification_ = adopt_iokit_iterator(it);
        terminated_callback(make_services(terminated_notification_));
      } else {
        needs_registration_retry = true;
        dispatcher_state_.post([r](dispatcher_state& output) {
          output.report_error("IOServiceAddMatchingNotification is failed.", r);
        });
      }
    }

    if (!dispatcher_state_.post([needs_fallback_scan](dispatcher_state& output) {
          output.finish_start(needs_fallback_scan);
        }) &&
        dispatcher_state_.active_.load()) {
      dispose();
      return;
    }
    if (needs_registration_retry) {
      schedule_start_retry();
    }
  }

  // This method is executed on the shared run loop thread.
  void dispose() {
    stop_start_retry();
    matched_notification_ = iokit_iterator();
    terminated_notification_ = iokit_iterator();

    if (notification_port_) {
      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread().remove_source(loop_source);
      }

      IONotificationPortDestroy(notification_port_);
      notification_port_ = nullptr;
    }
  }

private:
  void schedule_start_retry() {
    if (start_retry_timer_ || !dispatcher_state_.active_.load()) {
      return;
    }

    auto self = this;
    start_retry_timer_ = cf::adopt_cf_ptr(CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1.0, 0, 0, 0,
        ^(CFRunLoopTimerRef) {
          self->stop_start_retry();
          if (self->dispatcher_state_.active_.load()) {
            self->start();
          }
        }));
    if (!start_retry_timer_) {
      std::abort();
    }
    CFRunLoopAddTimer(run_loop_thread().get_run_loop(), *start_retry_timer_, kCFRunLoopCommonModes);
  }

  void stop_start_retry() {
    if (start_retry_timer_) {
      CFRunLoopTimerInvalidate(*start_retry_timer_);
      start_retry_timer_ = nullptr;
    }
  }

  static void static_matched_callback(void* _Nonnull refcon, io_iterator_t iterator) {
    auto self = static_cast<run_loop_state*>(refcon);
    if (!self) {
      return;
    }

    self->matched_callback(make_services(iokit_iterator(iterator)));
  }

  void matched_callback(const std::vector<iokit_registry_entry>& services) {
    for (const auto& s : services) {
      if (auto registry_entry_id = s.find_registry_entry_id()) {
        dispatcher_state_.post([registry_entry_id, s](dispatcher_state& output) {
          output.invoke_service_matched(*registry_entry_id, s);
        });
      }
    }
  }

  static void static_terminated_callback(void* _Nonnull refcon, io_iterator_t iterator) {
    auto self = static_cast<run_loop_state*>(refcon);
    if (!self) {
      return;
    }

    self->terminated_callback(make_services(iokit_iterator(iterator)));
  }

  void terminated_callback(const std::vector<iokit_registry_entry>& services) {
    for (const auto& s : services) {
      if (auto registry_entry_id = s.find_registry_entry_id()) {
        dispatcher_state_.post([registry_entry_id](dispatcher_state& output) {
          output.invoke_service_terminated(*registry_entry_id);
        });
      }
    }
  }

  cf::cf_ptr<CFDictionaryRef> matching_dictionary_;
  dispatcher_state& dispatcher_state_;

  IONotificationPortRef _Nullable notification_port_{nullptr};
  iokit_iterator matched_notification_;
  iokit_iterator terminated_notification_;
  cf::cf_ptr<CFRunLoopTimerRef> start_retry_timer_;
};

inline std::vector<iokit_registry_entry> iokit_service_monitor::make_services(const iokit_iterator& iterator) {
  std::vector<iokit_registry_entry> services;

  while (auto next = iterator.next()) {
    services.emplace_back(iokit_registry_entry(next));
  }

  return services;
}
} // namespace pqrs::osx
