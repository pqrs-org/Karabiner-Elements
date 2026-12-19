#pragma once

// `krbn::console_user_server::components_manager` can be used safely in a multi-threaded environment.

#include "application_launcher.hpp"
#include "console_user_server/ui_bridge.hpp"
#include "constants.hpp"
#include "core_service_daemon_client.hpp"
#include "logger.hpp"
#include "monitor/configuration_monitor.hpp"
#include "process_lifecycle_manager.hpp"
#include "receiver.hpp"
#include "services_utility.hpp"
#include "settings_window_guidance_manager.hpp"
#include "software_function_handler.hpp"
#include "update_check_scheduler.hpp"
#include <filesystem>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/input_source_monitor.hpp>
#include <pqrs/osx/session.hpp>
#include <pqrs/osx/system_preferences_monitor.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace krbn::console_user_server {
class components_manager final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  components_manager(const components_manager&) = delete;

  components_manager(std::shared_ptr<ui_bridge> ui_bridge,
                     std::weak_ptr<update_check_scheduler> weak_update_check_scheduler)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        session_monitor_(std::make_unique<pqrs::osx::session::monitor>(weak_dispatcher_)),
        configuration_monitor_(std::make_unique<configuration_monitor>(constants::get_user_core_configuration_file_path().string(),
                                                                       geteuid(),
                                                                       core_configuration::error_handling::loose)),
        settings_window_guidance_manager_dispatcher_time_source_(std::make_shared<pqrs::dispatcher::hardware_time_source>()),
        settings_window_guidance_manager_dispatcher_(std::make_shared<pqrs::dispatcher::dispatcher>(
            settings_window_guidance_manager_dispatcher_time_source_,
            pqrs::osx::autorelease_pool::execute_with_autorelease_pool)),
        settings_window_guidance_manager_(std::make_shared<settings_window_guidance_manager>(settings_window_guidance_manager_dispatcher_,
                                                                                             settings_window_guidance_manager::make_default_guidance_context_maker())),
        software_function_handler_(std::make_shared<software_function_handler>()),
        weak_update_check_scheduler_(weak_update_check_scheduler),
        ui_bridge_(std::move(ui_bridge)) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          configuration_monitor_connections_.add(configuration_monitor_->core_configuration_updated.connect([this](auto&& weak_core_configuration) {
            if (auto core_configuration = weak_core_configuration.lock()) {
              core_configuration_ = core_configuration;

              if (core_configuration->get_machine_specific().get_entry().get_enable_multitouch_extension()) {
                services_utility::register_multitouch_extension_agent();
              } else {
                services_utility::unregister_multitouch_extension_agent();
              }

              publish_ui_state(core_configuration.get());
            }
          }));

          configuration_monitor_connections_.add(configuration_monitor_->load_state_changed.connect([this](auto load_state) {
            settings_window_guidance_manager_->async_update_console_user_server_karabiner_json_permission_error(
                load_state == core_configuration::core_configuration::load_state::permission_error);

            if (load_state != core_configuration::core_configuration::load_state::loaded) {
              core_configuration_ = nullptr;
              publish_ui_state(nullptr);
            }
          }));

          select_profile_connection_ = ui_bridge_->profile_selection_requested.connect([this](auto index) {
            if (core_configuration_) {
              core_configuration_->select_profile(index);
              core_configuration_->sync_save_to_file();
              publish_ui_state(core_configuration_.get());
            }
          });

          // Publish the language resolved in the logged-in user's Swift UI process.
          resolved_ui_language_connection_ = ui_bridge_->resolved_ui_language_changed.connect([this](const auto& language) {
            if (core_service_daemon_client_) {
              core_service_daemon_client_->async_set_variables({{"system.ui_language", language}});
            }
          });

          //
          // session_monitor_
          //

          session_monitor_connection_ = session_monitor_->connect({
              .on_console_changed = [this](auto&& on_console) {
                logger::get_logger()->debug("on_console_changed: on_console:{}", on_console);

                on_console_ = on_console;

                stop_core_service_daemon_client();
                start_core_service_daemon_client();
              },
          });
        },
        [this] {
          cleanup();
        });
  }

  ~components_manager() override {
    detach_from_dispatcher([this] {
      cleanup();
      publish_ui_state(nullptr);
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      session_monitor_->async_start(std::chrono::milliseconds(1000));
      configuration_monitor_->async_start();
      settings_window_guidance_manager_->async_start();
      start_receiver();
    });
  }

