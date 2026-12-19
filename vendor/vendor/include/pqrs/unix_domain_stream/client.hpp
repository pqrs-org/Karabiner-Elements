#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::unix_domain_stream::client` can be used safely in a multi-threaded environment.

#include "impl/credentials.hpp"
#include "impl/dispatcher_schedule.hpp"
#include "impl/handler_signal.hpp"
#include "impl/notification_scope.hpp"
#include "impl/peer.hpp"
#include "impl/request_manager.hpp"
#include "impl/runtime.hpp"
#include "impl/send_submission_queue.hpp"
#include "options.hpp"
#include "peer_credentials.hpp"
#include "types.hpp"
#include <atomic>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <vector>

namespace pqrs::unix_domain_stream {

[[nodiscard]] inline bool default_client_verify_peer(const peer_credentials&) noexcept {
  return true;
}

namespace impl {
class client_state;
}

// A reply target is valid only on the connection that delivered the request.
class client_request final {
public:
  [[nodiscard]] request_id id() const noexcept {
    return id_;
  }

private:
  friend class impl::client_state;

  client_request(request_id id, std::weak_ptr<impl::peer> peer) noexcept
      : id_(id), peer_(std::move(peer)) {}

  request_id id_;
  std::weak_ptr<impl::peer> peer_;
};

namespace impl {

class client_state final : public dispatcher::dispatcher_client,
                           public std::enable_shared_from_this<client_state> {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    // Each successful reconnect has a new session ID.
    std::function<void(const session_context&, const peer_credentials&)> session_started{};
    std::function<void(const peer_credentials&)> peer_verification_failed{};
    std::function<void(const asio::error_code&)> connect_failed{};
    // Reports the close reason for an announced session while the client is alive.
    std::function<void(const session_context&, const std::error_code&)> session_ended{};
    std::function<void(const asio::error_code&)> error_occurred{};
    std::function<void(not_null_shared_ptr_t<const std::vector<uint8_t>>)> received{};
    std::function<void(client_request, not_null_shared_ptr_t<const std::vector<uint8_t>>)> request_received{};
  };

  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) const {
    return notifications_.connect(callbacks);
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) const {
    return notifications_.connect(std::move(callbacks));
  }

  client_state(const client_state&) = delete;

  client_state(validated_arguments,
               std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
               const std::filesystem::path& socket_file_path,
               const client_options& options,
               std::function<bool(const peer_credentials&)> verify_peer)
      : dispatcher_client(weak_dispatcher),
        socket_file_path_(socket_file_path),
        options_(options),
        verify_peer_(verify_peer) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~client_state() override {
    detach_from_dispatcher();
  }

  void async_shutdown() {
    if (shutdown_started_.exchange(true)) {
      return;
    }

    auto shared_self = shared_from_this();

    // Detach queued notifications even when the dispatcher has already stopped.
    detach_from_dispatcher();
    notification_scope_.stop();
    notifications_.close();

    asio::post(
        io_ctx_,
        [shared_self] {
          shared_self->close_connecting_socket();

          if (auto peer = shared_self->peer_) {
            peer->stop_notifications();
          }

          shared_self->close_peer(asio::error::operation_aborted);

          // Keep state alive through the cancellation handlers queued by the
          // socket and timers closed above.
          asio::post(shared_self->io_ctx_,
                     [shared_self] {
                     });
        });
  }

  void async_start() {
    std::lock_guard lock(submission_mutex_);
    enqueue_to_dispatcher([this, stop_generation = stop_generation_] {
      notification_scope_.start();
      connect(stop_generation);
    });
  }

  void async_stop(std::function<void()> completion = {}) {
    std::lock_guard lock(submission_mutex_);
    ++stop_generation_;
    accepting_submissions_ = false;
    enqueue_to_dispatcher([this, completion = std::move(completion)]() mutable {
      stop(std::move(completion));
    });
  }

  void async_invalidate_connection() {
    enqueue_to_dispatcher([this] {
      invalidate_connection();
    });
  }

  submission_result async_send(const std::vector<uint8_t>& data) {
    return submit(
        data, protocol::type_size,
        [](client_state&, const auto& peer, const auto& data, const auto&) {
          if (peer) {
            peer->send(data);
          }
        });
  }

