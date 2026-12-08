#include "../../../../src/apps/ConsoleUserServer/include/console_user_server/settings_window_guidance_manager.hpp"
#include <boost/ut.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/thread_wait.hpp>

namespace {
struct core_service_daemon_state_initialization_parameters final {
  bool iohid_listen_event_allowed;
  bool accessibility_process_trusted;
  std::optional<bool> driver_activated = std::nullopt;
  std::optional<bool> virtual_hid_device_service_client_connected = std::nullopt;
};

krbn::settings_window_guidance_context make_guidance_context(std::optional<bool> enabled,
                                                             std::optional<bool> running) {
  auto context = krbn::settings_window_guidance_context();
  context.set_core_daemons_enabled(enabled);
  context.set_core_agents_enabled(enabled);
  context.set_core_daemons_running(running);
  context.set_core_agents_running(running);
  return context;
}

krbn::core_service_daemon_state make_core_service_daemon_state(const core_service_daemon_state_initialization_parameters& parameters) {
  auto permission_check_result = krbn::core_service_permission_check_result();
  permission_check_result.set_iohid_listen_event_allowed(parameters.iohid_listen_event_allowed);
  permission_check_result.set_accessibility_process_trusted(parameters.accessibility_process_trusted);

  auto core_service_daemon_state = krbn::core_service_daemon_state();
  core_service_daemon_state.set_bundle_permission_check_result(permission_check_result);
  core_service_daemon_state.set_driver_activated(parameters.driver_activated);
  core_service_daemon_state.set_virtual_hid_device_service_client_connected(parameters.virtual_hid_device_service_client_connected);

  return core_service_daemon_state;
}

struct manager_test_context final {
  struct initialization_parameters final {
    std::optional<bool> enabled;
    std::optional<bool> running;
    krbn::console_user_server::settings_window_guidance_manager::launch_settings_handler launch_settings_handler = [] {};
  };

  manager_test_context(const initialization_parameters& parameters)
      : current_context(make_guidance_context(parameters.enabled,
                                              parameters.running)),
        manager(pqrs::make_weak(dispatcher), [this] {
          return current_context;
        },
                parameters.launch_settings_handler, [this] {
                  return awake_time_now();
                }) {
    time_source->set_now(pqrs::dispatcher::time_point(std::chrono::milliseconds(0)));
    awake_time_source->set_now(pqrs::dispatcher::time_point(std::chrono::milliseconds(0)));
  }

  void wait_until(std::chrono::milliseconds ms) {
    wait_until(ms, ms);
  }

  krbn::awake_time_point awake_time_now() const {
    return krbn::awake_time_point(
        awake_time_source->now().time_since_epoch());
  }

  void wait_until(std::chrono::milliseconds dispatcher_ms,
                  std::chrono::milliseconds awake_ms) {
    auto wait = pqrs::make_thread_wait();
    auto when = pqrs::dispatcher::time_point(dispatcher_ms + std::chrono::milliseconds(1));

    awake_time_source->set_now(pqrs::dispatcher::time_point(awake_ms));
    time_source->set_now(when);
    boost::ut::expect(manager.enqueue_to_dispatcher(
        [wait] {
          wait->notify();
        },
        when));
    wait->wait_notice();
  }

  pqrs::not_null_shared_ptr_t<pqrs::dispatcher::pseudo_time_source> time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  pqrs::not_null_shared_ptr_t<pqrs::dispatcher::pseudo_time_source> awake_time_source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  pqrs::not_null_shared_ptr_t<pqrs::dispatcher::dispatcher> dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source.get(),
                                                                                                                        pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  krbn::settings_window_guidance_context current_context;
  krbn::console_user_server::settings_window_guidance_manager manager;
};
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "settings_window_guidance_context wire format only exposes running states"_test = [] {
    auto context = make_guidance_context(true, false);
    context.set_core_agents_running(std::nullopt);
    const auto json = nlohmann::json(context);
    expect(json == nlohmann::json({
                       {"core_daemons_running", false},
                       {"core_agents_running", nullptr},
                   }));
    // Serializing the context must not alter the server's enabled-state decisions.
    expect(context.services_enabled() == std::optional<bool>(true));
    expect(context.services_running() == std::optional<bool>(false));

    const auto decoded = json.get<krbn::settings_window_guidance_context>();
    expect(decoded.get_core_daemons_running() == std::optional<bool>(false));
    expect(!decoded.get_core_agents_running().has_value());
    expect(!decoded.get_core_daemons_enabled().has_value());
    expect(!decoded.get_core_agents_enabled().has_value());
  };

