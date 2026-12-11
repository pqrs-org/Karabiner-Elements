#pragma once

#include "logger.hpp"
#include "types.hpp"
#include "xpc_submission_error.hpp"
#include <memory>
#include <nlohmann/json.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/dispatcher/extra/dispatcher_client.hpp>
#include <pqrs/osx/xpc.hpp>
#include <string>
#include <utility>
#include <vector>

namespace krbn {
namespace xpc = pqrs::osx::xpc;

class console_user_server_peer final : public pqrs::dispatcher::extra::dispatcher_client,
                                       public std::enable_shared_from_this<console_user_server_peer> {
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  console_user_server_peer(const console_user_server_peer&) = delete;

  console_user_server_peer(std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher,
                           std::weak_ptr<xpc::listener> weak_listener,
                           const xpc::peer_context& peer)
      : dispatcher_client(std::move(weak_dispatcher)),
        weak_listener_(weak_listener),
        peer_id_(peer.id),
        session_(peer.session) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~console_user_server_peer() override {
    detach_from_dispatcher();
  }

  xpc::peer_id get_peer_id() const {
    return peer_id_;
  }

  void async_core_service_daemon_state(const core_service_daemon_state& core_service_daemon_state) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::core_service_daemon_state},
        {"core_service_daemon_state", core_service_daemon_state},
    });
  }

  void async_check_for_updates(bool enabled) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::check_for_updates},
        {"enabled", enabled},
    });
  }

  void async_frontmost_application_changed(const application& application) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::frontmost_application_changed},
        {"frontmost_application", application},
    });
  }

  void async_focused_ui_element_changed(const focused_ui_element& focused_ui_element) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::focused_ui_element_changed},
        {"focused_ui_element", focused_ui_element},
    });
  }

  void async_shell_command_execution(const std::string& shell_command) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::shell_command_execution},
        {"shell_command", shell_command},
    });
  }

  void async_send_user_command(const nlohmann::json& user_command) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::send_user_command},
        {"user_command", user_command},
    });
  }

  void async_select_input_source(const std::vector<pqrs::osx::input_source_selector::specifier>& input_source_specifiers) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::select_input_source},
        {"input_source_specifiers", input_source_specifiers},
    });
  }

  void async_software_function(const software_function& software_function) {
    async_request(nlohmann::json{
        {"operation_type", operation_type::software_function},
        {"software_function", software_function},
    });
  }

private:
  void async_request(nlohmann::json&& json) {
    auto weak_peer = weak_from_this();

    enqueue_to_dispatcher([weak_peer, json = std::move(json)] mutable {
      if (auto peer = weak_peer.lock()) {
        if (auto listener = peer->weak_listener_.lock()) {
          const auto submission = listener->async_request_with_context(
              xpc::listener::async_request_with_context_parameters{
                  .id = peer->peer_id_,
                  .data = std::make_shared<const std::vector<uint8_t>>(nlohmann::json::to_msgpack(json)),
                  .completion = [](auto result, auto context) {
                    if (!result && !context.ended_session) {
                      logger::get_logger()->debug("console_user_server_peer request failed: {0}",
                                                  result.error().message());
                    }
                  },
              },
              peer->session_);
          if (submission == xpc::submission_result::permanent_failure) {
            logger::get_logger()->debug("console_user_server_peer request submission failed: {0}", xpc_submission_error(submission).message());
          }
        }
      }
    });
  }

  std::weak_ptr<xpc::listener> weak_listener_;
  xpc::peer_id peer_id_;
  xpc::session_id session_;
};
} // namespace krbn
