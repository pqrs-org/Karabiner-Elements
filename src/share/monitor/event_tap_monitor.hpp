#pragma once

// `krbn::event_tap_monitor` can be used safely in a multi-threaded environment.
// Transfer ownership to async_stop to stop the run loop before destruction.

#include "event_tap_utility.hpp"
#include "keyboard_fallback_loop_guard.hpp"
#include "keyboard_suppression.hpp"
#include "logger.hpp"
#include "pressed_keys_manager.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <dispatch/dispatch.h>
#include <functional>
#include <memory>
#include <mutex>
#include <pqrs/cf/cf_ptr.hpp>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/cg_event_tap.hpp>
#include <pqrs/osx/chrono.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <type_traits>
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
        cgeventtap_fallback_enabled_(cgeventtap_fallback_enabled),
        virtual_hid_keyboard_pressed_keys_manager_(virtual_hid_keyboard_pressed_keys_manager),
        keyboard_suppression_(keyboard_suppression) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          cf_run_loop_thread_ = std::make_unique<pqrs::cf::run_loop_thread>(
              pqrs::cf::run_loop_thread::failure_policy::exit,
              pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
        });
  }

  ~event_tap_monitor() {
    // async_stop joins the run-loop thread before releasing the monitor.
    detach_from_dispatcher();

    // Releasing the EventTap resources without completing async_stop can race
    // with a callback on the run-loop thread. Treat this lifetime contract
    // violation as unrecoverable in every build configuration.
    if (!event_tap_cleanup_completed_) {
      std::abort();
    }
    cf_run_loop_thread_ = nullptr;

    logger::get_logger()->debug("event_tap_monitor terminated");
  }

  void set_virtual_hid_keyboard_is_iso(bool value) {
    virtual_hid_keyboard_is_iso_.store(value);
  }

  [[nodiscard]] bool captures_keyboard() const {
    return cgeventtap_fallback_enabled_;
  }

  void async_reset_keyboard_capture() {
    cf_run_loop_thread_->enqueue(^{
      reset_keyboard_capture();
    });
  }

  static void async_stop(std::unique_ptr<event_tap_monitor> monitor,
                         std::function<void()> completion) {
    struct stop_state final {
      std::unique_ptr<event_tap_monitor> monitor;
      std::function<void()> completion;
    };

    auto group = pending_stop_group();
    auto state = new stop_state{std::move(monitor), std::move(completion)};
    dispatch_group_enter(group);
    auto stop = std::shared_ptr<stop_state>(state, [group](auto* state) {
      delete state;
      dispatch_group_leave(group);
    });

    // Pass through new input while the run loop finishes any callback already
    // in progress. A keyboard event already intercepted must still be delivered.
    stop->monitor->stopping_.store(true);
    stop->monitor->pointing_device_event_arrived.unsafe_disconnect_all_slots();

    // Keep ownership on a separate queue until the run-loop thread exits,
    // even if the dispatcher rejects or discards the completion.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
      auto tap = stop->monitor.get();
      tap->cf_run_loop_thread_->enqueue(^{
        // Remove the tap on its run loop after any in-progress callback.
        std::lock_guard<std::mutex> lock(tap->event_tap_mutex_);
        tap->event_tap_ = nullptr;
      });
      // terminate queues CFRunLoopStop after the cleanup block and joins.
      tap->cf_run_loop_thread_->terminate();
      tap->event_tap_cleanup_completed_ = true;

      // The run loop has already queued its last keyboard events. Deliver
      // completion after those events, while their subscriptions are live.
      tap->enqueue_to_dispatcher([stop] {
        stop->monitor->keyboard_event_arrived.unsafe_disconnect_all_slots();
        if (stop->completion) {
          stop->completion();
        }
      });
    });
  }

  // Call after stopping the dispatcher and releasing its queued work.
  static void wait_for_pending_stops() {
    dispatch_group_wait(pending_stop_group(), DISPATCH_TIME_FOREVER);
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
          if (event_tap_->attach_to_run_loop(cf_run_loop_thread_->get_run_loop())) {
            if (!event_tap_->enable()) {
              logger::get_logger()->error("event_tap_monitor failed to enable event tap");
            }

            cf_run_loop_thread_->wake();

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
  static dispatch_group_t _Nonnull pending_stop_group() {
    static const std::unique_ptr<std::remove_pointer_t<dispatch_group_t>, void (*)(dispatch_group_t)> group(
        dispatch_group_create(), [](dispatch_group_t group) {
          dispatch_release(group);
        });
    return group.get();
  }

  // Run on the tap's run loop so the interruption follows earlier keyboard
  // events and reaches the dispatcher before any newly captured events.
  void reset_keyboard_capture() {
    captured_keys_.clear();
    fn_pressed_ = false;
    fn_modified_key_down_event_counts_.clear();
    enqueue_to_dispatcher([this] {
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

            enqueue_to_dispatcher([this, normalized_keyboard_event] {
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

  std::unique_ptr<pqrs::cf::run_loop_thread> cf_run_loop_thread_;
  bool cgeventtap_fallback_enabled_;
  // Written by the dispatcher and read by the event tap run-loop thread.
  std::atomic<bool> stopping_{false};
  std::atomic<bool> virtual_hid_keyboard_is_iso_{false};
  pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager_;
  pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression_;
  // event_tap_mutex_ needs synchronization because it is accessed from both the run loop thread and the dispatcher thread.
  mutable std::mutex event_tap_mutex_;
  std::unique_ptr<pqrs::osx::cg_event_tap> event_tap_;
  bool event_tap_cleanup_completed_ = false;
  bool fn_pressed_{false};
  keyboard_fallback_loop_guard keyboard_fallback_loop_guard_;
  std::unordered_set<momentary_switch_event> captured_keys_;
  static constexpr auto fn_modified_key_down_event_ttl_ = std::chrono::seconds(30);
  std::unordered_map<momentary_switch_event, fn_modified_key_down_expirations> fn_modified_key_down_event_counts_;
};
} // namespace krbn
