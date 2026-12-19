#include "core_service/daemon/device_grabber_details/shared_logitech_hidpp_run_loop_thread.hpp"
#include "core_service/main/agent.hpp"
#include "core_service/main/daemon.hpp"
#include "dispatcher_utility.hpp"
#include "monitor/shared_event_tap_run_loop_thread.hpp"
#include "run_loop_thread_utility.hpp"
#include <IOKit/hidsystem/IOHIDLib.h>
#include <pqrs/osx/process_info.hpp>
#include <vector>

int main(int argc, const char* argv[]) {
  std::vector<std::string> args;
  args.reserve(static_cast<std::size_t>(argc));

  for (int i = 0; i < argc; ++i) {
    args.emplace_back(argv[i]);
  }

  int result;
  {
    auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
    auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
        pqrs::cf::run_loop_thread::failure_policy::exit);

    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, SIG_IGN);

    umask(0022);

    pqrs::osx::process_info::enable_sudden_termination();

    // LaunchDaemons run as root and LaunchAgents run as the user.
    if (geteuid() == 0) {
      krbn::core_service::daemon::device_grabber_details::shared_logitech_hidpp_run_loop_thread::scoped_manager hidpp_run_loop(
          pqrs::cf::run_loop_thread::failure_policy::exit);
      krbn::shared_event_tap_run_loop_thread::scoped_manager event_tap_run_loop(
          pqrs::cf::run_loop_thread::failure_policy::exit);
      result = krbn::core_service::main::daemon();
    } else {
      result = krbn::core_service::main::agent(args);
    }
  }

  return result;
}
