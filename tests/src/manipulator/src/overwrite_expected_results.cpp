#include "../../share/manipulator_helper.hpp"
#include "dispatcher_utility.hpp"
#include "run_loop_thread_utility.hpp"

int main() {
  auto pseudo_time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  auto pseudo_dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(pseudo_time_source);
  auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::abort);

  auto helper = std::make_unique<krbn::unit_testing::manipulator_helper>(pseudo_time_source, pseudo_dispatcher);

  helper->run_tests("json/manipulator_manager/test_cases",
                    krbn::unit_testing::manipulator_helper::result_type::event_queue,
                    true);

  helper = nullptr;
  pseudo_dispatcher->terminate();

  return 0;
}
