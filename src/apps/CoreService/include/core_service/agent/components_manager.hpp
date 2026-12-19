#pragma once

// `krbn::core_service::agent::components_manager` can be used safely in a multi-threaded environment.

#include "core_service/core_service_utility.hpp"
#include "core_service_daemon_client.hpp"
#include "logger.hpp"
#include "permission_checker.hpp"
#include "services_utility.hpp"
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/accessibility.hpp>
#include <pqrs/osx/session.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>

namespace krbn::core_service::agent {

class components_manager final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  components_manager(const components_manager&) = delete;

  components_manager() : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          //
          // permission_checker_
          //

          permission_checker_ = std::make_unique<permission_checker>();

          permission_checker_connection_ = permission_checker_->permission_check_result_changed.connect([this](auto&& result) {
            send_core_service_bundle_permission_check_result(result);
          });

          //
          // session_monitor_
          //

          session_monitor_ = std::make_unique<pqrs::osx::session::monitor>(weak_dispatcher_);

          session_monitor_connection_ = session_monitor_->connect({
              .on_console_changed = [this](auto&& on_console) {
                logger::get_logger()->debug("on_console_changed: on_console:{}", on_console);

                on_console_ = on_console;

                permission_checker_->async_set_on_console(on_console);

                stop_core_service_daemon_client();
                start_core_service_daemon_client();
              },
          });

          // The Accessibility monitor starts after the daemon sends the current
          // accessibility_monitoring configuration. This avoids briefly attaching
          // AX observers that the user has disabled.
        },
        [this] {
          cleanup();
        });
  }

  ~components_manager() override {
    detach_from_dispatcher([this] {
      cleanup();
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      session_monitor_->async_start(std::chrono::milliseconds(1000));
    });
  }

