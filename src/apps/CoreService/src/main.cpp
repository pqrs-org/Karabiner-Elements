#include "core_service/main/agent.hpp"
#include "core_service/main/daemon.hpp"
#include "dispatcher_utility.hpp"
#include "monitor/event_tap_monitor.hpp"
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
    result = geteuid() == 0
                 ? krbn::core_service::main::daemon()
                 : krbn::core_service::main::agent(args);
  }

  // Dispatcher shutdown releases queued completions that may own stopped taps.
  // Wait on the main thread before static resources such as the logger are destroyed.
  krbn::event_tap_monitor::wait_for_pending_stops();
  return result;
}
