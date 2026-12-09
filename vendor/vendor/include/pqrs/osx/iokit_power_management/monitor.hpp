#pragma once

#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_return.hpp>
#include <pqrs/osx/kern_return.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <pqrs/thread_wait.hpp>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pqrs::osx::iokit_power_management {

namespace detail {
// The dispatcher selects a decision. Only the IOKit run loop sends it, so
// the response is serialized with deregistration and closing the port.
class pending_power_response final {
public:
  enum class decision { allow,
                        cancel };
  using power_change_function = std::function<void(io_connect_t, intptr_t)>;

  pending_power_response(
      io_connect_t kernel_port,
      intptr_t notification_id,
      bool can_cancel,
      std::chrono::steady_clock::duration timeout,
      power_change_function allow_power_change = [](auto port, auto id) {
        IOAllowPowerChange(port, id);
      },
      power_change_function cancel_power_change = [](auto port, auto id) {
        IOCancelPowerChange(port, id);
      })
      : kernel_port_(kernel_port), notification_id_(notification_id), can_cancel_(can_cancel), deadline_(std::chrono::steady_clock::now() + timeout), allow_power_change_(std::move(allow_power_change)), cancel_power_change_(std::move(cancel_power_change)) {
  }

  [[nodiscard]] bool try_start_callback() {
    std::lock_guard lock(mutex_);
    if (closed_ || callback_started_ || std::chrono::steady_clock::now() >= deadline_) {
      return false;
    }

    callback_started_ = true;
    return true;
  }

  [[nodiscard]] bool decide(decision value) {
    {
      std::lock_guard lock(mutex_);
      if (closed_ || !callback_started_ || decision_ ||
          std::chrono::steady_clock::now() >= deadline_ ||
          (value == decision::cancel && !can_cancel_)) {
        return false;
      }
      decision_ = value;
    }

    notify_wait();
    return true;
  }

  // Finish on the run loop before it can stop the monitor. Close the response
  // first so a retained handle cannot submit a late or duplicate decision.
  void finish() {
    decision value;
    {
      std::lock_guard lock(mutex_);
      if (closed_) {
        return;
      }
      closed_ = true;
      value = decision_.value_or(decision::allow);
    }

    if (value == decision::cancel) {
      cancel_power_change_(kernel_port_, notification_id_);
    } else {
      allow_power_change_(kernel_port_, notification_id_);
    }
  }

  void notify_wait_if_callback_not_started() {
    {
      std::lock_guard lock(mutex_);
      if (callback_started_) {
        return;
      }
    }

    notify_wait();
  }

  void wait_for_decision() {
    (void)wait_->wait_notice_for(deadline_ - std::chrono::steady_clock::now());
  }

  [[nodiscard]] not_null_shared_ptr_t<thread_wait> get_wait() const {
    return wait_;
  }

  void notify_wait() {
    wait_->notify();
  }

private:
  io_connect_t kernel_port_;
  intptr_t notification_id_;
  bool can_cancel_;
  std::chrono::steady_clock::time_point deadline_;
  power_change_function allow_power_change_;
  power_change_function cancel_power_change_;
  not_null_shared_ptr_t<thread_wait> wait_{make_thread_wait()};
  std::mutex mutex_;
  std::optional<decision> decision_;
  bool callback_started_{false};
  bool closed_{false};
};
} // namespace detail

