#include "dispatcher_utility.hpp"
#include "errors_test.hpp"
#include "manipulator_factory_test.hpp"
#include "manipulator_manager_test.hpp"
#include "run_loop_thread_utility.hpp"

int main() {
  auto pseudo_time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  auto pseudo_dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(pseudo_time_source);
  auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::abort);

  run_errors_test();
  run_manipulator_factory_test();
  run_manipulator_manager_test(pseudo_time_source, pseudo_dispatcher);

  pseudo_dispatcher->terminate();

  return 0;
}
