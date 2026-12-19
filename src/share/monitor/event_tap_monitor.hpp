#pragma once

// `krbn::event_tap_monitor` can be used safely in a multi-threaded environment.
// Destruction removes the tap from the shared run loop and delivers captured
// keyboard events before returning.
// Keep the dispatcher running until destruction completes. Destruction from
// the tap's run loop or from one of its signal handlers aborts.

#include "event_tap_utility.hpp"
#include "keyboard_fallback_loop_guard.hpp"
#include "keyboard_suppression.hpp"
#include "logger.hpp"
#include "pressed_keys_manager.hpp"
#include "shared_event_tap_run_loop_thread.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/cg_event_tap.hpp>
#include <pqrs/osx/chrono.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <pqrs/thread_wait.hpp>
#include <unordered_map>
#include <unordered_set>

namespace krbn {
class event_tap_monitor final : pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  // Signals (invoked from the shared dispatcher thread)

  pqrs::signal_slot::signal<void(event_type, event_queue::event)> keyboard_event_arrived;
  pqrs::signal_slot::signal<void(event_type, event_queue::event)> pointing_device_event_arrived;
  pqrs::signal_slot::signal<void()> keyboard_capture_interrupted;

  // Methods

  event_tap_monitor(const event_tap_monitor&) = delete;