  submission_result async_respond(const client_request& request,
                                  const std::vector<uint8_t>& data) {
    const auto result = submit(
        data, protocol::request_body_prefix_size,
        [id = request.id()](client_state&, const auto& peer, const auto& data, const auto&) {
          if (peer) {
            peer->send_response(id, data);
          }
        },
        &request);
    // The request handle cannot be used after reconnecting.
    return result == submission_result::retryable ? submission_result::permanent_failure : result;
  }

  submission_result async_request(const std::vector<uint8_t>& data,
                                  async_request_callback callback) {
    return async_request_with_context(data,
                                      options_.common_parameters.request_timeout,
                                      with_context(std::move(callback)));
  }

  submission_result async_request(const std::vector<uint8_t>& data,
                                  std::chrono::milliseconds timeout,
                                  async_request_callback callback) {
    return async_request_with_context(data, timeout, with_context(std::move(callback)));
  }

  submission_result async_request_with_context(const std::vector<uint8_t>& data,
                                               async_request_callback_with_context callback) {
    return async_request_with_context(data,
                                      options_.common_parameters.request_timeout,
                                      std::move(callback));
  }

  submission_result async_request_with_context(const std::vector<uint8_t>& data,
                                               std::chrono::milliseconds timeout,
                                               async_request_callback_with_context callback) {
    if (!callback) {
      return submission_result::permanent_failure;
    }

    return submit(
        data, protocol::request_body_prefix_size,
        [deadline = asio_helper::time_point::after(timeout), callback = std::move(callback)](client_state& self, const auto& peer, const auto& data, const auto& session) mutable {
          self.send_request(peer, data, deadline, [callback = std::move(callback), session](const auto& error, auto response, auto context) {
            if (!session->announced) {
              context.ended_session.reset();
            }
            callback(error, std::move(response), context);
          },
                            session->id);
        });
  }

private:
  handler_signal<handlers,
                 &handlers::session_started,
                 &handlers::peer_verification_failed,
                 &handlers::connect_failed,
                 &handlers::session_ended,
                 &handlers::error_occurred,
                 &handlers::received,
                 &handlers::request_received>
      notifications_;

  friend class client_test_access;

  template <typename Function>
  submission_result submit(const std::vector<uint8_t>& data, size_t body_prefix_size, Function function, const client_request* request = nullptr) {
    if (!protocol::fits_outgoing_payload(data.size(), options_.common_parameters.max_message_size, body_prefix_size) ||
        !send_submissions_.fits(data.size())) {
      return submission_result::permanent_failure;
    }

    std::shared_ptr<peer> current;
    std::lock_guard lock(submission_mutex_);
    if (!accepting_submissions_) {
      return request ? submission_result::permanent_failure : submission_result::retryable;
    }

    {
      std::lock_guard lock(peer_mutex_);
      current = peer_;
    }
    if (request && current != request->peer_.lock()) {
      return submission_result::permanent_failure;
    }
    if (!current || current->closed_on_executor()) {
      return submission_result::retryable;
    }

    auto target = std::weak_ptr(current);
    return send_submissions_.post(
        io_ctx_, data,
        [&] {
          return [weak_self = weak_from_this(), target, session = current->get_session_state(), function = std::move(function)](const auto& data) mutable {
            if (auto self = weak_self.lock()) {
              auto peer = target.lock();
              if (peer != self->peer_) {
                peer.reset();
              }
              function(*self, peer, data, session);
            }
          };
        },
        [&] {
          return current->send_queue_congested();
        },
        [&] {
          current->async_send_queue_congested();
        });
  }

  std::shared_ptr<peer> exchange_peer(std::shared_ptr<peer> replacement) {
    std::lock_guard lock(peer_mutex_);
    return std::exchange(peer_, std::move(replacement));
  }

  // This method is executed in the dispatcher thread.
  void stop(std::function<void()> completion) {
    notification_scope_.stop();
    reconnect_task_.cancel();
    auto weak_self = weak_from_this();

    asio::post(
        io_ctx_,
        [weak_self, completion = std::move(completion)]() mutable {
          if (auto self = weak_self.lock()) {
            self->close_connecting_socket();
            self->close_peer(asio::error::operation_aborted);

            if (completion) {
              // Peer closes are posted to this executor. Let their close
              // completions queue session_ended before posting stop completion.
              asio::post(self->io_ctx_,
                         [weak_self, completion = std::move(completion)]() mutable {
                           if (auto self = weak_self.lock()) {
                             self->enqueue_to_dispatcher(std::move(completion));
                           }
                         });
            }
          }
        });
  }