private:
  void start_receiver() {
    receiver_connection_.reset();
    receiver_ = std::make_unique<receiver>(settings_window_guidance_manager_,
                                           software_function_handler_,
                                           weak_update_check_scheduler_);

    receiver_connection_ = receiver_->listener_recovery_required.connect([this](const auto& request) {
      handle_listener_recovery_request(request);
    });
  }

  void handle_listener_recovery_request(const pqrs::osx::xpc::listener_recovery_request& request) {
    logger::get_logger()->error("console_user_server XPC listener recovery is required: {0}",
                                request.error.message());

    switch (request.recommended_action) {
      case pqrs::osx::xpc::listener_recovery_action::recreate_listener:
        // Defer destruction of the failed listener until signal delivery has
        // returned, then create a fresh listener in this process.
        enqueue_to_dispatcher(
            [this] {
              start_receiver();
            },
            when_now() + std::chrono::seconds(1));
        break;

      case pqrs::osx::xpc::listener_recovery_action::restart_process:
        // A named listener that has lost its Mach service registration needs a
        // fresh process. Let launchd restart this KeepAlive job.
        process_lifecycle_manager::async_request_termination();
        break;

      case pqrs::osx::xpc::listener_recovery_action::correct_configuration:
        // The options are compiled into the application and cannot be corrected
        // at runtime. Stop this unusable process rather than retrying forever in
        // process with the same configuration.
        process_lifecycle_manager::async_request_termination();
        break;
    }
  }

  void cleanup() {
    stop_core_service_daemon_client();

    receiver_connection_.reset();
    receiver_ = nullptr;
    software_function_handler_ = nullptr;
    settings_window_guidance_manager_ = nullptr;
    settings_window_guidance_manager_dispatcher_ = nullptr;
    settings_window_guidance_manager_dispatcher_time_source_ = nullptr;
    session_monitor_connection_.reset();
    session_monitor_ = nullptr;
    select_profile_connection_.reset();
    resolved_ui_language_connection_.reset();
    configuration_monitor_connections_.reset();
    configuration_monitor_ = nullptr;
    core_configuration_ = nullptr;
  }

  void publish_ui_state(const core_configuration::core_configuration* configuration) const {
    const auto configuration_loaded = configuration != nullptr;
    const core_configuration::details::global_configuration default_global_configuration(
        nlohmann::json::object(),
        core_configuration::error_handling::loose);
    const auto& global_configuration = configuration_loaded
                                           ? configuration->get_global_configuration()
                                           : default_global_configuration;

    nlohmann::json profiles = nlohmann::json::array();
    if (configuration) {
      size_t index = 0;
      for (const auto& profile : configuration->get_profiles()) {
        profiles.push_back({
            {"id", index},
            {"name", profile->get_name()},
            {"selected", profile->get_selected()},
        });
        ++index;
      }
    }

    ui_bridge_->set_ui_state(
        nlohmann::json(
            {
                {
                    "configurationLoaded",
                    configuration_loaded,
                },
                {
                    "uiLanguage",
                    global_configuration.get_ui_language(),
                },
                {
                    "menuSettings",
                    {
                        {"showIcon", configuration_loaded && global_configuration.get_show_in_menu_bar()},
                        {"showProfileName", configuration_loaded && global_configuration.get_show_profile_name_in_menu_bar()},
                        {"showAdditionalMenuItems", configuration_loaded && global_configuration.get_show_additional_menu_items()},
                        {"showQuitConfirmationMenu", global_configuration.get_show_quit_confirmation_menu()},
                        {"enableMultitouchExtension", configuration && configuration->get_machine_specific().get_entry().get_enable_multitouch_extension()},
                    },
                },
                {
                    "notificationWindowSettings",
                    {
                        {"enabled", configuration_loaded && global_configuration.get_enable_notification_window()},
                        {"position", global_configuration.get_notification_window_position()},
                        {"respectScreenVisibleFrame", global_configuration.get_notification_window_respect_screen_visible_frame()},
                        {"showIcon", global_configuration.get_notification_window_show_icon()},
                        {"fontSize", global_configuration.get_notification_window_font_size()},
                        {"colors",
                         {
                             {"light",
                              {
                                  {"backgroundColor", global_configuration.get_notification_window_colors().get_light().get_background_color()},
                                  {"textColor", global_configuration.get_notification_window_colors().get_light().get_text_color()},
                              }},
                             {"dark",
                              {
                                  {"backgroundColor", global_configuration.get_notification_window_colors().get_dark().get_background_color()},
                                  {"textColor", global_configuration.get_notification_window_colors().get_dark().get_text_color()},
                              }},
                         }},
                    },
                },
                {
                    "profiles",
                    profiles,
                },
            })
            .dump());
  }

  void start_core_service_daemon_client() {
    if (core_service_daemon_client_) {
      return;
    }

    if (!on_console_.has_value()) {
      return;
    }

    core_service_daemon_client_ = std::make_shared<core_service_daemon_client>();

    core_service_daemon_client_connections_.add(core_service_daemon_client_->connected.connect([this] {
      if (core_service_daemon_client_ &&
          on_console_.has_value()) {
        core_service_daemon_client_->async_console_user_id_changed(*on_console_);
      }
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->connect_failed.connect([this](auto&&) {
      stop_child_components();
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->closed.connect([this] {
      stop_child_components();
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->received.connect([this](auto&& operation_type,
                                                                                                     auto&& json) {
      if (operation_type == krbn::operation_type::core_service_daemon_server_bound) {
        if (on_console_ == std::optional<bool>(true) &&
            json.at("uid").template get<uid_t>() == getuid() &&
            core_service_daemon_client_) {
          core_service_daemon_client_->async_start_device_grabber(constants::get_user_core_configuration_file_path());
          core_service_daemon_client_->async_set_variables({{"system.ui_language", ui_bridge_->get_resolved_ui_language()}});
          core_service_daemon_client_->async_observe_notification_message();

          stop_child_components();
          start_child_components();
        }
        return;
      }

      if (operation_type == krbn::operation_type::notification_message) {
        ui_bridge_->set_notification_message(json.at("notification_message").template get<std::string>());
        return;
      }

      if (receiver_) {
        receiver_->handle_core_service_daemon_message(operation_type,
                                                      json);
      }
    }));

    core_service_daemon_client_->async_start();
  }

  void stop_core_service_daemon_client() {
    core_service_daemon_client_connections_.reset();
    core_service_daemon_client_ = nullptr;
    stop_child_components();
  }

  void start_child_components() {
    // system_preferences_monitor_

    system_preferences_monitor_ = std::make_unique<pqrs::osx::system_preferences_monitor>(weak_dispatcher_);

    system_preferences_monitor_connection_ = system_preferences_monitor_->connect({
        .system_preferences_changed = [this](auto properties) {
          if (core_service_daemon_client_) {
            core_service_daemon_client_->async_system_preferences_updated(std::move(properties));
          }
        },
    });

    system_preferences_monitor_->async_start(std::chrono::milliseconds(3000));

    // input_source_monitor_

    input_source_monitor_ = std::make_unique<pqrs::osx::input_source_monitor>(
        pqrs::dispatcher::extra::get_shared_dispatcher());

    input_source_monitor_connection_ = input_source_monitor_->connect({
        .input_source_changed = [this](auto&& input_source_ptr) {
          if (input_source_ptr && core_service_daemon_client_) {
            auto properties = std::make_shared<pqrs::osx::input_source::properties>(*input_source_ptr);
            core_service_daemon_client_->async_input_source_changed(properties);
          }
        },
    });

    input_source_monitor_->async_start();
  }

  void stop_child_components() {
    system_preferences_monitor_connection_.reset();
    system_preferences_monitor_ = nullptr;
    input_source_monitor_connection_.reset();
    input_source_monitor_ = nullptr;
  }

  //
  // Core components
  //

  std::optional<bool> on_console_;
  std::unique_ptr<pqrs::osx::session::monitor> session_monitor_;
  pqrs::signal_slot::scoped_connection session_monitor_connection_;
  std::unique_ptr<configuration_monitor> configuration_monitor_;
  std::shared_ptr<core_configuration::core_configuration> core_configuration_;

  // settings_window_guidance_manager internally calls services_utility::core_daemons_enabled() and similar functions.
  // These are expensive operations that launch processes, and using the same dispatcher as receiver would block receiver processing.
  // Therefore, a dedicated dispatcher is required for settings_window_guidance_manager.
  std::shared_ptr<pqrs::dispatcher::hardware_time_source> settings_window_guidance_manager_dispatcher_time_source_;
  std::shared_ptr<pqrs::dispatcher::dispatcher> settings_window_guidance_manager_dispatcher_;
  std::shared_ptr<settings_window_guidance_manager> settings_window_guidance_manager_;

  std::shared_ptr<software_function_handler> software_function_handler_;
  std::shared_ptr<core_service_daemon_client> core_service_daemon_client_;
  std::weak_ptr<update_check_scheduler> weak_update_check_scheduler_;

  //
  // Child components
  //

  std::unique_ptr<pqrs::osx::system_preferences_monitor> system_preferences_monitor_;
  pqrs::signal_slot::scoped_connection system_preferences_monitor_connection_;
  std::unique_ptr<pqrs::osx::input_source_monitor> input_source_monitor_;
  pqrs::signal_slot::scoped_connection input_source_monitor_connection_;
  std::unique_ptr<receiver> receiver_;

  //
  // For UI (menu, notification window)
  //

  std::shared_ptr<ui_bridge> ui_bridge_;
  // Declare connections last so they are disconnected before the other members are destroyed.
  pqrs::signal_slot::scoped_connection select_profile_connection_;
  pqrs::signal_slot::scoped_connection resolved_ui_language_connection_;
  pqrs::signal_slot::scoped_connections configuration_monitor_connections_;
  pqrs::signal_slot::scoped_connection receiver_connection_;
  pqrs::signal_slot::scoped_connections core_service_daemon_client_connections_;
};
} // namespace krbn::console_user_server