  "settings_window_guidance_manager services_not_running"_test = [] {
    auto launch_count = 0;
    auto c = manager_test_context(
        manager_test_context::initialization_parameters{
            .enabled = true,
            .running = false,
            .launch_settings_handler = [&launch_count] {
              ++launch_count;
            },
        });

    c.manager.async_start();

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(9000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(12000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::services_not_running);
    expect(launch_count == 1_i);
  };

  "settings_window_guidance_manager services_not_running starts counting when services become enabled"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = false,
        .running = false,
    });
    c.manager.async_start();

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::services);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(30000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::services);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.current_context.set_core_daemons_enabled(true);
    c.current_context.set_core_agents_enabled(true);

    c.wait_until(std::chrono::milliseconds(33000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(39000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(45000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::services_not_running);
  };

  "settings_window_guidance_manager services_not_running ignores short downtime"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.current_context.set_core_daemons_running(false);
    c.current_context.set_core_agents_running(false);

    c.wait_until(std::chrono::milliseconds(5000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.current_context.set_core_daemons_running(true);
    c.current_context.set_core_agents_running(true);

    c.wait_until(std::chrono::milliseconds(12000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager services_not_running ignores time spent asleep"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = false,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.wait_until(std::chrono::minutes(17),
                 std::chrono::seconds(1));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::minutes(17) + std::chrono::seconds(12),
                 std::chrono::seconds(12));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::services_not_running);
  };

  "settings_window_guidance_manager setup stays none when services state becomes nullopt"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.current_context.set_core_daemons_enabled(std::nullopt);
    c.current_context.set_core_agents_enabled(std::nullopt);
    c.current_context.set_core_daemons_running(std::nullopt);
    c.current_context.set_core_agents_running(std::nullopt);

    c.wait_until(std::chrono::milliseconds(3000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager accessibility setup"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = false,
        .accessibility_process_trusted = false,
    }));

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::accessibility);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager input_monitoring setup"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = false,
        .accessibility_process_trusted = true,
    }));

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::input_monitoring);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager driver_extension setup"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = true,
        .accessibility_process_trusted = true,
        .driver_activated = false,
    }));

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(3000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::driver_extension);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager driver_extension setup ignores short deactivation"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = true,
        .accessibility_process_trusted = true,
        .driver_activated = false,
    }));

    c.wait_until(std::chrono::milliseconds(1000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = true,
        .accessibility_process_trusted = true,
        .driver_activated = true,
    }));

    c.wait_until(std::chrono::milliseconds(5000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::none);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);
  };

  "settings_window_guidance_manager virtual HID device disconnection ignores time spent asleep"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    c.manager.async_update_core_service_daemon_state(make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = true,
        .accessibility_process_trusted = true,
        .virtual_hid_device_service_client_connected = false,
    }));
    c.wait_until(std::chrono::milliseconds(0));

    c.wait_until(std::chrono::minutes(17),
                 std::chrono::seconds(1));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::minutes(17) + std::chrono::seconds(12),
                 std::chrono::seconds(12));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::virtual_hid_device_service_client_not_connected);
  };

  "settings_window_guidance_manager karabiner.json parse error alert"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    auto core_service_daemon_state = krbn::core_service_daemon_state();
    core_service_daemon_state.set_karabiner_json_parse_error_message("parse error");
    c.manager.async_update_core_service_daemon_state(core_service_daemon_state);

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(3000));

    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::karabiner_json_parse_error);
  };

  "settings_window_guidance_manager karabiner.json parse error alert takes priority over setup"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });
    c.manager.async_start();
    c.wait_until(std::chrono::milliseconds(0));

    auto core_service_daemon_state = make_core_service_daemon_state(core_service_daemon_state_initialization_parameters{
        .iohid_listen_event_allowed = false,
        .accessibility_process_trusted = false,
    });
    core_service_daemon_state.set_karabiner_json_parse_error_message("parse error");
    c.manager.async_update_core_service_daemon_state(core_service_daemon_state);

    c.wait_until(std::chrono::milliseconds(0));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::accessibility);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::none);

    c.wait_until(std::chrono::milliseconds(3000));

    expect(c.manager.get_guidance_state().get_current_setup() == krbn::settings_window_guidance_setup::accessibility);
    expect(c.manager.get_guidance_state().get_current_alert() == krbn::settings_window_guidance_alert::karabiner_json_parse_error);
  };

  "settings_window_guidance_manager karabiner.json permission errors"_test = [] {
    auto c = manager_test_context(manager_test_context::initialization_parameters{
        .enabled = true,
        .running = true,
    });

    auto initial_state = c.manager.get_guidance_state();
    expect(initial_state.get_console_user_server_karabiner_json_permission_error() == std::nullopt);
    expect(initial_state.get_core_service_daemon_state().get_karabiner_json_permission_error() == std::nullopt);

    c.manager.async_update_console_user_server_karabiner_json_permission_error(true);

    auto core_service_daemon_state = krbn::core_service_daemon_state();
    core_service_daemon_state.set_karabiner_json_permission_error(true);
    c.manager.async_update_core_service_daemon_state(core_service_daemon_state);

    c.wait_until(std::chrono::milliseconds(0));

    auto state = c.manager.get_guidance_state();
    expect(state.get_console_user_server_karabiner_json_permission_error() == std::optional<bool>(true));
    expect(state.get_core_service_daemon_state().get_karabiner_json_permission_error() == std::optional<bool>(true));

    auto decoded = nlohmann::json(state).get<krbn::settings_window_guidance_state>();
    expect(decoded.get_console_user_server_karabiner_json_permission_error() == std::optional<bool>(true));
    expect(decoded.get_core_service_daemon_state().get_karabiner_json_permission_error() == std::optional<bool>(true));
  };

  return 0;
}
