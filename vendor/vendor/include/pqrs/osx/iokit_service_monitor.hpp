#pragma once

// pqrs::osx::iokit_service_monitor v10.0.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::iokit_service_monitor` can be used safely in a multi-threaded environment.

#include <functional>
#include <memory>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/iokit_iterator.hpp>
#include <pqrs/osx/iokit_object_ptr.hpp>
#include <pqrs/osx/iokit_registry_entry.hpp>
#include <pqrs/osx/iokit_service_monitor/impl/shared_run_loop_thread.hpp>
#include <pqrs/osx/iokit_types.hpp>
#include <pqrs/osx/kern_return.hpp>
#include <vector>

namespace pqrs::osx {
class iokit_service_monitor final {
  struct dispatcher_state;

public:
  using service_matched_handler = std::function<void(iokit_registry_entry_id::value_t, iokit_object_ptr)>;
  using service_terminated_handler = std::function<void(iokit_registry_entry_id::value_t)>;
  using error_handler = std::function<void(const std::string&, kern_return)>;

  struct handlers final {
    service_matched_handler service_matched{};
    service_terminated_handler service_terminated{};
    error_handler error_occurred{};
  };

  iokit_service_monitor(const iokit_service_monitor&) = delete;

  // Initialize once before creating monitors, then terminate after all monitors
  // have been destroyed. The dedicated run loop remains alive across monitor
  // recreation. The failure policy controls what happens if the run loop does
  // not start in time. Duplicate initialization or termination, or termination
  // while monitors still retain run-loop state, aborts.
  static void initialize_shared_run_loop_thread(cf::run_loop_thread::failure_policy failure_policy);
  static void terminate_shared_run_loop_thread();

  // Take an immutable copy of the matching criteria and install handlers before
  // requesting notification registration. Failed native setup is retried on the
  // shared run loop. Return nullptr if the run loop or dispatcher is unavailable,
  // or the dictionary is null, invalid, or cannot be copied.
  // Standard C++ allocation failures can still throw.
  // These handlers belong to the monitor and run on the dispatcher. If one
  // throws, the exception reaches the dispatcher's execution wrapper.
  // Callbacks may begin before make returns.
  [[nodiscard]] static std::unique_ptr<iokit_service_monitor> make(
      std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
      CFDictionaryRef _Nullable matching_dictionary,
      handlers callbacks);

  // Destruction marks delivery inactive, waits for native cleanup on the run
  // loop, then detaches before destroying handlers and other client
  // state. Dispatcher work already in progress may call a handler during
  // cleanup; detach waits for it before destruction returns.
  // Destroying on the run loop or from a notification callback aborts. Destroy
  // the monitor before stopping the dispatcher or shared run loop.
  ~iokit_service_monitor();

private:
  struct run_loop_state;

  iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                        detail::iokit_service_monitor_shared_run_loop_thread::lease run_loop_lease,
                        cf::cf_ptr<CFDictionaryRef> matching_dictionary,
                        handlers callbacks);

  [[nodiscard]] static std::vector<iokit_registry_entry> make_services(const iokit_iterator& iterator);

  std::unique_ptr<dispatcher_state> dispatcher_state_;
  std::unique_ptr<run_loop_state> run_loop_state_;
};
} // namespace pqrs::osx

#include <pqrs/osx/iokit_service_monitor/impl/iokit_service_monitor.hpp>
