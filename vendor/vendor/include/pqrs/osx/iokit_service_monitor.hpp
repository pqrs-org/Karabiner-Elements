#pragma once

// pqrs::osx::iokit_service_monitor v7.0.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::iokit_service_monitor` can be used safely in a multi-threaded environment.

#include <functional>
#include <memory>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_iterator.hpp>
#include <pqrs/osx/iokit_object_ptr.hpp>
#include <pqrs/osx/iokit_registry_entry.hpp>
#include <pqrs/osx/iokit_types.hpp>
#include <pqrs/osx/kern_return.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <vector>

namespace pqrs::osx {
class iokit_service_monitor final {
  struct dispatcher_state;

public:
  enum class start_status {
    started,
    degraded, // One or both notifications failed to register. Periodic scanning fills in.
    failed,
    cancelled,
  };

  struct start_result final {
    start_status status;
    std::optional<kern_return> setup_error{};
    std::optional<kern_return> match_registration_error{};
    std::optional<kern_return> termination_registration_error{};
    // First enumeration or registry entry ID error in the initial fallback scan.
    std::optional<kern_return> initial_scan_error{};
  };

  enum class stop_status {
    stopped,
    cancelled,
  };

  using start_completion_handler = std::function<void(start_result)>;
  using stop_completion_handler = std::function<void(stop_status)>;
  using shutdown_completion_handler = std::function<void()>;
  using service_matched_handler = std::function<void(iokit_registry_entry_id::value_t, iokit_object_ptr)>;
  using service_terminated_handler = std::function<void(iokit_registry_entry_id::value_t)>;
  using error_handler = std::function<void(const std::string&, kern_return)>;

  struct handlers final {
    service_matched_handler service_matched{};
    service_terminated_handler service_terminated{};
    error_handler error_occurred{};

  private:
    friend struct dispatcher_state;

    void swap(handlers& other) noexcept {
      service_matched.swap(other.service_matched);
      service_terminated.swap(other.service_terminated);
      error_occurred.swap(other.error_occurred);
    }
  };

  // Subscription handlers run on the dispatcher. If a handler destroys
  // the monitor, that handler can finish and later handlers are skipped.
  // If handlers throw, delivery continues and the first exception is rethrown
  // on the dispatcher after delivery of the notification or the current scan.
  // Once stored, subscription and completion handlers are destroyed on a
  // background queue when their last reference is released. This includes
  // handlers rejected because shutdown has already begun.
  // Omitted handlers are ignored. The returned handle owns the whole subscription.
  // Copy lvalue handlers and transfer rvalue handlers into the subscription.
  // Reset or destroy the handle outside its callbacks to disconnect and wait for delivery.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks);
  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks);

  iokit_service_monitor(const iokit_service_monitor&) = delete;

  // Creating cf::run_loop_thread instances may rarely prevent CFRunLoop processing from starting,
  // particularly when the system is under heavy load on macOS 26.
  // In that situation, cf::run_loop_thread terminates the process to avoid hanging indefinitely.
  // If monitor owned its own cf::run_loop_thread, repeated monitor construction would also repeatedly expose that failure path.
  // For that reason, cf::run_loop_thread is injected from the outside.
  // Matching criteria must form a property list and remain unchanged during
  // construction. The monitor takes an immutable deep copy and throws
  // std::invalid_argument if the dictionary is not a property list.
  iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                        pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                        CFDictionaryRef _Nonnull matching_dictionary);

  // Destruction disables delivery and schedules native cleanup without
  // waiting for it. Before stopping either injected worker, complete
  // async_shutdown while the monitor and both workers are still alive.
  // This ordering also applies after async_stop, even without subscriptions
  // or completion handlers.
  ~iokit_service_monitor();

  // Completion handlers are copied from lvalues and transferred from rvalues.
  // They run on the dispatcher. Keep both worker threads
  // running through completion. Shutdown cancels accepted start/stop requests
  // whose completion has not begun delivery and reports cancelled on the
  // dispatcher. Requests submitted after shutdown begins are ignored.
  // Pending handlers are discarded if the monitor is destroyed or the
  // dispatcher becomes unavailable.
  //
  // A non-cancelled start result follows registration attempts and delivery
  // of initial matches. If match registration fails, the monitor first tries
  // a fallback scan and reports any scan failure in initial_scan_error.
  // Periodic scans continue even if the initial fallback scan fails.
  void async_start(const start_completion_handler& completion);
  void async_start(start_completion_handler&& completion = {});

  // A stopped result follows native notification unregistration and delivery
  // or invalidation of queued notifications from that session.
  void async_stop(const stop_completion_handler& completion);
  void async_stop(stop_completion_handler&& completion = {});

  // Permanently stop monitoring and disconnect subscriptions. Complete on the
  // dispatcher after native cleanup and destruction of subscription and
  // start/stop handlers accepted before shutdown. Further shutdown handlers
  // observe the same completion.
  //
  // Keep the monitor, dispatcher, and run loop alive until completion. Do not
  // synchronously wait for shutdown on either worker or in a capture destructor.
  // Shutdown handlers themselves are outside this release barrier.
  void async_shutdown(const shutdown_completion_handler& completion);
  void async_shutdown(shutdown_completion_handler&& completion = {});

private:
  struct run_loop_state;

  iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                        pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                        cf::cf_ptr<CFDictionaryRef> matching_dictionary);

  [[nodiscard]] static std::vector<iokit_registry_entry> make_services(const iokit_iterator& iterator);

  pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state_;
  pqrs::not_null_shared_ptr_t<run_loop_state> run_loop_state_;
};
} // namespace pqrs::osx

#include <pqrs/osx/iokit_service_monitor/impl/iokit_service_monitor.hpp>