  event_tap_monitor(bool cgeventtap_fallback_enabled,
                    pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager,
                    pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        run_loop_lease_(shared_event_tap_run_loop_thread::instance().acquire()),
        cgeventtap_fallback_enabled_(cgeventtap_fallback_enabled),
        virtual_hid_keyboard_pressed_keys_manager_(virtual_hid_keyboard_pressed_keys_manager),
        keyboard_suppression_(keyboard_suppression) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~event_tap_monitor() {
    // Waiting for the run loop or dispatcher from its own callback deadlocks.
    auto run_loop = run_loop_lease_.thread();
    if (CFRunLoopGetCurrent() == run_loop->get_run_loop() ||
        (dispatcher_thread() && delivering_notification_)) {
      std::abort();
    }

    // The removal block follows callbacks already running on the shared run
    // loop. Wait for it before the tap's refcon and state can be destroyed.
    stopping_.store(true);
    auto removed = pqrs::make_thread_wait();
    run_loop->enqueue(^{
      {
        std::lock_guard<std::mutex> lock(event_tap_mutex_);
        event_tap_ = nullptr;
      }
      removed->notify();
    });
    removed->wait_notice();

    // Captured keyboard events must reach the dispatcher before the owner
    // disconnects its handlers or releases the pressed-key state. The detach
    // cleanup runs there even when destruction starts on another thread.
    // During synchronous destruction, this can deliver the last events ahead
    // of unrelated work already queued on the dispatcher.
    detach_from_dispatcher([this] {
      deliver_pending_keyboard_notifications();
    });
    logger::get_logger()->debug("event_tap_monitor terminated");
  }

  void set_virtual_hid_keyboard_is_iso(bool value) {
    virtual_hid_keyboard_is_iso_.store(value);
  }

  [[nodiscard]] bool captures_keyboard() const {
    return cgeventtap_fallback_enabled_;
  }

  void async_reset_keyboard_capture() {
    run_loop_lease_.thread()->enqueue(^{
      reset_keyboard_capture();
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      {
        std::lock_guard<std::mutex> lock(event_tap_mutex_);

        if (stopping_.load()) {
          return;
        }
        if (event_tap_) {
          logger::get_logger()->debug("event_tap_monitor start is skipped (already started)");
          return;
        }
      }

      // Observe pointing device events from Apple trackpads.
      //
      // Note:
      // We cannot catch pointing device events from Apple trackpads without eventtap.
      // (Apple trackpad driver does not send events to IOKit.)

      auto mask = CGEventMaskBit(kCGEventLeftMouseDown) |
                  CGEventMaskBit(kCGEventLeftMouseUp) |
                  CGEventMaskBit(kCGEventRightMouseDown) |
                  CGEventMaskBit(kCGEventRightMouseUp) |
                  CGEventMaskBit(kCGEventMouseMoved) |
                  CGEventMaskBit(kCGEventLeftMouseDragged) |
                  CGEventMaskBit(kCGEventRightMouseDragged) |
                  CGEventMaskBit(kCGEventScrollWheel) |
                  CGEventMaskBit(kCGEventOtherMouseDown) |
                  CGEventMaskBit(kCGEventOtherMouseUp) |
                  CGEventMaskBit(kCGEventOtherMouseDragged);
      if (cgeventtap_fallback_enabled_) {
        mask |= CGEventMaskBit(kCGEventKeyDown) |
                CGEventMaskBit(kCGEventKeyUp) |
                CGEventMaskBit(kCGEventFlagsChanged) |
                CGEventMaskBit(static_cast<CGEventType>(NX_SYSDEFINED));
      }

      logger::get_logger()->debug("event_tap_monitor start (enable_cgeventtap_fallback={0})",
                                  cgeventtap_fallback_enabled_);

      auto event_tap = std::make_unique<pqrs::osx::cg_event_tap>(
          pqrs::cf::adopt_cf_ptr(CGEventTapCreate(kCGHIDEventTap,
                                                  kCGTailAppendEventTap,
                                                  cgeventtap_fallback_enabled_ ? kCGEventTapOptionDefault : kCGEventTapOptionListenOnly,
                                                  mask,
                                                  event_tap_monitor::static_callback,
                                                  this)));
      {
        std::lock_guard<std::mutex> lock(event_tap_mutex_);

        if (stopping_.load()) {
          return;
        }
        event_tap_ = std::move(event_tap);

        if (event_tap_ &&
            event_tap_->valid()) {
          if (event_tap_->attach_to_run_loop(run_loop_lease_.thread()->get_run_loop())) {
            if (!event_tap_->enable()) {
              logger::get_logger()->error("event_tap_monitor failed to enable event tap");
            }

            run_loop_lease_.thread()->wake();

            logger::get_logger()->debug("event_tap_monitor initialized");
          } else {
            logger::get_logger()->error("event_tap_monitor failed to create run_loop_source");

            event_tap_ = nullptr;
          }
        } else {
          logger::get_logger()->error("event_tap_monitor failed to create event tap (enable_cgeventtap_fallback={0})",
                                      cgeventtap_fallback_enabled_);
          event_tap_ = nullptr;
        }
      }
    });
  }

private:
  struct notification_delivery_guard final {
    explicit notification_delivery_guard(bool& flag) : flag(flag) {
      if (flag) {
        std::abort();
      }
      flag = true;
    }

    ~notification_delivery_guard() {
      flag = false;
    }

    bool& flag;
  };

  void enqueue_keyboard_notification(std::function<void()> notification) {
    {
      std::lock_guard<std::mutex> lock(keyboard_notifications_mutex_);
      pending_keyboard_notifications_.push_back(std::move(notification));
    }

    // Schedule each notification separately to preserve its position among
    // other dispatcher work during normal operation.
    enqueue_to_dispatcher([this] {
      (void)deliver_next_keyboard_notification();
    });
  }

  [[nodiscard]] bool deliver_next_keyboard_notification() {
    std::function<void()> notification;
    {
      std::lock_guard<std::mutex> lock(keyboard_notifications_mutex_);
      if (pending_keyboard_notifications_.empty()) {
        return false;
      }
      notification = std::move(pending_keyboard_notifications_.front());
      pending_keyboard_notifications_.pop_front();
    }

    notification_delivery_guard guard(delivering_notification_);
    notification();
    return true;
  }

  void deliver_pending_keyboard_notifications() {
    while (deliver_next_keyboard_notification()) {
    }
  }

  // Run on the tap's run loop so the interruption follows earlier keyboard
  // events and reaches the dispatcher before any newly captured events.
  void reset_keyboard_capture() {
    captured_keys_.clear();
    fn_pressed_ = false;
    fn_modified_key_down_event_counts_.clear();
    enqueue_keyboard_notification([this] {
      keyboard_capture_interrupted();
    });
  }

  using fn_modified_key_down_expirations = std::deque<std::chrono::steady_clock::time_point>;
  static constexpr CGEventFlags modifier_event_flags_mask =
      kCGEventFlagMaskShift |
      kCGEventFlagMaskControl |
      kCGEventFlagMaskAlternate |
      kCGEventFlagMaskCommand |
      kCGEventFlagMaskAlphaShift |
      kCGEventFlagMaskSecondaryFn;

  [[nodiscard]] static std::optional<momentary_switch_event> remap_fn_modified_key_event(const momentary_switch_event& event) {
    auto usage_pair = event.get_usage_pair();
    if (usage_pair.get_usage_page() != pqrs::hid::usage_page::keyboard_or_keypad) {
      return std::nullopt;
    }

    auto usage = usage_pair.get_usage();
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_home) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_left_arrow);
    }
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_end) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_right_arrow);
    }
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_page_up) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_up_arrow);
    }
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_page_down) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_down_arrow);
    }
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keypad_enter) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_return_or_enter);
    }
    if (usage == pqrs::hid::usage::keyboard_or_keypad::keyboard_delete_forward) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_delete_or_backspace);
    }

    return std::nullopt;
  }

  std::pair<event_type, event_queue::event> normalize_fn_modified_navigation_event(std::pair<event_type, event_queue::event> pair) {
    auto now = std::chrono::steady_clock::now();

    //
    // Purge expired entries
    //

    std::erase_if(fn_modified_key_down_event_counts_, [&](auto& pair) {
      auto& expirations = pair.second;
      while (!expirations.empty() &&
             expirations.front() <= now) {
        expirations.pop_front();
      }

      return expirations.empty();
    });

    //
    // Normalize
    //

    if (auto momentary_switch_event = pair.second.get_if<krbn::momentary_switch_event>()) {
      if (auto modifier_flag = momentary_switch_event->make_modifier_flag();
          modifier_flag &&
          *modifier_flag == krbn::modifier_flag::fn) {
        switch (pair.first) {
          case event_type::key_down:
            fn_pressed_ = true;
            break;

          case event_type::key_up:
            fn_pressed_ = false;
            break;

          default:
            break;
        }
      } else if (auto remapped = remap_fn_modified_key_event(*momentary_switch_event)) {
        if (pair.first == event_type::key_down) {
          if (fn_pressed_) {
            fn_modified_key_down_event_counts_[*momentary_switch_event].push_back(now + fn_modified_key_down_event_ttl_);
            pair.second = event_queue::event(*remapped);
          }
        } else if (pair.first == event_type::key_up) {
          if (auto it = fn_modified_key_down_event_counts_.find(*momentary_switch_event);
              it != std::end(fn_modified_key_down_event_counts_) &&
              !it->second.empty()) {
            it->second.pop_front();
            if (it->second.empty()) {
              fn_modified_key_down_event_counts_.erase(it);
            }
            pair.second = event_queue::event(*remapped);
          }
        }
      }
    }

    return pair;
  }

  static CGEventRef _Nullable static_callback(CGEventTapProxy _Nullable proxy, CGEventType type, CGEventRef _Nullable event, void* _Nonnull refcon) {
    auto self = static_cast<event_tap_monitor*>(refcon);
    if (self) {
      return self->callback(proxy, type, event);
    }
    return nullptr;
  }

  CGEventFlags make_virtual_hid_modifier_flags() const {
    CGEventFlags flags = 0;

    for (const auto& event : virtual_hid_keyboard_pressed_keys_manager_->make_entries()) {
      if (auto modifier = event.make_modifier_flag()) {
        switch (*modifier) {
          case modifier_flag::left_shift:
          case modifier_flag::right_shift:
            flags |= kCGEventFlagMaskShift;
            break;

          case modifier_flag::left_control:
          case modifier_flag::right_control:
            flags |= kCGEventFlagMaskControl;
            break;

          case modifier_flag::left_option:
          case modifier_flag::right_option:
            flags |= kCGEventFlagMaskAlternate;
            break;

          case modifier_flag::left_command:
          case modifier_flag::right_command:
            flags |= kCGEventFlagMaskCommand;
            break;

          case modifier_flag::caps_lock:
            flags |= kCGEventFlagMaskAlphaShift;
            break;

          case modifier_flag::fn:
            flags |= kCGEventFlagMaskSecondaryFn;
            break;

          case modifier_flag::zero:
          case modifier_flag::end_:
            break;
        }
      }
    }

    return flags;
  }

  void sync_pointing_event_modifier_flags(CGEventRef _Nullable event) const {
    if (!cgeventtap_fallback_enabled_ ||
        !event) {
      return;
    }

    auto current_flags = CGEventGetFlags(event);
    auto virtual_hid_modifier_flags = make_virtual_hid_modifier_flags();
    auto synchronized_flags =
        (current_flags & ~modifier_event_flags_mask) |
        (virtual_hid_modifier_flags & modifier_event_flags_mask);
    CGEventSetFlags(event, synchronized_flags);
  }

  CGEventRef _Nullable callback(CGEventTapProxy _Nullable proxy, CGEventType type, CGEventRef _Nullable event) {
    if (stopping_.load()) {
      return event;
    }

    switch (type) {
      case kCGEventTapDisabledByTimeout:
      case kCGEventTapDisabledByUserInput: {
        std::lock_guard<std::mutex> lock(event_tap_mutex_);

        if (cgeventtap_fallback_enabled_) {
          reset_keyboard_capture();
        }

        logger::get_logger()->debug("Re-enable event_tap_");

        if (event_tap_ &&
            !event_tap_->enable()) {
          logger::get_logger()->error("CGEventTapEnable failed");
        }

        break;
      }

      case kCGEventLeftMouseDown:
      case kCGEventLeftMouseUp:
      case kCGEventRightMouseDown:
      case kCGEventRightMouseUp:
      case kCGEventMouseMoved:
      case kCGEventLeftMouseDragged:
      case kCGEventRightMouseDragged:
      case kCGEventScrollWheel:
      case kCGEventOtherMouseDown:
      case kCGEventOtherMouseUp:
      case kCGEventOtherMouseDragged:
        // In CGEventTap fallback mode, physical modifier states may remain in mouse event flags
        // even if keyboard events are remapped.
        // (This happens when the CGEventTap fallback is enabled and the keyboard is ignored by settings.)
        // Example: left_control is remapped to left_shift, but a click is still interpreted as a control-click.
        // Align pointing-event modifier flags with the modifiers currently pressed on the virtual HID device.
        sync_pointing_event_modifier_flags(event);
        if (auto pair = event_tap_utility::make_event(type, event)) {
          enqueue_to_dispatcher([this, pair] {
            notification_delivery_guard guard(delivering_notification_);
            pointing_device_event_arrived(pair->first, pair->second);
          });
        }
        break;

      case kCGEventKeyDown:
      case kCGEventKeyUp:
      case kCGEventFlagsChanged:
      case static_cast<CGEventType>(NX_SYSDEFINED): {
        if (auto pair = event_tap_utility::make_event(type, event)) {
          auto normalized_keyboard_event = normalize_fn_modified_navigation_event(*pair);

          if (should_skip_keyboard_event(type, event, normalized_keyboard_event)) {
            return event;
          }

          if (cgeventtap_fallback_enabled_) {
            const auto auto_repeat = type == kCGEventKeyDown &&
                                     CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
            if (!event_tap_utility::track_keyboard_capture(captured_keys_,
                                                           pair->second,
                                                           pair->first,
                                                           auto_repeat,
                                                           [&] {
                                                             return !keyboard_fallback_loop_guard_.should_suspend(normalized_keyboard_event.second,
                                                                                                                  std::chrono::steady_clock::now());
                                                           })) {
              return event;
            }

            enqueue_keyboard_notification([this, normalized_keyboard_event] {
              keyboard_event_arrived(normalized_keyboard_event.first, normalized_keyboard_event.second);
            });

            return nullptr;
          }
        }
        break;
      }

      case kCGEventNull:
      case kCGEventTabletPointer:
      case kCGEventTabletProximity:
        // These events are not captured.
        break;
    }

    return event;
  }

  bool should_skip_keyboard_event(CGEventType type,
                                  CGEventRef _Nullable event,
                                  const std::pair<event_type, event_queue::event>& normalized_keyboard_event) {
    if (!cgeventtap_fallback_enabled_ ||
        !event) {
      return false;
    }

    // Convert only the lookup copy; fallback input and the loop guard retain the
    // original event because the event tap does not identify the source device.

    std::optional<momentary_switch_event> event_for_virtual_hid_matching;
    if (auto m = normalized_keyboard_event.second.get_if<momentary_switch_event>()) {
      event_for_virtual_hid_matching = event_tap_utility::make_event_for_virtual_hid_matching(*m,
                                                                                              virtual_hid_keyboard_is_iso_.load());
    }

    // Pass through auto-repeat only if the same key is being held by virtual HID.
    // (e.g., do not pass through physical escape repeat when escape is remapped to left_shift.)
    if (type == kCGEventKeyDown &&
        CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) {
      return event_for_virtual_hid_matching ? virtual_hid_keyboard_pressed_keys_manager_->contains(*event_for_virtual_hid_matching) : true;
    }

    // Skip keyboard events emitted from virtual HID so they bypass Karabiner
    // processing and pass through to apps.
    if (event_for_virtual_hid_matching) {
      return keyboard_suppression_->consume(*event_for_virtual_hid_matching,
                                            normalized_keyboard_event.first,
                                            pqrs::osx::chrono::mach_absolute_time_point());
    }

    return false;
  }

  shared_event_tap_run_loop_thread::lease run_loop_lease_;
  bool cgeventtap_fallback_enabled_;
  // Written by the dispatcher and read by the event tap run-loop thread.
  std::atomic<bool> stopping_{false};
  std::atomic<bool> virtual_hid_keyboard_is_iso_{false};
  pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager_;
  pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression_;
  // event_tap_mutex_ needs synchronization because it is accessed from both the run loop thread and the dispatcher thread.
  mutable std::mutex event_tap_mutex_;
  std::unique_ptr<pqrs::osx::cg_event_tap> event_tap_;
  std::mutex keyboard_notifications_mutex_;
  std::deque<std::function<void()>> pending_keyboard_notifications_;
  // Accessed only on the dispatcher thread.
  bool delivering_notification_ = false;
  bool fn_pressed_{false};
  keyboard_fallback_loop_guard keyboard_fallback_loop_guard_;
  std::unordered_set<momentary_switch_event> captured_keys_;
  static constexpr auto fn_modified_key_down_event_ttl_ = std::chrono::seconds(30);
  std::unordered_map<momentary_switch_event, fn_modified_key_down_expirations> fn_modified_key_down_event_counts_;
};
} // namespace krbn
