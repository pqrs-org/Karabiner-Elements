#pragma once

// pqrs::osx::iokit_hid_manager v10.0.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::iokit_hid_manager` can be used safely in a multi-threaded environment.

#include <IOKit/hid/IOHIDDevice.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/cf/number.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/hid.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pqrs::osx {
// Thread flow (the caller can itself be the dispatcher, outside a handler):
//
// Caller                 | Dispatcher                 | CF run loop
// make() ->              | create monitors ->         | register IOKit
//                        | <- update; call handlers   | post IOKit event
// ~manager() ->          | disconnect monitors ->     | dispose IOKit
//                        | wait for cleanup           |
//
// Device retries and delayed matches also run on the dispatcher. A monitor
// callback retains callback_state while invoking handlers. Destruction from a
// handler aborts; destruction on another thread disables new handler calls and
// waits for an in-flight handler to finish.
class iokit_hid_manager final : private dispatcher::dispatcher_client {
private:
  struct callback_state;

  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(iokit_registry_entry_id::value_t, cf::cf_ptr<IOHIDDeviceRef>)> device_matched{};
    std::function<void(iokit_registry_entry_id::value_t)> device_terminated{};
    std::function<void(const std::string&, kern_return)> error_occurred{};
  };

  iokit_hid_manager(const iokit_hid_manager&) = delete;

  // Snapshot matching dictionaries and own the handlers for this manager's
  // lifetime. Null dictionaries are ignored. Return nullptr if a non-null
  // dictionary is invalid or cannot be copied. Standard C++ allocation
  // failures may still throw. Handlers run on the dispatcher; destroying the
  // manager from a handler aborts. Handler exceptions propagate to the
  // dispatcher's execution wrapper after the current notification. Initialize
  // iokit_service_monitor's shared run loop before make(), and terminate it
  // after destroying all managers. Monitoring starts automatically. Handlers
  // can run before make() returns when called outside the dispatcher thread.
  // Monitor creation failures are retried here; native setup failures are
  // retried by iokit_service_monitor. Return nullptr if the dispatcher does
  // not accept the start request; success does not guarantee native setup.
  [[nodiscard]] static std::unique_ptr<iokit_hid_manager> make(
      std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
      const std::vector<cf::cf_ptr<CFDictionaryRef>>& matching_dictionaries,
      handlers callbacks,
      pqrs::dispatcher::duration device_matched_delay = pqrs::dispatcher::duration(0)) {
    auto snapshots = snapshot_matching_dictionaries(matching_dictionaries);
    if (!snapshots) {
      return nullptr;
    }
    auto manager = std::unique_ptr<iokit_hid_manager>(new iokit_hid_manager(
        std::move(weak_dispatcher), std::move(*snapshots),
        std::move(callbacks), device_matched_delay));
    if (!manager->enqueue_to_dispatcher([ptr = manager.get()] {
          ptr->start();
        })) {
      return nullptr;
    }
    return manager;
  }

  // Destruction waits for an invocation already in progress on another thread.
  // Destruction from one of this manager's handlers aborts.
  // Native cleanup completes on the shared service-monitor run loop.
  ~iokit_hid_manager() override;

  void async_set_device_matched_delay(pqrs::dispatcher::duration value);

  // Return nullptr if the dictionary or any required number cannot be created.
  [[nodiscard]] static cf::cf_ptr<CFDictionaryRef> make_matching_dictionary(hid::usage_page::value_t hid_usage_page,
                                                                            hid::usage::value_t hid_usage) {
    auto mutable_dictionary = IOServiceMatching(kIOHIDDeviceKey);
    auto matching_dictionary = cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(mutable_dictionary));
    if (!matching_dictionary) {
      return nullptr;
    }

    auto page = cf::make_cf_number(type_safe::get(hid_usage_page));
    auto usage = cf::make_cf_number(type_safe::get(hid_usage));
    if (!page || !usage) {
      return nullptr;
    }

    CFDictionarySetValue(mutable_dictionary, CFSTR(kIOHIDDeviceUsagePageKey), *page);
    CFDictionarySetValue(mutable_dictionary, CFSTR(kIOHIDDeviceUsageKey), *usage);
    return matching_dictionary;
  }

  [[nodiscard]] static cf::cf_ptr<CFDictionaryRef> make_matching_dictionary(hid::usage_page::value_t hid_usage_page) {
    auto mutable_dictionary = IOServiceMatching(kIOHIDDeviceKey);
    auto matching_dictionary = cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(mutable_dictionary));
    if (!matching_dictionary) {
      return nullptr;
    }

    auto page = cf::make_cf_number(type_safe::get(hid_usage_page));
    if (!page) {
      return nullptr;
    }

    CFDictionarySetValue(mutable_dictionary, CFSTR(kIOHIDDeviceUsagePageKey), *page);
    return matching_dictionary;
  }