class monitor final : dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  class lifetime final {};

  static constexpr auto sleep_prevention_wait_timeout = std::chrono::seconds(30);
  // A handler may copy this response to answer later. The return value
  // indicates whether its decision was accepted for delivery to IOKit.
  class sleep_response final {
  public:
    [[nodiscard]] bool allow() const {
      return response_ && response_->decide(detail::pending_power_response::decision::allow);
    }

    [[nodiscard]] bool cancel() const {
      return response_ && response_->decide(detail::pending_power_response::decision::cancel);
    }

  private:
    friend class monitor;

    explicit sleep_response(std::shared_ptr<detail::pending_power_response> response)
        : response_(std::move(response)) {
    }

    std::shared_ptr<detail::pending_power_response> response_;
  };

  using sleep_prevention_handler = std::function<void(sleep_response)>;

  struct handlers final {
    sleep_prevention_handler system_will_sleep{};
    std::function<void()> system_will_power_on{};
    std::function<void()> system_has_powered_on{};
    sleep_prevention_handler can_system_sleep{};
    std::function<void()> system_will_not_sleep{};
    std::function<void(const std::string&)> error_occurred{};
  };

  // Omitted handlers are ignored. Handlers run on the dispatcher thread and
  // must not let exceptions escape. Lvalues are copied. Rvalues are cleared.
  // Connect before async_start and keep the connection while monitoring.
  // Reset or destroy the connection outside its callbacks.
  //
  // The first connected handler for each sleep request owns the response.
  // It can call allow() for either event or cancel() for can_system_sleep.
  // The monitor allows sleep if no decision arrives before the deadline or
  // the monitor is destroyed. Late and duplicate decisions return false.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    return connect(handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    if (!callbacks.system_will_sleep &&
        !callbacks.system_will_power_on &&
        !callbacks.system_has_powered_on &&
        !callbacks.can_system_sleep &&
        !callbacks.system_will_not_sleep &&
        !callbacks.error_occurred) {
      return {};
    }

    auto subscriber = std::make_shared<subscription>(sleep_handlers_, callbacks);
    return notifications_.connect([subscriber = std::move(subscriber)](const notification& event) {
      std::visit([&](const auto& payload) {
        payload.deliver(subscriber->callbacks);
      },
                 event);
    });
  }

  monitor(const monitor&) = delete;

  // Note 1:
  // Creating cf::run_loop_thread instances may rarely prevent CFRunLoop processing from starting,
  // particularly when the system is under heavy load on macOS 26.
  // In that situation, cf::run_loop_thread terminates the process to avoid hanging indefinitely.
  // If monitor owned its own cf::run_loop_thread, repeated monitor construction would also repeatedly expose that failure path.
  // For that reason, cf::run_loop_thread is injected from the outside.
  //
  // Note 2:
  // If `async_start` has been called, destroy `monitor` before terminating `run_loop_thread`.
  monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
          not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread)
      : dispatcher_client(weak_dispatcher),
        run_loop_thread_(std::move(run_loop_thread)) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~monitor() override {
    // dispatcher_client

    detach_from_dispatcher();
    wake_pending_power_responses();
    lifetime_.reset();

    // `registered_` covers cleanup after start() has finished.
    // `run_loop_tasks_` covers queued or running start()/stop() before registration state is updated.
    if (registered_ ||
        *run_loop_tasks_ > 0) {
      if (CFRunLoopGetCurrent() == run_loop_thread_->get_run_loop()) {
        stop();
      } else {
        not_null_shared_ptr_t<thread_wait> wait = make_thread_wait();
        run_loop_thread_->enqueue(^{
          stop();
          wait->notify();
        });
        wait->wait_notice();
      }
    }
  }

  void async_start() {
    auto run_loop_tasks = run_loop_tasks_;
    ++(*run_loop_tasks);

    auto weak_lifetime = std::weak_ptr<lifetime>(lifetime_);
    run_loop_thread_->enqueue(^{
      if (weak_lifetime.lock()) {
        start();
      }
      --(*run_loop_tasks);
    });
  }

  void async_stop() {
    auto run_loop_tasks = run_loop_tasks_;
    ++(*run_loop_tasks);

    auto weak_lifetime = std::weak_ptr<lifetime>(lifetime_);
    run_loop_thread_->enqueue(^{
      if (weak_lifetime.lock()) {
        stop();
      }
      --(*run_loop_tasks);
    });
  }

