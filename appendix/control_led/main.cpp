#include "dispatcher_utility.hpp"
#include "hid_keyboard_caps_lock_led_state_manager.hpp"
#include "iokit_utility.hpp"
#include "run_loop_thread_utility.hpp"
#include "termination_signal_monitor.hpp"
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <pqrs/osx/iokit_return.hpp>

namespace {
class control_led final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  control_led(const control_led&) = delete;

  control_led(krbn::led_state led_state)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()) {
    dispatcher_client_constructor_guard_.initialize([&] {
      std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries{
          pqrs::osx::iokit_hid_manager::make_matching_dictionary(
              pqrs::hid::usage_page::generic_desktop,
              pqrs::hid::usage::generic_desktop::keyboard),
      };

      auto on_device_matched = [this, led_state](auto&& registry_entry_id, auto&& device_ptr) {
        if (device_ptr) {
          auto device_id = krbn::make_device_id(registry_entry_id);
          auto device_name = krbn::iokit_utility::make_device_name_for_log(device_id,
                                                                           *device_ptr);
          krbn::logger::get_logger()->info("{0} is matched.", device_name);

          pqrs::osx::iokit_return r = IOHIDDeviceOpen(*device_ptr, kIOHIDOptionsTypeNone);
          if (!r) {
            std::cerr << "IOHIDDeviceOpen:" << r << " " << device_name << std::endl;
            return;
          }

          pqrs::not_null_shared_ptr_t<krbn::hid_keyboard_caps_lock_led_state_manager> manager =
              std::make_shared<krbn::hid_keyboard_caps_lock_led_state_manager>(*device_ptr);
          caps_lock_led_state_managers_.insert_or_assign(registry_entry_id, manager);

          manager->set_state(led_state);

          manager->async_start();
        }
      };

      auto on_device_terminated = [this](auto&& registry_entry_id) {
        krbn::logger::get_logger()->info("registry_entry_id:{0} is terminated.",
                                         type_safe::get(registry_entry_id));

        caps_lock_led_state_managers_.erase(registry_entry_id);
      };

      hid_manager_ = pqrs::osx::iokit_hid_manager::make(weak_dispatcher_, matching_dictionaries, {
                                                                                                     .device_matched = std::move(on_device_matched),
                                                                                                     .device_terminated = std::move(on_device_terminated),
                                                                                                     .error_occurred = [](const auto& message, const auto& error) {
                                                                                                       krbn::logger::get_logger()->error("{0}: {1}", message, error.to_string());
                                                                                                     },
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

  ~control_led() override {
    detach_from_dispatcher([this] {
      hid_manager_ = nullptr;
      caps_lock_led_state_managers_.clear();
    });
  }

private:
  std::unique_ptr<pqrs::osx::iokit_hid_manager> hid_manager_;
  std::unordered_map<pqrs::osx::iokit_registry_entry_id::value_t, pqrs::not_null_shared_ptr_t<krbn::hid_keyboard_caps_lock_led_state_manager>> caps_lock_led_state_managers_;
};

auto global_wait = pqrs::make_thread_wait();
} // namespace

int main(int argc, const char* argv[]) {
  auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::exit);

  krbn::termination_signal_monitor signal_monitor([](int) {
    global_wait->notify();
  });

  if (geteuid() != 0) {
    krbn::logger::get_logger()->error("control_led requires root privilege.");
  } else {
    if (argc == 1) {
      krbn::logger::get_logger()->error("Usage: control_led on|off");
      krbn::logger::get_logger()->error("  Example: control_led on");
      krbn::logger::get_logger()->error("  Example: control_led off");
    } else {
      auto p = std::make_unique<control_led>(std::string(argv[1]) == "on" ? krbn::led_state::on : krbn::led_state::off);

      // ------------------------------------------------------------

      global_wait->wait_notice();

      // ------------------------------------------------------------

      p = nullptr;
    }
  }

  std::cout << "finished" << std::endl;

  return 0;
}
