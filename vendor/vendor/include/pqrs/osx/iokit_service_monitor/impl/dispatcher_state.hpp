#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace pqrs::osx {
struct iokit_service_monitor::dispatcher_state final : dispatcher::dispatcher_client {
  dispatcher::dispatcher_client_constructor_exception_guard guard_{*this};

  dispatcher_state(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                   CFDictionaryRef _Nonnull matching_dictionary,
                   handlers callbacks)
      : dispatcher_client(std::move(weak_dispatcher)),
        matching_dictionary_(matching_dictionary),
        callbacks_(std::move(callbacks)) {
    guard_.initialize();
  }

  ~dispatcher_state() override {
    detach_from_dispatcher();
  }

  void abort_if_in_notification_callback() const noexcept {
    for (auto scope = notification_scope::current_; scope; scope = scope->previous_) {
      if (scope->owner_ == this) {
        std::abort();
      }
    }
  }

  template <typename Function>
  bool post(Function function) {
    return active_.load() && enqueue_to_dispatcher([this, function = std::move(function)] {
             if (active_.load()) {
               function(*this);
             }
           });
  }

  void finish_start(bool needs_fallback_scan) {
    if (!scan_timer_.enabled()) {
      start_scan_timer(!needs_fallback_scan);
    }
    if (needs_fallback_scan) {
      scan();
    }
  }

  void start_scan_timer(bool scan_immediately) {
    // Rescan periodically to recover missed IOKit match or termination notifications.
    // The timer fires immediately on start. Skip that tick if startup scans inline.
    scan_on_next_tick_ = scan_immediately;
    scan_timer_.start(
        [this] {
          if (active_.load()) {
            if (std::exchange(scan_on_next_tick_, true)) {
              scan();
            }
          }
        },
        std::chrono::milliseconds(3000));
  }

  void invoke_service_matched(iokit_registry_entry_id::value_t registry_entry_id,
                              iokit_registry_entry service,
                              std::exception_ptr* _Nullable scan_callback_error = nullptr) {
    if (consecutive_scan_misses_.insert_or_assign(registry_entry_id, 0).second) {
      deliver_notification(matched_event{registry_entry_id, service.get()}, scan_callback_error);
    }
  }

  void invoke_service_terminated(iokit_registry_entry_id::value_t registry_entry_id,
                                 std::exception_ptr* _Nullable scan_callback_error = nullptr) {
    if (consecutive_scan_misses_.erase(registry_entry_id)) {
      deliver_notification(terminated_event{registry_entry_id}, scan_callback_error);
    }
  }

  void report_error(const std::string& message, kern_return result) {
    deliver_notification(error_event{message, result});
  }

  std::atomic<bool> active_{true};

private:
  struct notification_scope final {
    explicit notification_scope(dispatcher_state& owner) noexcept
        : owner_(&owner), previous_(std::exchange(current_, this)) {
    }

    ~notification_scope() {
      current_ = previous_;
    }

    dispatcher_state* _Nonnull owner_;
    notification_scope* _Nullable previous_;
    inline static thread_local notification_scope* _Nullable current_{nullptr};
  };

  // Delivery is synchronous, so payload references can borrow from the emitter.
  struct matched_event final {
    iokit_registry_entry_id::value_t id;
    const iokit_object_ptr& service;

    void deliver(const handlers& callbacks) const {
      if (callbacks.service_matched) {
        callbacks.service_matched(id, service);
      }
    }
  };

  struct terminated_event final {
    iokit_registry_entry_id::value_t id;

    void deliver(const handlers& callbacks) const {
      if (callbacks.service_terminated) {
        callbacks.service_terminated(id);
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

  void deliver_notification(const notification& event, std::exception_ptr* _Nullable scan_callback_error = nullptr) {
    notification_scope scope(*this);
    try {
      std::visit(
          [this](const auto& payload) {
            payload.deliver(callbacks_);
          },
          event);
    } catch (...) {
      if (scan_callback_error) {
        if (!*scan_callback_error) {
          *scan_callback_error = std::current_exception();
        }
      } else {
        throw;
      }
    }
  }

  void scan() {
    std::optional<kern_return> scan_error;
    io_iterator_t it = IO_OBJECT_NULL;
    CFRetain(*matching_dictionary_);
    kern_return r = IOServiceGetMatchingServices(type_safe::get(iokit_mach_port::null),
                                                 *matching_dictionary_,
                                                 &it);
    if (!r) {
      // A failed enumeration gives no evidence of absence and breaks the streak.
      for (auto& [id, misses] : consecutive_scan_misses_) {
        misses = 0;
      }
      report_error("IOServiceGetMatchingServices is failed.", r);
      return;
    }

    auto services = make_services(adopt_iokit_iterator(it));
    std::unordered_set<iokit_registry_entry_id::value_t> current_registry_entry_ids;
    current_registry_entry_ids.reserve(services.size());
    std::exception_ptr first_callback_error;

    for (const auto& service : services) {
      if (!active_.load()) {
        break;
      }
      uint64_t raw_id;
      kern_return result = IORegistryEntryGetRegistryEntryID(*service.get(), &raw_id);
      if (!result) {
        if (!scan_error) {
          scan_error = result;
          deliver_notification(error_event{"IORegistryEntryGetRegistryEntryID is failed.", result}, &first_callback_error);
        }
        continue;
      }

      auto id = iokit_registry_entry_id::value_t(raw_id);
      current_registry_entry_ids.insert(id);
      invoke_service_matched(id, service, &first_callback_error);
      if (!active_.load()) {
        break;
      }
    }

    if (active_.load()) {
      // When some IDs could not be read, an absent ID may be among them.
      // Repeated misses also recover dropped terminations if scans stay incomplete.
      constexpr unsigned int max_consecutive_scan_misses = 3;
      std::vector<iokit_registry_entry_id::value_t> terminated_registry_entry_ids;
      for (auto& [id, misses] : consecutive_scan_misses_) {
        if (!current_registry_entry_ids.contains(id) &&
            (!scan_error || ++misses >= max_consecutive_scan_misses)) {
          terminated_registry_entry_ids.push_back(id);
        }
      }

      for (const auto terminated_registry_entry_id : terminated_registry_entry_ids) {
        invoke_service_terminated(terminated_registry_entry_id, &first_callback_error);
        if (!active_.load()) {
          break;
        }
      }
    }

    if (first_callback_error) {
      std::rethrow_exception(first_callback_error);
    }
  }

  cf::cf_ptr<CFDictionaryRef> matching_dictionary_;

  std::unordered_map<iokit_registry_entry_id::value_t, unsigned int> consecutive_scan_misses_;
  bool scan_on_next_tick_{true};

  handlers callbacks_;

  // Declare the timer after all potentially throwing members. On construction
  // failure guard_ detaches before the timer is destroyed; on normal destruction
  // ~dispatcher_state detaches before member destruction.
  dispatcher::extra::timer scan_timer_{*this};
};
} // namespace pqrs::osx
