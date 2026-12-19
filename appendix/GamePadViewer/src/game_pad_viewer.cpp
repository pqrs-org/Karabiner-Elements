#include "game_pad_viewer.hpp"
#include "dispatcher_utility.hpp"
#include "environment_variable_utility.hpp"
#include "logger.hpp"
#include "process_lifecycle_manager.hpp"
#include "run_loop_thread_utility.hpp"
#include <atomic>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <unordered_map>

namespace {
std::atomic<game_pad_viewer_hid_value_arrived_callback> hid_value_arrived_callback;
std::atomic<bool> hid_value_monitor_observed;

class hid_value_monitor final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  hid_value_monitor(const hid_value_monitor&) = delete;

  explicit hid_value_monitor(game_pad_viewer_hid_value_arrived_callback callback)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        callback_(callback) {
    dispatcher_client_constructor_guard_.initialize([&] {
      hid_value_monitor_observed = false;

      std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries{
          pqrs::osx::iokit_hid_manager::make_matching_dictionary(
              pqrs::hid::usage_page::generic_desktop,
              pqrs::hid::usage::generic_desktop::joystick),

          pqrs::osx::iokit_hid_manager::make_matching_dictionary(
              pqrs::hid::usage_page::generic_desktop,
              pqrs::hid::usage::generic_desktop::game_pad),
      };

      auto on_device_matched = [this](auto&& registry_entry_id, auto&& device_ptr) {
        if (!device_ptr) {
          return;
        }

        auto device_id = krbn::make_device_id(registry_entry_id);
        auto monitor = std::make_shared<pqrs::osx::iokit_hid_device_events_monitor>(
            pqrs::dispatcher::extra::get_shared_dispatcher(),
            pqrs::cf::run_loop_thread::extra::get_shared_run_loop_thread(),
            *device_ptr);
        auto subscription = monitor->connect({
            .started = [](const auto&) {
              hid_value_monitor_observed = true;
            },
            // .stopped is omitted because the viewer has no UI state to update when monitoring stops.
            // .device_removed is omitted because the HID manager erases the monitor on .device_terminated.
            .input_values_arrived = [this](const auto& input) {
              values_arrived(*input.values);
            },
            // .input_report_arrived is omitted because the viewer plots decoded values.
            .error_occurred = [](const auto& error) {
              krbn::logger::get_logger()->error("{0}: {1}", error.message(), error.code.to_string());
            },
        });
        if (monitor->async_start(kIOHIDOptionsTypeNone, std::chrono::milliseconds(3000)) ==
            pqrs::osx::iokit_hid_device_events_monitor::submission_status::accepted) {
          hid_device_events_monitors_.insert_or_assign(device_id, monitored_device{monitor, std::move(subscription)});
        }
      };

      auto on_device_terminated = [this](auto&& registry_entry_id) {
        hid_device_events_monitors_.erase(krbn::make_device_id(registry_entry_id));
      };

      auto on_error_occurred = [](auto&& message, auto&& kern_return) {
        krbn::logger::get_logger()->error("{0}: {1}", message, kern_return.to_string());
      };

      hid_manager_ = pqrs::osx::iokit_hid_manager::make(weak_dispatcher_, matching_dictionaries, {
                                                                                                     .device_matched = std::move(on_device_matched),
                                                                                                     .device_terminated = std::move(on_device_terminated),
                                                                                                     .error_occurred = std::move(on_error_occurred),
                                                                                                 });
      if (hid_manager_) {
        if (!hid_manager_->async_start()) {
          krbn::logger::get_logger()->error("Failed to start IOKit HID manager");
        }
      } else {
        krbn::logger::get_logger()->error("Failed to create IOKit HID manager");
      }
    });
  }

  ~hid_value_monitor() override {
    detach_from_dispatcher([this] {
      hid_manager_ = nullptr;
      hid_device_events_monitors_.clear();
      hid_value_monitor_observed = false;
    });
  }

private:
  struct monitored_device final {
    pqrs::not_null_shared_ptr_t<pqrs::osx::iokit_hid_device_events_monitor> monitor;
    pqrs::signal_slot::scoped_connection subscription;
  };

  void values_arrived(const std::vector<pqrs::cf::cf_ptr<IOHIDValueRef>>& values) {
    if (!callback_) {
      return;
    }

    for (const auto& value : values) {
      auto v = pqrs::osx::iokit_hid_value(*value);
      auto usage_page = v.get_usage_page();
      auto usage = v.get_usage();
      auto logical_max = v.get_logical_max();
      auto logical_min = v.get_logical_min();

      if (usage_page && usage && logical_max && logical_min) {
        callback_(type_safe::get(*usage_page),
                  type_safe::get(*usage),
                  *logical_max,
                  *logical_min,
                  v.get_integer_value());
      }
    }
  }

  std::unique_ptr<pqrs::osx::iokit_hid_manager> hid_manager_;
  std::unordered_map<krbn::device_id, monitored_device> hid_device_events_monitors_;
  game_pad_viewer_hid_value_arrived_callback callback_;
};

class components_manager final : public pqrs::dispatcher::dispatcher_client {
public:
  components_manager(const components_manager&) = delete;

  components_manager()
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()) {}

  ~components_manager() override {
    detach_from_dispatcher([this] {
      hid_value_monitor_ = nullptr;
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (auto callback = hid_value_arrived_callback.load()) {
        hid_value_monitor_ = std::make_unique<hid_value_monitor>(callback);
      }
    });
  }

private:
  std::unique_ptr<hid_value_monitor> hid_value_monitor_;
};

std::shared_ptr<krbn::dispatcher_utility::scoped_dispatcher_manager> scoped_dispatcher_manager;
std::shared_ptr<krbn::run_loop_thread_utility::scoped_run_loop_thread_manager> scoped_run_loop_thread_manager;
} // namespace

void game_pad_viewer_initialize(game_pad_viewer_hid_value_arrived_callback callback,
                                game_pad_viewer_termination_completion_callback termination_completion_callback) {
  scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::exit);

  auto environment_variables = krbn::environment_variable_utility::load_custom_environment_variables();
  krbn::environment_variable_utility::log(environment_variables);

  hid_value_arrived_callback = callback;

  krbn::process_lifecycle_manager::initialize_shared_instance(
      krbn::process_lifecycle_manager::configuration{
          .components_manager_maker =
              [] {
                return std::make_unique<components_manager>();
              },
          .termination_completion_handler = termination_completion_callback,
      });
  krbn::process_lifecycle_manager::async_start();
}

bool game_pad_viewer_async_request_termination(void) {
  return krbn::process_lifecycle_manager::async_request_termination();
}

void game_pad_viewer_finalize(void) {
  krbn::process_lifecycle_manager::terminate_shared_instance();
  scoped_run_loop_thread_manager = nullptr;
  scoped_dispatcher_manager = nullptr;
}

bool game_pad_viewer_hid_value_monitor_observed(void) {
  return hid_value_monitor_observed;
}
