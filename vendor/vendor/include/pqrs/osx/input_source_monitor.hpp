#pragma once

// pqrs::osx::input_source_monitor v2.0.0

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::input_source_monitor` can be used safely in a multi-threaded environment.

// Keep the main run loop running when destroying a started monitor from
// another thread so its observer can be removed. Destruction waits for
// dispatcher work. If a callback uses the main queue synchronously, use
// async_stop(completion) before destroying the monitor on the main thread.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gcd.hpp>
#include <pqrs/osx/input_source.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <utility>

namespace pqrs::osx {
class input_source_monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(cf::cf_ptr<TISInputSourceRef> input_source)> input_source_changed{};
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
    std::function<void(cf::cf_ptr<TISInputSourceRef>)> callback;
    callback.swap(callbacks.input_source_changed);
    return input_source_changed_.connect(std::move(callback));
  }

  input_source_monitor(const input_source_monitor&) = delete;

  explicit input_source_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(std::move(weak_dispatcher)) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~input_source_monitor() override {
    // Stop dispatcher work before invalidating the observer. Observer cleanup
    // must also run when the dispatcher has already been terminated.
    detach_from_dispatcher();
    if (auto observer = observer_) {
      gcd::dispatch_sync_on_main_queue(^{
        observer->invalidate();
      });
    }
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (started_) {
        return;
      }

      if (!observer_) {
        // Invalidation runs on the main thread before destruction returns.
        // While it is pending, native callbacks can still try to enqueue work,
        // which the dispatcher rejects as soon as this monitor is detached.
        observer_ = std::make_shared<input_source_observer>(
            [this](std::uint64_t generation, input_source_ptr input_source) {
              enqueue_to_dispatcher([this, generation, input_source = std::move(input_source)] {
                if (!started_ || generation != generation_ || cf::equal(last_input_source_, input_source)) {
                  return;
                }

                last_input_source_ = input_source;
                input_source_changed_(input_source);
              });
            });
      }

      started_ = true;
      const auto generation = ++generation_;
      auto observer = observer_;
      dispatch_async(dispatch_get_main_queue(), ^{
        observer->start(generation);
      });
    });
  }

  void async_stop() {
    (void)async_stop({});
  }

  // The completion runs on the main queue after any running input source
  // callback has returned and the observer has been removed. It also runs
  // when the monitor was already stopped. It can safely destroy the monitor.
  // Keep the monitor, dispatcher and main run loop alive until completion.
  // Returns false if the dispatcher rejects the request, with no completion.
  // Completion callbacks must not let exceptions escape.
  [[nodiscard]] bool async_stop(std::function<void()> completion) {
    return enqueue_to_dispatcher([this, completion = std::move(completion)] {
      if (!started_ && !completion) {
        return;
      }

      auto observer = started_ ? observer_ : nullptr;
      started_ = false;
      last_input_source_.reset();
      dispatch_async(dispatch_get_main_queue(), ^{
        if (observer) {
          observer->stop();
        }
        if (completion) {
          completion();
        }
      });
    });
  }

private:
  using input_source_ptr = cf::cf_ptr<TISInputSourceRef>;

  // Owns the native registration. Its methods and callback run on the main
  // thread, including the TIS read. Dispatcher work never waits on them.
  class input_source_observer final {
  public:
    explicit input_source_observer(std::function<void(std::uint64_t, input_source_ptr)> deliver)
        : deliver_(std::move(deliver)) {
    }

    void start(std::uint64_t generation) {
      if (invalidated_) {
        return;
      }

      generation_ = generation;
      CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                      this,
                                      callback,
                                      kTISNotifySelectedKeyboardInputSourceChanged,
                                      nullptr,
                                      CFNotificationSuspensionBehaviorDeliverImmediately);
      update();
    }

    void stop() {
      if (!generation_) {
        return;
      }

      generation_.reset();
      CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                         this,
                                         kTISNotifySelectedKeyboardInputSourceChanged,
                                         nullptr);
    }

    void invalidate() {
      // Destruction on the main thread can overtake an enqueued start.
      invalidated_ = true;
      stop();
    }

  private:
    static void callback(CFNotificationCenterRef,
                         void* observer,
                         CFStringRef,
                         const void*,
                         CFDictionaryRef) {
      static_cast<input_source_observer*>(observer)->update();
    }

    void update() {
      if (generation_) {
        if (auto input_source = osx::input_source::make_current_keyboard_input_source()) {
          deliver_(*generation_, std::move(input_source));
        }
      }
    }

    const std::function<void(std::uint64_t, input_source_ptr)> deliver_;
    std::optional<std::uint64_t> generation_;
    bool invalidated_ = false;
  };

  std::shared_ptr<input_source_observer> observer_;
  bool started_{false};
  std::uint64_t generation_{0};
  input_source_ptr last_input_source_;
  signal_slot::signal<void(cf::cf_ptr<TISInputSourceRef>)> input_source_changed_;
};
} // namespace pqrs::osx