private:
  friend struct iokit_hid_manager_test_access;

  iokit_hid_manager(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                    std::vector<cf::cf_ptr<CFDictionaryRef>> matching_dictionaries,
                    handlers callbacks,
                    pqrs::dispatcher::duration device_matched_delay);

  static std::optional<std::vector<cf::cf_ptr<CFDictionaryRef>>> snapshot_matching_dictionaries(
      const std::vector<cf::cf_ptr<CFDictionaryRef>>& dictionaries) {
    std::vector<cf::cf_ptr<CFDictionaryRef>> snapshots;
    snapshots.reserve(dictionaries.size());
    for (const auto& dictionary : dictionaries) {
      if (!dictionary) {
        continue;
      }
      if (!CFPropertyListIsValid(*dictionary, kCFPropertyListBinaryFormat_v1_0)) {
        return std::nullopt;
      }
      auto snapshot = cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(
          CFPropertyListCreateDeepCopy(kCFAllocatorDefault, *dictionary, kCFPropertyListImmutable)));
      if (!snapshot) {
        return std::nullopt;
      }
      snapshots.push_back(std::move(snapshot));
    }
    return snapshots;
  }

  // Notifications are delivered synchronously, so payloads can borrow arguments.
  struct matched_event final {
    iokit_registry_entry_id::value_t id;
    const cf::cf_ptr<IOHIDDeviceRef>& device;

    void deliver(const handlers& callbacks) const {
      if (callbacks.device_matched) {
        callbacks.device_matched(id, device);
      }
    }
  };

  struct terminated_event final {
    iokit_registry_entry_id::value_t id;

    void deliver(const handlers& callbacks) const {
      if (callbacks.device_terminated) {
        callbacks.device_terminated(id);
      }
    }
  };

  struct error_event final {
    const std::string& message;
    kern_return result;

    void deliver(const handlers& callbacks) const {
      if (callbacks.error_occurred) {
        callbacks.error_occurred(message, result);
      }
    }
  };

  using notification = std::variant<matched_event, terminated_event, error_event>;

  struct notification_state final {
    explicit notification_state(handlers&& source) noexcept {
      callbacks.device_matched.swap(source.device_matched);
      callbacks.device_terminated.swap(source.device_terminated);
      callbacks.error_occurred.swap(source.error_occurred);
    }

    handlers callbacks;
    std::atomic<bool> active{true};
    std::mutex mutex;
    std::condition_variable no_delivery;
    size_t in_flight{0};
    std::thread::id delivery_thread{};

    void close() {
      std::unique_lock lock(mutex);
      if (in_flight != 0 && delivery_thread == std::this_thread::get_id()) {
        std::abort();
      }
      active.store(false);
      no_delivery.wait(lock, [this] {
        return in_flight == 0;
      });
    }

    void deliver(const notification& event) {
      {
        std::lock_guard lock(mutex);
        if (!active.load()) {
          return;
        }
        // Handlers run on one dispatcher. Recursive delivery stays on that thread.
        if (in_flight == 0) {
          delivery_thread = std::this_thread::get_id();
        } else if (delivery_thread != std::this_thread::get_id()) {
          std::abort();
        }
        ++in_flight;
      }

      struct delivery_guard final {
        notification_state& state;

        ~delivery_guard() {
          std::lock_guard lock(state.mutex);
          if (--state.in_flight == 0) {
            state.delivery_thread = {};
            state.no_delivery.notify_all();
          }
        }
      } guard{*this};

      std::visit([this](const auto& payload) {
        payload.deliver(callbacks);
      },
                 event);
    }
  };

  struct device_state final {
    cf::cf_ptr<IOHIDDeviceRef> device;
    iokit_object_ptr service{};
    std::unordered_set<size_t> matching_monitors{};
    bool matched{false};
  };

  struct callback_state final : dispatcher::dispatcher_client,
                                std::enable_shared_from_this<callback_state> {
    friend struct iokit_hid_manager_test_access;

    dispatcher::dispatcher_client_constructor_exception_guard guard_{*this};

    callback_state(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                   pqrs::not_null_shared_ptr_t<notification_state> notifications,
                   dispatcher::duration device_matched_delay)
        : dispatcher_client(std::move(weak_dispatcher)),
          notifications_(std::move(notifications)),
          device_matched_delay_(device_matched_delay) {
      guard_.initialize();
    }

    ~callback_state() override {
      detach_from_dispatcher();
    }

    void deliver_notification(const notification& event) {
      notifications_->deliver(event);
    }

    void service_matched(size_t monitor_index,
                         iokit_registry_entry_id::value_t id,
                         const iokit_object_ptr& service) {
      if (!notifications_->active.load()) {
        return;
      }
      if (auto it = devices_.find(id); it != devices_.end()) {
        it->second->matching_monitors.insert(monitor_index);
        return;
      }

      pqrs::not_null_shared_ptr_t<device_state> device = std::make_shared<device_state>();
      device->service = service;
      device->matching_monitors.insert(monitor_index);
      devices_.emplace(id, device);
      create_device(id, device, true);
    }

    void service_terminated(size_t monitor_index, iokit_registry_entry_id::value_t id) {
      if (!notifications_->active.load()) {
        return;
      }
      if (auto it = devices_.find(id); it != devices_.end()) {
        auto& matching_monitors = it->second->matching_monitors;
        if (matching_monitors.erase(monitor_index) != 0 && matching_monitors.empty()) {
          const auto matched = it->second->matched;
          devices_.erase(it);
          if (matched) {
            deliver_notification(terminated_event{id});
          }
        }
      }
    }

    void create_device(iokit_registry_entry_id::value_t id,
                       const pqrs::not_null_shared_ptr_t<device_state>& device,
                       bool report_failure) {
      if (auto created = IOHIDDeviceCreate(kCFAllocatorDefault, *device->service)) {
        device->device = cf::adopt_cf_ptr(created);
        device->service.reset();
        schedule_device_matched(id, device);
        return;
      }

      // The service monitor already recorded this ID and will not report it
      // again while it stays connected.
      enqueue_to_dispatcher(
          [weak = weak_from_this(), id, device = pqrs::make_weak(device)] {
            if (auto state = weak.lock()) {
              if (auto retained_device = device.lock()) {
                state->create_device(id, pqrs::not_null_shared_ptr_t<device_state>(std::move(retained_device)), false);
              }
            }
          },
          when_now() + std::chrono::seconds(1));

      if (report_failure) {
        notify_error("IOHIDDeviceCreate failed for registry entry " + std::to_string(type_safe::get(id)),
                     kIOReturnError);
      }
    }

    void schedule_device_matched(iokit_registry_entry_id::value_t id,
                                 const pqrs::not_null_shared_ptr_t<device_state>& device) {
      enqueue_to_dispatcher(
          [weak = weak_from_this(), id, device = pqrs::make_weak(device)] {
            if (auto state = weak.lock()) {
              if (auto retained_device = device.lock()) {
                state->notify_device_matched(id, *retained_device);
              }
            }
          },
          when_now() + device_matched_delay_);
    }

    void notify_device_matched(iokit_registry_entry_id::value_t registry_entry_id,
                               device_state& device) {
      // Finish updating state before notifying the caller.
      device.matched = true;
      deliver_notification(matched_event{registry_entry_id, device.device});
    }

    void notify_error(const std::string& message, kern_return result) {
      if (notifications_->active.load()) {
        deliver_notification(error_event{message, result});
      }
    }

    const pqrs::not_null_shared_ptr_t<notification_state> notifications_;
    dispatcher::duration device_matched_delay_;
    std::unordered_map<iokit_registry_entry_id::value_t, pqrs::not_null_shared_ptr_t<device_state>> devices_;
  };

  // This method is executed in the dispatcher thread.
  void start() {
    if (service_monitors_.empty()) {
      std::vector<std::unique_ptr<iokit_service_monitor>> new_services;
      for (size_t index = 0; index < matching_dictionaries_.size(); ++index) {
        // The dispatcher is occupied by start(), so automatic monitor startup
        // cannot deliver a callback before new_services is installed.
        auto weak_state = std::weak_ptr(callback_state_);
        auto created = iokit_service_monitor::make(weak_dispatcher_,
                                                   *matching_dictionaries_[index],
                                                   {
                                                       .service_matched = [weak_state, index](auto id, const auto& service) {
                                                         if (auto state = weak_state.lock()) {
                                                           state->service_matched(index, id, service);
                                                         }
                                                       },
                                                       .service_terminated = [weak_state, index](auto id) {
                                                         if (auto state = weak_state.lock()) {
                                                           state->service_terminated(index, id);
                                                         }
                                                       },
                                                       .error_occurred = [weak_state](const auto& message, auto result) {
                                                         if (auto state = weak_state.lock()) {
                                                           state->notify_error(message, result);
                                                         }
                                                       },
                                                   });
        if (!created) {
          enqueue_to_dispatcher(
              [this] {
                start();
              },
              when_now() + std::chrono::seconds(1));
          // make can fail if the shared run loop or dispatcher is unavailable,
          // or if the matching dictionary cannot be copied.
          callback_state_->notify_error("Failed to create IOKit service monitor", kIOReturnError);
          return;
        }
        new_services.push_back(std::move(created));
      }
      service_monitors_ = std::move(new_services);
    }
  }

  std::vector<cf::cf_ptr<CFDictionaryRef>> matching_dictionaries_;
  std::vector<std::unique_ptr<iokit_service_monitor>> service_monitors_;
  const pqrs::not_null_shared_ptr_t<notification_state> notifications_;
  std::shared_ptr<callback_state> callback_state_;
};

inline iokit_hid_manager::iokit_hid_manager(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                            std::vector<cf::cf_ptr<CFDictionaryRef>> matching_dictionaries,
                                            handlers callbacks,
                                            pqrs::dispatcher::duration device_matched_delay)
    : dispatcher_client(weak_dispatcher),
      matching_dictionaries_(std::move(matching_dictionaries)),
      notifications_(std::make_shared<notification_state>(std::move(callbacks))),
      callback_state_(std::make_shared<callback_state>(weak_dispatcher, notifications_, device_matched_delay)) {
  dispatcher_client_constructor_exception_guard_.initialize();
}

inline iokit_hid_manager::~iokit_hid_manager() {
  notifications_->close();
  detach_from_dispatcher([this] {
    service_monitors_.clear();
    // No service monitor can lock callback_state_ after this point. Its
    // destructor detaches its own delayed work before returning.
    callback_state_.reset();
  });
}

inline void iokit_hid_manager::async_set_device_matched_delay(pqrs::dispatcher::duration value) {
  enqueue_to_dispatcher([weak = std::weak_ptr(callback_state_), value] {
    if (auto state = weak.lock()) {
      state->device_matched_delay_ = value;
    }
  });
}
} // namespace pqrs::osx