private:
  using pending_power_response_ptr = not_null_shared_ptr_t<detail::pending_power_response>;

  using sleep_handler_member = sleep_prevention_handler handlers::*;

  // Check sleep-handler availability without emitting on the IOKit run loop.
  // Subscribers that only observe wake or error events need no sleep response.
  struct sleep_handler_counts {
    std::atomic<std::size_t> will_sleep{};
    std::atomic<std::size_t> can_sleep{};
  };

  struct subscription final {
    subscription(std::shared_ptr<sleep_handler_counts> counts, handlers& source)
        : counts(std::move(counts)) {
      callbacks.system_will_sleep.swap(source.system_will_sleep);
      callbacks.system_will_power_on.swap(source.system_will_power_on);
      callbacks.system_has_powered_on.swap(source.system_has_powered_on);
      callbacks.can_system_sleep.swap(source.can_system_sleep);
      callbacks.system_will_not_sleep.swap(source.system_will_not_sleep);
      callbacks.error_occurred.swap(source.error_occurred);
      if (callbacks.system_will_sleep) {
        ++this->counts->will_sleep;
      }
      if (callbacks.can_system_sleep) {
        ++this->counts->can_sleep;
      }
    }

    ~subscription() {
      if (callbacks.system_will_sleep) {
        --counts->will_sleep;
      }
      if (callbacks.can_system_sleep) {
        --counts->can_sleep;
      }
    }

    const std::shared_ptr<sleep_handler_counts> counts;
    handlers callbacks;
  };

  struct sleep_notification {
    sleep_handler_member _Nonnull handler;
    const pending_power_response_ptr& response;

    void deliver(const handlers& callbacks) const {
      if (const auto& callback = callbacks.*handler; callback && response->try_start_callback()) {
        callback(sleep_response{response.get()});
      }
    }
  };

  struct power_notification {
    std::function<void()> handlers::* _Nonnull handler;

    void deliver(const handlers& callbacks) const {
      if (const auto& callback = callbacks.*handler) {
        callback();
      }
    }
  };

  struct error_notification {
    const std::string& message;

    void deliver(const handlers& callbacks) const {
      if (callbacks.error_occurred) {
        callbacks.error_occurred(message);
      }
    }
  };

  using notification = std::variant<sleep_notification, power_notification, error_notification>;

  void wake_pending_power_responses() {
    std::vector<pending_power_response_ptr> responses;

    {
      std::lock_guard<std::mutex> lock(pending_power_responses_mutex_);

      responses.reserve(pending_power_responses_.size());
      for (const auto& response : pending_power_responses_) {
        responses.push_back(response);
      }

      pending_power_responses_.clear();
    }

    for (const auto& response : responses) {
      // The run loop wakes and finishes the response before stopping.
      response->notify_wait();
    }
  }

  void handle_sleep_prevention_message(sleep_handler_member _Nonnull handler,
                                       void* _Nullable message_argument) {
    auto notification_id = reinterpret_cast<intptr_t>(message_argument);
    auto kernel_port = kernel_port_;

    const bool can_cancel = handler == &handlers::can_system_sleep;
    const auto& subscribers = can_cancel ? sleep_handlers_->can_sleep : sleep_handlers_->will_sleep;
    if (subscribers.load() == 0) {
      IOAllowPowerChange(kernel_port,
                         notification_id);
      return;
    }

    pending_power_response_ptr response = std::make_shared<detail::pending_power_response>(
        kernel_port, notification_id, can_cancel, sleep_prevention_wait_timeout);

    {
      std::lock_guard<std::mutex> lock(pending_power_responses_mutex_);
      pending_power_responses_.insert(response);
    }

    if (enqueue_to_dispatcher([this, handler, response] {
          notifications_(sleep_notification{handler, response});
          // A subscription may have disconnected after this request was queued.
          response->notify_wait_if_callback_not_started();
        })) {
      // Stop blocking the IOKit power callback after the expected response window.
      response->wait_for_decision();
    }

    // Always finish the response before processing a queued stop.
    response->finish();

    {
      std::lock_guard<std::mutex> lock(pending_power_responses_mutex_);
      pending_power_responses_.erase(response);
    }
  }

  // This method is executed in run_loop_thread_.
  void start() {
    if (kernel_port_) {
      return;
    }

    kernel_port_ = IORegisterForSystemPower(
        reinterpret_cast<void*>(this),
        &notification_port_,
        [](void* refcon,
           io_service_t service,
           uint32_t message_type,
           void* message_argument) {
          auto self = reinterpret_cast<monitor*>(refcon);
          if (self) {
            self->callback(message_type,
                           message_argument);
          }
        },
        &notifier_);
    if (!kernel_port_) {
      enqueue_to_dispatcher([this] {
        const std::string message("IORegisterForSystemPower is failed.");
        notifications_(error_notification{message});
      });
      return;
    }

    if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
      run_loop_thread_->add_source(loop_source);
      registered_ = true;
    } else {
      cleanup_registration();

      enqueue_to_dispatcher([this] {
        const std::string message("IONotificationPortGetRunLoopSource is failed.");
        notifications_(error_notification{message});
      });
      return;
    }
  }

  void stop() {
    // The next registration must not deliver any notifications queued by this one.
    ++registration_generation_;
    cleanup_registration();
  }

  // This method must be executed in run_loop_thread_.
  void cleanup_registration() {
    if (notifier_) {
      iokit_return r = IODeregisterForSystemPower(&notifier_);
      if (!r) {
        enqueue_to_dispatcher([this, r] {
          const auto message = std::string("IODeregisterForSystemPower is failed: ") + r.to_string();
          notifications_(error_notification{message});
        });
      }

      notifier_ = IO_OBJECT_NULL;
    }

    if (kernel_port_) {
      kern_return r = IOServiceClose(kernel_port_);
      if (!r) {
        enqueue_to_dispatcher([this, r] {
          const auto message = std::string("IOServiceClose is failed: ") + r.to_string();
          notifications_(error_notification{message});
        });
      }

      kernel_port_ = 0;
    }

    if (notification_port_) {
      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread_->remove_source(loop_source);
      }

      IONotificationPortDestroy(notification_port_);
      notification_port_ = nullptr;
    }

    registered_ = false;
  }

  void enqueue_power_notification(std::function<void()> handlers::* _Nonnull handler) {
    const auto generation = registration_generation_.load();
    enqueue_to_dispatcher([this, handler, generation] {
      if (generation == registration_generation_.load()) {
        notifications_(power_notification{handler});
      }
    });
  }

  void callback(uint32_t message_type,
                void* _Nullable message_argument) {
    switch (message_type) {
      case kIOMessageSystemWillSleep:
        handle_sleep_prevention_message(&handlers::system_will_sleep,
                                        message_argument);
        break;

      case kIOMessageSystemWillPowerOn:
        enqueue_power_notification(&handlers::system_will_power_on);
        break;

      case kIOMessageSystemHasPoweredOn:
        enqueue_power_notification(&handlers::system_has_powered_on);
        break;

      case kIOMessageCanSystemSleep:
        handle_sleep_prevention_message(&handlers::can_system_sleep,
                                        message_argument);
        break;

      case kIOMessageSystemWillNotSleep:
        enqueue_power_notification(&handlers::system_will_not_sleep);
        break;
    }
  }

  const std::shared_ptr<sleep_handler_counts> sleep_handlers_ = std::make_shared<sleep_handler_counts>();
  signal_slot::signal<void(const notification&)> notifications_;

  not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread_;

  std::shared_ptr<lifetime> lifetime_{std::make_shared<lifetime>()};
  not_null_shared_ptr_t<std::atomic<std::size_t>> run_loop_tasks_{std::make_shared<std::atomic<std::size_t>>(0)};
  std::atomic<bool> registered_{false};
  std::atomic<std::uint64_t> registration_generation_{0};
  std::mutex pending_power_responses_mutex_;
  std::unordered_set<pending_power_response_ptr> pending_power_responses_;

  IONotificationPortRef _Nullable notification_port_{nullptr};
  io_connect_t kernel_port_{0};
  io_object_t notifier_{IO_OBJECT_NULL};
};

} // namespace pqrs::osx::iokit_power_management
