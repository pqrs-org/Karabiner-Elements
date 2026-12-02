#include "../../share/manipulator_helper.hpp"
#include "dispatcher_utility.hpp"
#include "manipulator/manipulators/post_event_to_virtual_devices/post_event_to_virtual_devices.hpp"
#include "run_loop_thread_utility.hpp"

int main() {
  auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::abort);

  auto helper = std::make_unique<krbn::unit_testing::manipulator_helper>();

  helper->run_tests("json/test_cases",
                    krbn::unit_testing::manipulator_helper::result_type::virtual_device_reports,
                    true);

  helper = nullptr;

  return 0;
}
