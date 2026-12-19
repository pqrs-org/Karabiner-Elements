#pragma once

#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>

namespace krbn {
class run_loop_thread_utility {
public:
  class scoped_run_loop_thread_manager final {
  public:
    scoped_run_loop_thread_manager(pqrs::cf::run_loop_thread::failure_policy failure_policy) {
      pqrs::cf::run_loop_thread::extra::initialize_shared_run_loop_thread(
          failure_policy,
          pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

      bool service_monitor_initialized = false;
      try {
        get_power_management_run_loop_thread() = std::make_shared<pqrs::cf::run_loop_thread>(
            failure_policy,
            pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
        pqrs::osx::iokit_service_monitor::initialize_shared_run_loop_thread(failure_policy);
        service_monitor_initialized = true;
        pqrs::osx::iokit_hid_device_events_monitor::initialize_shared_run_loop_thread(failure_policy);
      } catch (...) {
        // The destructor is not called if construction fails.
        if (service_monitor_initialized) {
          pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
        }
        if (get_power_management_run_loop_thread()) {
          get_power_management_run_loop_thread()->terminate();
          get_power_management_run_loop_thread() = nullptr;
        }
        pqrs::cf::run_loop_thread::extra::terminate_shared_run_loop_thread();
        throw;
      }
    }

    ~scoped_run_loop_thread_manager() {
      pqrs::osx::iokit_hid_device_events_monitor::terminate_shared_run_loop_thread();
      pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
      if (get_power_management_run_loop_thread()) {
        get_power_management_run_loop_thread()->terminate();
        get_power_management_run_loop_thread() = nullptr;
      }

      pqrs::cf::run_loop_thread::extra::terminate_shared_run_loop_thread();
    }
  };

  [[nodiscard]] static pqrs::not_null_shared_ptr_t<scoped_run_loop_thread_manager> initialize_scoped_run_loop_thread_manager(pqrs::cf::run_loop_thread::failure_policy failure_policy) {
    return std::make_shared<scoped_run_loop_thread_manager>(failure_policy);
  }

  // pqrs::osx::iokit_power_management::monitor blocks in the system_will_sleep process until ready to sleep.
  // To allow shared_run_loop_thread to be used to prepare for sleep, pqrs::osx::iokit_power_management::monitor uses an independent run_loop_thread.
  [[nodiscard]] static std::shared_ptr<pqrs::cf::run_loop_thread>& get_power_management_run_loop_thread() {
    static std::shared_ptr<pqrs::cf::run_loop_thread> p;
    return p;
  }
};
} // namespace krbn
