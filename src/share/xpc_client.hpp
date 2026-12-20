#pragma once

// `krbn::xpc_client` can be used safely in a multi-threaded environment.

#include "codesign_manager.hpp"
#include "constants.hpp"
#include "logger.hpp"
#include "types.hpp"
#include "xpc_submission_error.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/xpc.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <string>
#include <utility>
#include <vector>

namespace krbn {
namespace xpc = pqrs::osx::xpc;

class xpc_client : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  struct parameters final {
    std::string client_name;
    std::string service_name;
    std::string signing_identifier;
    bool privileged{false};
  };

  // Signals (invoked from the shared dispatcher thread)

  pqrs::signal_slot::signal<void()> connected;
  pqrs::signal_slot::signal<void(const std::error_code&)> connect_failed;
  pqrs::signal_slot::signal<void()> closed;
  pqrs::signal_slot::signal<void(operation_type, const nlohmann::json&)> received;

  xpc_client(const xpc_client&) = delete;

  explicit xpc_client(parameters parameters)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        parameters_(std::move(parameters)) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~xpc_client() override {
    unregister_callbacks_and_detach();
  }

  // Stop callbacks and dispatcher activity at the owner's lifecycle boundary.
  //
  // Do not rely only on the destructor for this cleanup. A caller can hold a
  // temporary shared_ptr after the owner releases its reference, which would
  // otherwise leave callbacks that capture the owner alive.
  void unregister_callbacks_and_detach() {
    std::call_once(unregister_callbacks_and_detach_once_, [this] {
      detach_from_dispatcher([this] {
        connected.unsafe_disconnect_all_slots();
        connect_failed.unsafe_disconnect_all_slots();
        closed.unsafe_disconnect_all_slots();
        received.unsafe_disconnect_all_slots();

        stop();
      });
    });
  }

  void async_start() {
    enqueue_to_dispatcher([this] {
      if (client_) {
        logger::get_logger()->warn("{0} is already started.",
                                   parameters_.client_name);
        return;
      }

      running_ = true;
      auto client_generation = ++client_generation_;

      auto created = xpc::client::make(
          weak_dispatcher_,
          xpc::client_options({
              .common_parameters = {
                  .signing_requirement = get_shared_codesign_manager()->xpc_signing_requirement({
                      parameters_.signing_identifier,
                  }),
                  .max_message_size = constants::xpc_max_message_size,
              },
              .client_parameters = {
                  .service_name = parameters_.service_name,
                  .privileged = parameters_.privileged,
              },
          }));
      if (!created) {
        running_ = false;
        logger::get_logger()->error("{0} has invalid XPC client options", parameters_.client_name);
        connect_failed(std::make_error_code(std::errc::invalid_argument));
        return;
      }
      client_ = std::move(*created);

      client_connection_ = client_->connect({
          .client_recovery_required = [this, client_generation](const auto& request) {
            logger::get_logger()->debug("{0} recovery required: {1}",
                                        parameters_.client_name,
                                        request.error.message());

            handle_client_recovery_request(request,
                                           client_generation);
          },
          .connection_retry_scheduled = [this](const auto& error_code) {
            logger::get_logger()->debug("{0} connect_failed: {1}",
                                        parameters_.client_name,
                                        error_code.message());

            enqueue_to_dispatcher([this, error_code] {
              connect_failed(error_code);
            });
          },
          .session_started = [this](const auto& context) {
            peer_ = context;
            logger::get_logger()->debug("{0} is connected.",
                                        parameters_.client_name);

            enqueue_to_dispatcher([this, session = context.session] {
              if (peer_ && peer_->session == session) {
                connected();
              }
            });
          },
          .session_ended = [this](const auto& context, const auto& error) {
            handle_session_ended(context.session, error);
          },
          .message_received = [this](const auto& context, auto&& buffer) {
            enqueue_to_dispatcher([this, session = context.session, buffer] {
              if (peer_ && peer_->session == session && !buffer->empty()) {
                handle_message(buffer);
              }
            });
          },
          .request_received = [this](const auto& context, auto&& buffer) {
            if (!peer_ || peer_->session != context.peer.session) {
              return;
            }

            // Reply before handling the message, since some handlers run synchronous helper commands
            // such as service registration, which may exceed the request timeout and close the peer.
            // This response means the request has been accepted, not fully processed.
            if (!client_ ||
                client_->async_reply(
                    context.reply,
                    std::make_shared<const std::vector<uint8_t>>(nlohmann::json::to_msgpack(nlohmann::json{
                        {"operation_type", operation_type::none},
                    }))) != xpc::submission_result::accepted) {
              // A session failure is reported by its lifecycle notification.
              return;
            }

            if (!buffer->empty()) {
              handle_message(buffer);
            }
          },
      });

      client_->async_start();

      logger::get_logger()->debug("{0} is started.",
                                  parameters_.client_name);
    });
  }