  // This method is executed in the dispatcher thread.
  void connect(std::optional<uint64_t> restart_after = std::nullopt) {
    auto weak_self = weak_from_this();
    auto notification_token = notification_scope_.capture();

    asio::post(
        io_ctx_,
        [weak_self, notification_token, restart_after] {
          auto self = weak_self.lock();
          if (!self) {
            return;
          }

          if (restart_after) {
            // Reopen after the previous stop removed its peers. The start
            // still applies when invalidation only cancels this connect attempt.
            std::lock_guard lock(self->submission_mutex_);
            if (self->stop_generation_ == *restart_after) {
              self->accepting_submissions_ = true;
            }
          }

          if (!self->notification_scope_.is_current(notification_token) ||
              self->connecting_socket_ ||
              self->peer_) {
            return;
          }

          asio::error_code endpoint_error_code;
          auto endpoint = asio_helper::make_endpoint(self->socket_file_path_,
                                                     endpoint_error_code);
          if (endpoint_error_code) {
            self->notification_scope_.enqueue(
                notification_token,
                [self, endpoint_error_code] {
                  self->notifications_.emit(&handlers::connect_failed, endpoint_error_code);
                  self->schedule_reconnect();
                });
            return;
          }

          not_null_shared_ptr_t<asio::local::stream_protocol::socket> socket(std::make_shared<asio::local::stream_protocol::socket>(self->io_ctx_));
          self->connecting_socket_ = socket;

          socket->async_connect(
              endpoint,
              [self, socket, notification_token](auto&& error_code) mutable {
                // A newer connect attempt or invalidate_connection has replaced this socket.
                if (!self->notification_scope_.running() ||
                    self->connecting_socket_ != socket.get()) {
                  asio::error_code close_error_code;
                  socket->close(close_error_code);
                  return;
                }

                if (error_code) {
                  self->connecting_socket_.reset();

                  self->notification_scope_.enqueue(
                      notification_token,
                      [self, error_code] {
                        self->notifications_.emit(&handlers::connect_failed, error_code);
                        self->schedule_reconnect();
                      });
                  return;
                }

                auto credentials = impl::make_peer_credentials(*socket);

                if (!self->notification_scope_.enqueue(
                        notification_token,
                        [self, socket, credentials, notification_token] {
                          auto verified = verify_peer_or_reject(self->verify_peer_, credentials);

                          asio::post(
                              self->io_ctx_,
                              [self, socket, credentials, verified, notification_token] {
                                self->handle_connected_socket(socket,
                                                              credentials,
                                                              verified,
                                                              notification_token);
                              });
                        })) {
                  self->connecting_socket_.reset();

                  asio::error_code close_error_code;
                  socket->close(close_error_code);
                }
              });
        });
  }

