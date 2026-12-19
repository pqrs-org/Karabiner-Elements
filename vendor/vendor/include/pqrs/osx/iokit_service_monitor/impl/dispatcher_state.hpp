#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <pqrs/signal_slot/signal.hpp>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace pqrs::osx {
struct iokit_service_monitor::dispatcher_state final : dispatcher::dispatcher_client,
                                                       std::enable_shared_from_this<dispatcher_state> {
  dispatcher::dispatcher_client_constructor_exception_guard guard_{*this};

  dispatcher_state(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                   CFDictionaryRef _Nonnull matching_dictionary)
      : dispatcher_client(std::move(weak_dispatcher)),
        matching_dictionary_(matching_dictionary) {
    guard_.initialize();
  }

  ~dispatcher_state() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] bool available() const {
    return attached();
  }

  signal_slot::scoped_connection connect(handlers& callbacks) {
    if (!callbacks.service_matched && !callbacks.service_terminated && !callbacks.error_occurred) {
      return {};
    }

    auto stored = store_handler(callbacks);
    std::shared_ptr<notification_signal> notifications;
    std::shared_ptr<handlers> retained;
    {
      std::lock_guard lock(handlers_mutex_);
      if (!active_.load()) {
        return {};
      }
      notifications = notifications_;
      retained = retain_handler(stored);
    }

    auto connection = notifications->connect([weak = weak_from_this(), callbacks = std::move(retained)](const notification& event, std::exception_ptr& first_error) {
      if (auto self = weak.lock(); self && self->active_.load()) {
        try {
          std::visit(
              [&](const auto& payload) {
                payload.deliver(*callbacks);
              },
              event);
        } catch (...) {
          if (!first_error) {
            first_error = std::current_exception();
          }
        }
      }
    });
    if (!active_.load()) {
      return {};
    }
    return connection;
  }

  template <typename Handler, typename Submit>
  void submit(Handler& handler, Submit submit) {
    auto stored = handler ? store_handler(handler) : nullptr;
    // Admission and enqueue are ordered with the shutdown request. No new
    // work can be queued on the run loop after native cleanup is requested.
    std::lock_guard lock(handlers_mutex_);
    if (active_.load()) {
      submit(stored ? retain_handler(stored) : nullptr);
    }
  }

  [[nodiscard]] bool begin_shutdown(shutdown_completion_handler& completion) {
    auto stored = completion ? store_handler(completion) : nullptr;
    bool was_active;
    std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> ready;
    {
      std::lock_guard lock(handlers_mutex_);
      if (stored) {
        // Shutdown completions report retirement of the other handlers.
        shutdown_completions_.push_back(std::move(stored));
      }
      was_active = active_.exchange(false);
      ready = take_ready_shutdown_completions();
    }
    post_shutdown_completions(std::move(ready));
    return was_active;
  }

  void finish_shutdown() {
    enqueue_to_dispatcher([weak = weak_from_this()] {
      if (auto self = weak.lock()) {
        self->stop();
        std::shared_ptr<notification_signal> notifications;
        {
          std::lock_guard lock(self->handlers_mutex_);
          notifications.swap(self->notifications_);
        }
        notifications.reset();

        std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> ready;
        {
          std::lock_guard lock(self->handlers_mutex_);
          self->shutdown_drained_ = true;
          ready = self->take_ready_shutdown_completions();
        }
        self->post_shutdown_completions(std::move(ready));
      }
    });
  }

  [[nodiscard]] bool abandon() {
    std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> completions;
    bool needs_cleanup;
    {
      std::lock_guard lock(handlers_mutex_);
      needs_cleanup = active_.exchange(false);
      abandoned_ = true;
      completions.swap(shutdown_completions_);
    }
    return needs_cleanup;
  }

  template <typename Function>
  bool post(Function function) {
    return active_.load() && post_request([function = std::move(function)](dispatcher_state& output) {
             if (output.active_.load()) {
               function(output);
             }
           });
  }

  // Accepted requests still need to deliver cancellation during shutdown.
  template <typename Function>
  bool post_request(Function function) {
    return !abandoned() && enqueue_to_dispatcher([weak = weak_from_this(), function = std::move(function)] {
      if (auto self = weak.lock(); self && !self->abandoned()) {
        function(*self);
      }
    });
  }

  [[nodiscard]] bool abandoned() const noexcept {
    return abandoned_.load();
  }

  void finish_start(start_result& result) {
    if (result.status != start_status::started && result.status != start_status::degraded) {
      return;
    }

    const auto needs_fallback_scan = result.match_registration_error.has_value();
    start_scan_timer(!needs_fallback_scan);
    if (needs_fallback_scan) {
      scan(scan_generation_, result.initial_scan_error);
    }
  }

  void start_scan_timer(bool scan_immediately) {
    // Rescan periodically to recover missed IOKit match or termination notifications.
    // The timer fires immediately on start. Skip that tick if startup scans inline.
    const auto generation = ++scan_generation_;
    scan_on_next_tick_ = scan_immediately;
    scan_timer_.start(
        [weak = weak_from_this(), generation] {
          if (auto self = weak.lock(); self && self->active_.load() && self->scan_generation_ == generation) {
            if (std::exchange(self->scan_on_next_tick_, true)) {
              std::optional<kern_return> scan_error;
              self->scan(generation, scan_error);
            }
          }
        },
        std::chrono::milliseconds(3000));
  }

  void stop() {
    // The timer can already have queued its callback on the dispatcher.
    ++scan_generation_;
    scan_timer_.stop();
    consecutive_scan_misses_.clear();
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

  void post_callback_exception(std::exception_ptr error) {
    // The completion can destroy the monitor. Keep the dispatcher client
    // attached until this exception has been delivered.
    enqueue_to_dispatcher([self = shared_from_this(), error = std::move(error)] {
      std::rethrow_exception(error);
    });
  }

  std::atomic<bool> active_{true};

private:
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
    std::exception_ptr first_error;
    std::shared_ptr<notification_signal> notifications;
    {
      std::lock_guard lock(handlers_mutex_);
      notifications = notifications_;
    }
    if (notifications) {
      (*notifications)(event, scan_callback_error ? *scan_callback_error : first_error);
    }
    if (first_error) {
      std::rethrow_exception(first_error);
    }
  }

  template <typename Handler>
  struct stored_handler final {
    std::weak_ptr<dispatcher_state> tracker;
    Handler callback;
  };

  // Allocate before taking handlers_mutex_. If allocation fails, the caller
  // can destroy the handler without holding the monitor lock.
  template <typename Handler>
  static std::shared_ptr<stored_handler<Handler>> store_handler(Handler& handler) {
    auto storage = std::make_unique<stored_handler<Handler>>();
    // A std::function move can leave the source holding the target.
    storage->callback.swap(handler);
    return std::shared_ptr<stored_handler<Handler>>(storage.release(), [](stored_handler<Handler>* value) {
      auto tracker = std::move(value->tracker);
      delete value;
      if (auto self = tracker.lock()) {
        std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> ready;
        {
          std::lock_guard lock(self->handlers_mutex_);
          --self->retained_handlers_;
          ready = self->take_ready_shutdown_completions();
        }
        self->post_shutdown_completions(std::move(ready));
      }
    });
  }

  // Only handlers admitted under handlers_mutex_ count toward shutdown.
  template <typename Handler>
  std::shared_ptr<Handler> retain_handler(const std::shared_ptr<stored_handler<Handler>>& stored) {
    stored->tracker = weak_from_this();
    ++retained_handlers_;
    return std::shared_ptr<Handler>(stored, &stored->callback);
  }

  // Called with handlers_mutex_ held. Release the lock before queueing or
  // destroying handlers because their capture destructors may re-enter us.
  std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> take_ready_shutdown_completions() {
    if (!shutdown_drained_ || retained_handlers_ != 0 || shutdown_completions_.empty()) {
      return {};
    }
    return std::exchange(shutdown_completions_, {});
  }

  void post_shutdown_completions(std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> completions) {
    for (auto& completion : completions) {
      enqueue_to_dispatcher([weak = weak_from_this(), completion = std::move(completion)] {
        if (auto self = weak.lock(); self && !self->abandoned()) {
          completion->callback();
        }
      });
    }
  }

  void scan(uint64_t generation, std::optional<kern_return>& scan_error) {
    io_iterator_t it = IO_OBJECT_NULL;
    CFRetain(*matching_dictionary_);
    kern_return r = IOServiceGetMatchingServices(type_safe::get(iokit_mach_port::null),
                                                 *matching_dictionary_,
                                                 &it);
    if (!r) {
      scan_error = r;
      // A failed enumeration gives no evidence of absence and breaks the streak.
      for (auto& [id, misses] : consecutive_scan_misses_) {
        misses = 0;
      }
      post([generation, r](dispatcher_state& output) {
        if (output.scan_generation_ == generation) {
          output.report_error("IOServiceGetMatchingServices is failed.", r);
        }
      });
      return;
    }

    auto services = make_services(adopt_iokit_iterator(it));
    std::unordered_set<iokit_registry_entry_id::value_t> current_registry_entry_ids;
    current_registry_entry_ids.reserve(services.size());
    std::exception_ptr first_callback_error;

    for (const auto& service : services) {
      uint64_t raw_id;
      kern_return result = IORegistryEntryGetRegistryEntryID(*service.get(), &raw_id);
      if (!result) {
        if (!scan_error) {
          scan_error = result;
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
  uint64_t scan_generation_{0};
  bool scan_on_next_tick_{true};

  using notification_signal = signal_slot::signal<void(const notification&, std::exception_ptr&)>;
  std::shared_ptr<notification_signal> notifications_{std::make_shared<notification_signal>()};
  std::mutex handlers_mutex_;
  size_t retained_handlers_{0};
  bool shutdown_drained_{false};
  std::vector<std::shared_ptr<stored_handler<shutdown_completion_handler>>> shutdown_completions_;
  std::atomic<bool> abandoned_{false};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer scan_timer_{*this};
};
} // namespace pqrs::osx
