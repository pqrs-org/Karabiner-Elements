#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <map>

namespace pqrs::osx {
struct iokit_service_monitor::run_loop_state final : std::enable_shared_from_this<run_loop_state> {
private:
  detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease_;

public:
  run_loop_state(detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease,
                 CFDictionaryRef _Nonnull matching_dictionary,
                 pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state)
      : run_loop_lease_(std::move(run_loop_lease)),
        matching_dictionary_(matching_dictionary),
        dispatcher_state_(dispatcher_state) {
  }

  [[nodiscard]] cf::run_loop_thread& run_loop_thread() const noexcept {
    return *run_loop_lease_.thread();
  }

  // This method is executed on the shared run loop thread.
  void start(const std::shared_ptr<start_completion_handler>& completion) {
    if (!dispatcher_state_->active_.load()) {
      finish_start({start_status::cancelled}, completion);
      return;
    }

    if (!dispatcher_state_->available()) {
      dispose();
      return;
    }

    if (!notification_port_) {
      notification_port_ = IONotificationPortCreate(type_safe::get(iokit_mach_port::null));
      if (!notification_port_) {
        dispatcher_state_->post([](dispatcher_state& output) {
          output.report_error("IONotificationPortCreate is failed.", kIOReturnError);
        });
        finish_start({start_status::failed, kIOReturnError}, completion);
        return;
      }

      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread().add_source(loop_source);
      } else {
        IONotificationPortDestroy(notification_port_);
        notification_port_ = nullptr;

        dispatcher_state_->post([](dispatcher_state& output) {
          output.report_error("IONotificationPortGetRunLoopSource is failed.", kIOReturnError);
        });
        finish_start({start_status::failed, kIOReturnError}, completion);
        return;
      }
    }

    start_result result{start_status::started};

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
        result.status = start_status::degraded;
        result.match_registration_error = r;
        dispatcher_state_->post([r](dispatcher_state& output) {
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
        result.status = start_status::degraded;
        result.termination_registration_error = r;
        dispatcher_state_->post([r](dispatcher_state& output) {
          output.report_error("IOServiceAddMatchingNotification is failed.", r);
        });
      }
    }

    finish_start(result, completion);
  }

  // This method is executed on the shared run loop thread.
  void stop(const std::shared_ptr<stop_completion_handler>& completion) {
    if (dispatcher_state_->active_.load()) {
      stop_notifications();
    }

    complete_after_dispatch(completion, stop_status::stopped, stop_status::cancelled,
                            [](dispatcher_state& output, stop_status&) {
                              output.stop();
                            });
  }

  void dispose() {
    stop_notifications();
    stop_watching_completions();
    pending_completions_.clear();
  }

  void shutdown() {
    stop_notifications();
    // Keep posted completions alive until the dispatcher delivers cancellation.
    dispatcher_state_->finish_shutdown();
  }

  // This method is executed on the shared run loop thread.
  void stop_notifications() {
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
  using request_completion = std::function<void(dispatcher_state&)>;

  void finish_start(start_result result, const std::shared_ptr<start_completion_handler>& completion) {
    complete_after_dispatch(completion, result, start_result{start_status::cancelled},
                            [](dispatcher_state& output, start_result& result) {
                              output.finish_start(result);
                            });
  }

  template <typename Handler, typename Result, typename Task>
  void complete_after_dispatch(const std::shared_ptr<Handler>& completion, Result result, Result cancelled, Task task) {
    if (!completion) {
      if (!dispatcher_state_->post([task, result](dispatcher_state& output) {
            auto applied_result = result;
            task(output, applied_result);
          }) &&
          dispatcher_state_->active_.load()) {
        dispose();
      }
      return;
    }

    const auto id = ++last_request_id_;
    auto pending = std::make_shared<request_completion>([completion, result, cancelled, task](dispatcher_state& output) mutable {
      std::exception_ptr task_error;
      if (output.active_.load()) {
        try {
          task(output, result);
        } catch (...) {
          // Initial scan notifications can throw. Deliver completion before
          // passing the exception to the dispatcher's execution wrapper.
          task_error = std::current_exception();
        }
      }
      // Initial matches can trigger shutdown or destroy the monitor.
      if (!output.abandoned()) {
        try {
          (*completion)(output.active_.load() ? result : cancelled);
        } catch (...) {
          if (!task_error) {
            throw;
          }
          // Report the completion exception separately so the dispatcher can
          // also receive the earlier notification exception from this task.
          output.post_callback_exception(std::current_exception());
        }
      }
      if (task_error) {
        std::rethrow_exception(task_error);
      }
    });
    pending_completions_.emplace(id, pending);
    // The dispatcher can retain queued work after termination. Its task
    // references the user's completion weakly so cleanup can release it.
    if (!dispatcher_state_->post_request([weak = weak_from_this(), weak_completion = std::weak_ptr(pending), id](dispatcher_state& output) {
          if (auto completion = weak_completion.lock()) {
            // The handler can trigger shutdown. Queue bookkeeping first.
            if (auto self = weak.lock()) {
              self->run_loop_thread().enqueue(^{
                if (auto self = weak.lock()) {
                  self->remove_completion(id);
                }
              });
            }
            (*completion)(output);
          }
        })) {
      dispose();
      return;
    }

    if (!completion_watch_timer_) {
      watch_completions();
    }
  }

  void remove_completion(uint64_t id) {
    pending_completions_.erase(id);
    if (pending_completions_.empty()) {
      stop_watching_completions();
    }
  }

  void watch_completions() {
    // A dispatcher may terminate after accepting work and keep its queue
    // alive. Check liveness on the run loop until requests are acknowledged.
    constexpr CFTimeInterval interval = 0.1;
    auto weak = weak_from_this();
    completion_watch_timer_ = cf::adopt_cf_ptr(CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + interval, interval, 0, 0,
        ^(CFRunLoopTimerRef) {
          if (auto self = weak.lock(); self && !self->dispatcher_state_->available()) {
            self->dispose();
          }
        }));
    if (!completion_watch_timer_) {
      std::abort();
    }
    CFRunLoopAddTimer(run_loop_thread().get_run_loop(), *completion_watch_timer_, kCFRunLoopCommonModes);
  }

  void stop_watching_completions() {
    if (completion_watch_timer_) {
      CFRunLoopTimerInvalidate(*completion_watch_timer_);
      completion_watch_timer_ = nullptr;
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
        dispatcher_state_->post([registry_entry_id, s](dispatcher_state& output) {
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
        dispatcher_state_->post([registry_entry_id](dispatcher_state& output) {
          output.invoke_service_terminated(*registry_entry_id);
        });
      }
    }
  }

  cf::cf_ptr<CFDictionaryRef> matching_dictionary_;
  pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state_;

  IONotificationPortRef _Nullable notification_port_{nullptr};
  iokit_iterator matched_notification_;
  iokit_iterator terminated_notification_;
  uint64_t last_request_id_{0};
  std::map<uint64_t, std::shared_ptr<request_completion>> pending_completions_;
  cf::cf_ptr<CFRunLoopTimerRef> completion_watch_timer_;
};

inline std::vector<iokit_registry_entry> iokit_service_monitor::make_services(const iokit_iterator& iterator) {
  std::vector<iokit_registry_entry> services;

  while (auto next = iterator.next()) {
    services.emplace_back(iokit_registry_entry(next));
  }

  return services;
}
} // namespace pqrs::osx