private:
  void cleanup() {
    accessibility_monitor_connection_.reset();
    stop_core_service_daemon_client();

    if (accessibility_monitor_initialized_) {
      pqrs::osx::accessibility::monitor::terminate_shared_monitor();
      accessibility_monitor_initialized_ = false;
    }

    session_monitor_connection_.reset();
    session_monitor_ = nullptr;
    permission_checker_connection_.reset();
    permission_checker_ = nullptr;
  }

  void send_core_service_bundle_permission_check_result(const core_service_permission_check_result& result) {
    if (core_service_daemon_client_) {
      core_service_daemon_client_->async_core_service_bundle_permission_check_result(
          result.get_iohid_listen_event_allowed(),
          result.get_accessibility_process_trusted());
    }
  }

  void start_core_service_daemon_client() {
    if (core_service_daemon_client_) {
      return;
    }

    if (on_console_ != std::optional<bool>(true)) {
      return;
    }

    core_service_daemon_client_ = std::make_shared<core_service_daemon_client>();

    core_service_daemon_client_connections_.add(core_service_daemon_client_->connected.connect([this] {
      permission_checker_->enqueue_check_permissions();

      // Core Service may restart while the agent keeps running, so resend the current accessibility state after reconnecting.
      if (auto m = pqrs::osx::accessibility::monitor::get_shared_monitor().lock()) {
        m->async_trigger();
      }
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->connect_failed.connect([](auto&&) {
      // Do nothing
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->closed.connect([] {
      // Do nothing
    }));

    core_service_daemon_client_connections_.add(core_service_daemon_client_->received.connect([this](auto&& operation_type,
                                                                                                     auto&& json) {
      try {
        switch (operation_type) {
          case operation_type::refresh_core_service_bundle_permission_check_result:
            permission_checker_->enqueue_check_permissions();
            break;

          case operation_type::accessibility_monitoring_changed: {
            const auto& monitoring = json.at("accessibility_monitoring");
            set_accessibility_monitoring({
                .frontmost_application = monitoring.value("frontmost_application", true),
                .focused_ui_element = monitoring.value("focused_ui_element", true),
                .focused_window = monitoring.value("focused_window", true),
            });
          } break;

          default:
            break;
        }
      } catch (std::exception& e) {
        logger::get_logger()->error("received data is corrupted");
      }
    }));

    core_service_daemon_client_->async_start();
  }

  void stop_core_service_daemon_client() {
    core_service_daemon_client_connections_.reset();
    core_service_daemon_client_ = nullptr;
  }

  void set_accessibility_monitoring(const pqrs::osx::accessibility::monitor::configuration& value) {
    if (accessibility_monitor_initialized_) {
      if (auto m = pqrs::osx::accessibility::monitor::get_shared_monitor().lock()) {
        if (accessibility_monitoring_ == std::optional(value)) {
          return;
        }

        accessibility_monitoring_ = value;
        m->set_configuration(value);
        return;
      }

      // Recover if the process-wide monitor was unexpectedly terminated.
      accessibility_monitor_initialized_ = false;
    }

    accessibility_monitoring_ = value;

    pqrs::osx::accessibility::monitor::initialize_shared_monitor(
        pqrs::dispatcher::extra::get_shared_dispatcher(),
        value);
    accessibility_monitor_initialized_ = true;

    if (auto m = pqrs::osx::accessibility::monitor::get_shared_monitor().lock()) {
      const auto on_frontmost_application_changed = [this](const auto& application_ptr) {
        if (core_service_daemon_client_) {
          application a;
          a.set_bundle_identifier(application_ptr->get_bundle_identifier());
          a.set_bundle_path(application_ptr->get_bundle_path());
          a.set_file_path(application_ptr->get_file_path());
          a.set_pid(application_ptr->get_pid());

          switch (application_ptr->get_detection_source()) {
            case pqrs::osx::accessibility::application::detection_source::none:
              a.set_detection_source(application::detection_source::none);
              break;
            case pqrs::osx::accessibility::application::detection_source::workspace:
              a.set_detection_source(application::detection_source::workspace);
              break;
            case pqrs::osx::accessibility::application::detection_source::ax_observer:
              a.set_detection_source(application::detection_source::ax_observer);
              break;
          }

          core_service_daemon_client_->async_frontmost_application_changed(a);
        }
      };

      const auto on_focused_ui_element_changed = [this](const auto& focused_ui_element_ptr) {
        if (core_service_daemon_client_) {
          focused_ui_element e;
          e.set_role(focused_ui_element_ptr->get_role());
          e.set_subrole(focused_ui_element_ptr->get_subrole());
          e.set_title(focused_ui_element_ptr->get_title());
          e.set_window_title(focused_ui_element_ptr->get_window_title());
          e.set_window_position_x(focused_ui_element_ptr->get_window_position_x());
          e.set_window_position_y(focused_ui_element_ptr->get_window_position_y());
          e.set_window_size_width(focused_ui_element_ptr->get_window_size_width());
          e.set_window_size_height(focused_ui_element_ptr->get_window_size_height());

          core_service_daemon_client_->async_focused_ui_element_changed(e);
        }
      };

      accessibility_monitor_connection_ = m->connect({
          .frontmost_application_changed = on_frontmost_application_changed,
          .focused_ui_element_changed = on_focused_ui_element_changed,
      });
      m->async_trigger();
    }
  }

  bool accessibility_monitor_initialized_ = false;
  std::optional<pqrs::osx::accessibility::monitor::configuration> accessibility_monitoring_;
  std::optional<bool> on_console_;
  std::unique_ptr<permission_checker> permission_checker_;
  std::unique_ptr<pqrs::osx::session::monitor> session_monitor_;
  pqrs::signal_slot::scoped_connection session_monitor_connection_;

  std::shared_ptr<core_service_daemon_client> core_service_daemon_client_;
  pqrs::signal_slot::scoped_connection accessibility_monitor_connection_;
  pqrs::signal_slot::scoped_connection permission_checker_connection_;
  pqrs::signal_slot::scoped_connections core_service_daemon_client_connections_;
};
} // namespace krbn::core_service::agent