  // This method is executed in the dispatcher thread.
  void invalidate_connection() {
    notification_scope_.invalidate();
    reconnect_task_.cancel();
    auto weak_self = weak_from_this();
    auto notification_token = notification_scope_.capture();

    asio::post(
        io_ctx_,
        [weak_self, notification_token] {
          if (auto self = weak_self.lock()) {
            self->close_connecting_socket();
            self->close_peer(asio::error::operation_aborted);

            self->notification_scope_.enqueue(
                notification_token,
                [self] {
                  self->schedule_reconnect();
                });
          }
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void close_connecting_socket() {
    if (connecting_socket_) {
      asio::error_code close_error_code;
      connecting_socket_->close(close_error_code);
      connecting_socket_.reset();
    }
  }

  // This method is executed in the shared I/O runtime thread.
  void handle_connected_socket(not_null_shared_ptr_t<asio::local::stream_protocol::socket> socket,
                               const peer_credentials& credentials,
                               bool verified,
                               notification_scope::token notification_token) {
    // A newer connect attempt or invalidate_connection has replaced this socket.
    if (connecting_socket_ != socket.get()) {
      asio::error_code close_error_code;
      socket->close(close_error_code);
      return;
    }

    connecting_socket_.reset();

    if (!notification_scope_.is_current(notification_token)) {
      asio::error_code close_error_code;
      socket->close(close_error_code);
      return;
    }

    if (!verified) {
      asio::error_code close_error_code;
      socket->close(close_error_code);

      notification_scope_.enqueue(
          notification_token,
          [self = shared_from_this(), credentials] {
            self->notifications_.emit(&handlers::peer_verification_failed, credentials);
            self->schedule_reconnect();
          });
      return;
    }

    not_null_shared_ptr_t<impl::peer> p(std::make_shared<impl::peer>(weak_dispatcher_,
                                                                     std::move(*socket),
                                                                     options_,
                                                                     pending_receive_count_));
    auto weak_self = weak_from_this();
    auto weak_p = make_weak(p);

    p->set_handlers({
        .received = [weak_self, weak_p, notification_token](const auto& delivery) {
          if (auto self = weak_self.lock();
              self) {
            auto weak_self = self->weak_from_this();

            asio::post(
                self->io_ctx_,
                [weak_self, weak_p, delivery, notification_token] {
                  auto self = weak_self.lock();
                  auto p = weak_p.lock();
                  if (!self ||
                      !p ||
                      self->peer_ != p) {
                    return;
                  }

                  self->notification_scope_.enqueue(
                      notification_token,
                      [self, delivery] {
                        self->notifications_.emit(&handlers::received, delivery.data);
                      });
                });
          }
        },
        .request_received = [weak_self, weak_p, notification_token](auto request_id, const auto& delivery) {
          if (auto self = weak_self.lock();
              self) {
            auto weak_self = self->weak_from_this();

            asio::post(
                self->io_ctx_,
                [weak_self, weak_p, request_id, delivery, notification_token] {
                  auto self = weak_self.lock();
                  auto p = weak_p.lock();
                  if (!self ||
                      !p ||
                      self->peer_ != p) {
                    return;
                  }

                  self->notification_scope_.enqueue(
                      notification_token,
                      [self, request = client_request(request_id, weak_p), delivery] {
                        self->notifications_.emit(&handlers::request_received, request, delivery.data);
                      });
                });
          }
        },
        .response_received = [weak_self, weak_p](auto request_id, auto&& buffer) {
          auto self = weak_self.lock();
          auto p = weak_p.lock();
          if (self && p && self->peer_ == p) {
            self->request_manager_.complete_response(std::nullopt, request_id, buffer, [&] {
              return p->reserve_receive_slot();
            });
          }
        },
        .transport_closed = [weak_self, weak_p](const auto& error_code) {
          if (auto self = weak_self.lock()) {
            if (auto p = weak_p.lock(); p && self->peer_ == p) {
              self->request_manager_.complete_all(error_code);
            }
          }
        },
        .error_occurred = [weak_self, weak_p, notification_token](auto&& error_code) {
          if (auto self = weak_self.lock();
              self) {
            auto weak_self = self->weak_from_this();

            asio::post(
                self->io_ctx_,
                [weak_self, weak_p, error_code, notification_token] {
                  auto self = weak_self.lock();
                  auto p = weak_p.lock();
                  if (!self ||
                      !p ||
                      self->peer_ != p) {
                    return;
                  }

                  self->notification_scope_.enqueue(
                      notification_token,
                      [self, error_code] {
                        self->notifications_.emit(&handlers::error_occurred, error_code);
                      });
                });
          }
        },
        .closed = [weak_self, weak_p, notification_token](const auto& error_code) {
          if (auto self = weak_self.lock();
              self) {
            auto weak_self = self->weak_from_this();

            asio::post(
                self->io_ctx_,
                [weak_self, weak_p, notification_token, error_code] {
                  auto self = weak_self.lock();
                  auto p = weak_p.lock();
                  if (!self ||
                      !p ||
                      self->peer_ != p) {
                    return;
                  }

                  self->exchange_peer(nullptr);
                  self->enqueue_session_ended(p->get_session_id(), error_code);

                  self->notification_scope_.enqueue(
                      notification_token,
                      [self] {
                        self->schedule_reconnect();
                      });
                });
          }
        },
    });

    p->async_start();
    exchange_peer(p.get());

    // Queue readiness before the I/O executor processes any submissions for
    // this peer. The socket can close before the dispatcher delivers readiness.
    notification_scope_.enqueue(
        notification_token,
        [self = shared_from_this(), credentials, session = p->get_session_state()] {
          session->announced = true;
          self->announced_session_ = session->id;
          self->notifications_.emit(&handlers::session_started, session_context{session->id, std::nullopt}, credentials);
        });
  }

  // This method is executed in the dispatcher thread.
  void schedule_reconnect() {
    if (!notification_scope_.running()) {
      return;
    }

    schedule_after(
        *this, reconnect_task_, options_.client_parameters.reconnect_interval,
        [this] {
          if (!notification_scope_.running()) {
            return;
          }

          connect();
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void send_request(const std::shared_ptr<peer>& peer,
                    const std::vector<uint8_t>& data,
                    asio::steady_timer::time_point deadline,
                    async_request_callback_with_context callback, session_id session) {
    asio::error_code error;
    if (!peer || !peer->is_open()) {
      error = asio::error::not_connected;
    } else if (asio_helper::time_point::now() >= deadline) {
      error = asio::error::timed_out;
    }

    if (error) {
      enqueue_to_dispatcher([callback = std::move(callback), error, session] {
        callback(error, nullptr, {.ended_session = session});
      });
      if (error == asio::error::timed_out) {
        peer->handle_error(error);
      }
      return;
    }

    auto id = request_manager_.add_with_context(std::nullopt, deadline, std::move(callback), [this, weak_peer = std::weak_ptr(peer), notification_token = notification_scope_.capture()](auto id) {
      if (auto peer = weak_peer.lock(); peer && peer->request_waits_to_write(id)) {
        peer->handle_error(asio::error::timed_out);
      } else {
        if (close_peer(asio::error::connection_reset, asio::error::timed_out)) {
          notification_scope_.enqueue(
              notification_token,
              [self = shared_from_this()] {
                self->schedule_reconnect();
              });
        }
      }
    },
                                                peer->get_session_id());

    if (id) {
      peer->send_request(*id, data, deadline);
    } else {
      peer->handle_error(asio::error::no_buffer_space);
    }
  }

  // This method is executed in the shared I/O runtime thread.
  bool close_peer(const asio::error_code& pending_request_error_code,
                  const asio::error_code& session_reason = {}) {
    if (auto peer = exchange_peer(nullptr)) {
      request_manager_.complete_all(pending_request_error_code);
      const auto reason = session_reason ? session_reason : pending_request_error_code;
      peer->async_close([weak_self = weak_from_this(), session = peer->get_session_id()](const auto& error) {
        if (auto self = weak_self.lock()) {
          self->enqueue_session_ended(session, error);
        }
      },
                        reason);

      return true;
    }

    return false;
  }

  void enqueue_session_ended(session_id session, const asio::error_code& error) {
    enqueue_to_dispatcher([this, session, error] {
      if (announced_session_ == session) {
        announced_session_.reset();
        notifications_.emit(&handlers::session_ended, session_context{session, std::nullopt}, error);
      }
    });
  }

  // Only accessed on the dispatcher.
  std::optional<session_id> announced_session_;
  std::filesystem::path socket_file_path_;
  client_options options_;
  std::function<bool(const peer_credentials&)> verify_peer_;

  notification_scope notification_scope_{*this};
  asio::io_context& io_ctx_{runtime::get_io_context()};
  // Serializes submission through I/O queue insertion with lifecycle requests.
  std::mutex submission_mutex_;
  uint64_t stop_generation_{0};
  bool accepting_submissions_{true};
  send_submission_queue send_submissions_{options_.common_parameters.max_pending_send_count,
                                          options_.common_parameters.max_pending_send_bytes};
  const not_null_shared_ptr_t<std::atomic_size_t> pending_receive_count_{std::make_shared<std::atomic_size_t>(0)};
  request_manager request_manager_{io_ctx_, *this, options_.common_parameters.max_pending_request_count};

  // Keeps the current async_connect attempt alive and lets stop/invalidate
  // close it. Completion handlers compare against this pointer so stale
  // connect attempts are ignored after async_invalidate_connection.
  std::shared_ptr<asio::local::stream_protocol::socket> connecting_socket_;
  // The I/O thread owns peer_; submitting threads take a snapshot under this mutex.
  std::mutex peer_mutex_;
  std::shared_ptr<peer> peer_;
  std::atomic_bool shutdown_started_{false};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::debounced_task reconnect_task_{*this};
};

} // namespace impl

// A facade that lets the public object be destroyed without waiting for the
// I/O thread while client_state remains alive until queued shutdown work ends.
class client final : public dispatcher::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

  not_null_shared_ptr_t<impl::client_state> state_;

public:
  using handlers = impl::client_state::handlers;
  using request = client_request;

  // Report invalid options or an empty verifier without throwing.
  // Standard C++ allocation failures may still throw.
  [[nodiscard]] static std::expected<std::unique_ptr<client>, make_error> make(
      std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
      const std::filesystem::path& socket_file_path,
      const client_options& options = {},
      std::function<bool(const peer_credentials&)> verify_peer = default_client_verify_peer) {
    if (!options.validate()) {
      return std::unexpected(make_error::invalid_options);
    }
    if (!verify_peer) {
      return std::unexpected(make_error::empty_peer_verifier);
    }
    return std::unique_ptr<client>(new client(std::move(weak_dispatcher), socket_file_path, options, std::move(verify_peer)));
  }

  // Retain the returned subscription to receive callbacks on the dispatcher.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) const {
    return state_->connect(callbacks);
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) const {
    return state_->connect(std::move(callbacks));
  }

  client(const client&) = delete;

private:
  client(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
         const std::filesystem::path& socket_file_path,
         const client_options& options,
         std::function<bool(const peer_credentials&)> verify_peer)
      : dispatcher_client(weak_dispatcher),
        state_(std::make_shared<impl::client_state>(impl::validated_arguments{},
                                                    weak_dispatcher,
                                                    socket_file_path,
                                                    options,
                                                    std::move(verify_peer))) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

public:
  ~client() override {
    detach_from_dispatcher();
    state_->async_shutdown();
  }

  void async_start() const {
    state_->async_start();
  }

  // Completion runs on the dispatcher after session_ended for the sessions
  // closed by this stop. Submissions are rejected until the next start.
  // Keep this object, its subscriptions, and the dispatcher alive until completion.
  void async_stop(std::function<void()> completion = {}) const {
    state_->async_stop(std::move(completion));
  }

  void async_invalidate_connection() const {
    state_->async_invalidate_connection();
  }

  // An accepted operation entered the local submission queue. If there is
  // no connection, or pending submissions fill the queue, send and request
  // can be retried after session_started. Congestion closes the affected connection
  // with asio::error::no_buffer_space. Payloads above the message or frame
  // limit, or too large for an empty queue, are permanently rejected.
  // A send queued on a connection that closes before I/O is discarded.
  [[nodiscard]] submission_result async_send(const std::vector<uint8_t>& data) const {
    return state_->async_send(data);
  }

  // Pass the request handle from request_received. It identifies the connection
  // that received the request and can be retained for a later response.
  // A rejected reply cannot be retried after reconnecting. A queued reply
  // is discarded if its connection is no longer current.
  [[nodiscard]] submission_result async_respond(const request& request,
                                                const std::vector<uint8_t>& data) const {
    return state_->async_respond(request, data);
  }

  // An empty completion handler returns permanent_failure. Rejected
  // submissions do not call the handler. An accepted request whose peer is
  // no longer available completes with asio::error::not_connected.
  // The deadline includes time spent waiting to send. Expiry completes the
  // request with asio::error::timed_out and closes the connection.
  [[nodiscard]] submission_result async_request(const std::vector<uint8_t>& data,
                                                async_request_callback callback) const {
    return state_->async_request(data,
                                 std::move(callback));
  }

  [[nodiscard]] submission_result async_request(const std::vector<uint8_t>& data,
                                                std::chrono::milliseconds timeout,
                                                async_request_callback callback) const {
    return state_->async_request(data,
                                 timeout,
                                 std::move(callback));
  }

  // Session information is provided for failures caused by a connection ending.
  [[nodiscard]] submission_result async_request_with_context(const std::vector<uint8_t>& data,
                                                             async_request_callback_with_context callback) const {
    return state_->async_request_with_context(data,
                                              std::move(callback));
  }

  [[nodiscard]] submission_result async_request_with_context(const std::vector<uint8_t>& data,
                                                             std::chrono::milliseconds timeout,
                                                             async_request_callback_with_context callback) const {
    return state_->async_request_with_context(data,
                                              timeout,
                                              std::move(callback));
  }
};

} // namespace pqrs::unix_domain_stream