  void async_stop() {
    enqueue_to_dispatcher([this] {
      stop();
    });
  }

protected:
  using request_completion_handler = std::function<void(const std::error_code&)>;

  void async_request(nlohmann::json&& json,
                     request_completion_handler completion_handler = nullptr) const {
    if (!client_ ||
        !peer_) {
      if (completion_handler) {
        completion_handler(xpc::make_error_code(xpc::errc::not_ready));
      }
      return;
    }

    const auto session = peer_->session;
    const auto client_generation = client_generation_;
    const auto submission = client_->async_request_with_context(
        xpc::client::async_request_with_context_parameters{
            .id = peer_->id,
            .data = std::make_shared<const std::vector<uint8_t>>(nlohmann::json::to_msgpack(json)),
            .completion = [this, client_generation, session, completion_handler](auto result, auto context) {
              enqueue_to_dispatcher([this, client_generation, session, result, context, completion_handler] {
                // Keep per-request completions for callers waiting for a result.
                // The lifecycle notification logs a session failure once.
                if (!result && !context.ended_session) {
                  logger::get_logger()->debug("{0} request failed: {1}",
                                              parameters_.client_name,
                                              result.error().message());
                }

                if (result && peer_ && peer_->session == session && client_generation_ == client_generation &&
                    !(*result)->empty()) {
                  handle_message(*result);
                }

                if (completion_handler) {
                  completion_handler(result
                                         ? std::error_code{}
                                         : result.error());
                }
              });
            },
        },
        session);
    if (const auto error = xpc_submission_error(submission)) {
      // Attempted operations belong to this peer. Callers can submit new
      // operations when connected is emitted for the next peer.
      if (submission == xpc::submission_result::permanent_failure) {
        logger::get_logger()->debug("{0} request submission failed: {1}", parameters_.client_name, error.message());
      }
      if (completion_handler) {
        completion_handler(error);
      }
    }
  }

private:
  void handle_client_recovery_request(const xpc::client_recovery_request& request,
                                      std::uint64_t client_generation) {
    if (peer_) {
      handle_session_ended(peer_->session, request.error);
    } else {
      enqueue_to_dispatcher([this, error = request.error] {
        connect_failed(error);
      });
    }

    // client_recovery_required is terminal for this client instance. Defer its
    // destruction until signal delivery has returned. Retrying with an invalid
    // configuration cannot recover, so leave the wrapper stopped in that case.
    enqueue_to_dispatcher(
        [this, client_generation, action = request.recommended_action] {
          if (!running_ ||
              client_generation_ != client_generation) {
            return;
          }

          peer_.reset();
          client_connection_.reset();
          client_ = nullptr;

          if (action == xpc::client_recovery_action::correct_configuration) {
            running_ = false;
            logger::get_logger()->error("{0} stopped because its XPC configuration is invalid.",
                                        parameters_.client_name);
            return;
          }

          logger::get_logger()->debug("{0} is restarting after a terminal error.",
                                      parameters_.client_name);
          async_start();
        },
        when_now() + std::chrono::seconds(1));
  }

  void handle_session_ended(xpc::session_id session, const std::error_code& error) {
    if (!peer_ || peer_->session != session) {
      return;
    }

    peer_.reset();
    logger::get_logger()->debug("{0} XPC session ended: {1}", parameters_.client_name, error.message());

    enqueue_to_dispatcher([this] {
      closed();
    });
  }

  void handle_message(pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> buffer) const {
    try {
      auto json = nlohmann::json::from_msgpack(*buffer);
      auto ot = json.at("operation_type").template get<operation_type>();
      if (ot == operation_type::none) {
        return;
      }

      received(ot,
               json);
    } catch (std::exception& e) {
      logger::get_logger()->error("{0} received data is corrupted",
                                  parameters_.client_name);
    }
  }

  void stop() {
    running_ = false;
    ++client_generation_;

    if (!client_) {
      return;
    }

    peer_.reset();
    client_connection_.reset();
    client_ = nullptr;

    logger::get_logger()->debug("{0} is stopped.",
                                parameters_.client_name);
  }

  parameters parameters_;
  std::unique_ptr<xpc::client> client_;
  std::optional<xpc::peer_context> peer_;
  std::uint64_t client_generation_{0};
  bool running_{false};
  std::once_flag unregister_callbacks_and_detach_once_;
  pqrs::signal_slot::scoped_connection client_connection_;
};
} // namespace krbn
