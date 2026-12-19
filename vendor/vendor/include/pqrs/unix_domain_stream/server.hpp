#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::unix_domain_stream::server` can be used safely in a multi-threaded environment.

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
#include <mutex>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pqrs::unix_domain_stream {

[[nodiscard]] inline bool default_verify_peer(const peer_credentials&) noexcept {
  return true;
}

namespace impl {

class server_state final : public dispatcher::dispatcher_client,
                           public std::enable_shared_from_this<server_state> {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    // Listener notifications.
    std::function<void()> bound{};
    std::function<void(const asio::error_code&)> bind_failed{};

    std::function<void(const session_context&, const peer_credentials&)> session_started{};
    // Reports the close reason for an announced session while the server is alive.
    std::function<void(const session_context&, const std::error_code&)> session_ended{};
    std::function<void(peer_id, const asio::error_code&)> peer_error_occurred{};
    std::function<void(peer_id, not_null_shared_ptr_t<const std::vector<uint8_t>>)> received{};
    std::function<void(peer_id, request_id, not_null_shared_ptr_t<const std::vector<uint8_t>>)> request_received{};
  };

  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) const {
    return notifications_.connect(callbacks);
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) const {
    return notifications_.connect(std::move(callbacks));
  }

  server_state(const server_state&) = delete;

  server_state(validated_arguments,
               std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
               const std::filesystem::path& socket_file_path,
               const server_options& options,
               std::function<bool(const peer_credentials&)> verify_peer)
      : dispatcher_client(weak_dispatcher),
        socket_file_path_(socket_file_path),
        options_(options),
        verify_peer_(verify_peer) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~server_state() override {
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
          if (shared_self->socket_path_health_check_peer_) {
            shared_self->socket_path_health_check_peer_->stop_notifications();
          }
          shared_self->close_acceptor();

          for (auto& [_, peer] : shared_self->peers_) {
            peer->stop_notifications();
          }
          shared_self->close_all_peers();

          // Keep state alive through the cancellation handlers queued by the
          // acceptor, sockets, and timers closed above.
          asio::post(shared_self->io_ctx_,
                     [shared_self] {
                     });
        });
  }

  void async_start() {
    std::lock_guard lock(submission_mutex_);
    enqueue_to_dispatcher([this, stop_generation = stop_generation_] {
      notification_scope_.start();
      bind(stop_generation);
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

  submission_result async_send(peer_id id,
                               const std::vector<uint8_t>& data) {
    return submit(
        id, data, protocol::type_size,
        [](server_state&, const auto& peer, const auto& data, session_id) {
          if (peer) {
            peer->send(data);
          }
        });
  }

  submission_result async_respond(peer_id id,
                                  request_id request_id_value,
                                  const std::vector<uint8_t>& data) {
    const auto result = submit(
        id, data, protocol::request_body_prefix_size,
        [request_id_value](server_state&, const auto& peer, const auto& data, session_id) {
          if (peer) {
            peer->send_response(request_id_value, data);
          }
        });
    // The peer and request IDs cannot be used after reconnecting.
    return result == submission_result::retryable ? submission_result::permanent_failure : result;
  }

  submission_result async_request(peer_id id,
                                  const std::vector<uint8_t>& data,
                                  async_request_callback callback) {
    return async_request_with_context(id,
                                      data,
                                      options_.common_parameters.request_timeout,
                                      with_context(std::move(callback)));
  }

  submission_result async_request(peer_id id,
                                  const std::vector<uint8_t>& data,
                                  std::chrono::milliseconds timeout,
                                  async_request_callback callback) {
    return async_request_with_context(id, data, timeout, with_context(std::move(callback)));
  }

  submission_result async_request_with_context(peer_id id,
                                               const std::vector<uint8_t>& data,
                                               async_request_callback_with_context callback) {
    return async_request_with_context(id,
                                      data,
                                      options_.common_parameters.request_timeout,
                                      std::move(callback));
  }

  submission_result async_request_with_context(peer_id id,
                                               const std::vector<uint8_t>& data,
                                               std::chrono::milliseconds timeout,
                                               async_request_callback_with_context callback) {
    if (!callback) {
      return submission_result::permanent_failure;
    }

    return submit(
        id, data, protocol::request_body_prefix_size,
        [id, deadline = asio_helper::time_point::after(timeout), callback = std::move(callback)](server_state& self, const auto& peer, const auto& data, session_id session) mutable {
          asio::error_code error;
          if (!peer) {
            error = asio::error::not_connected;
          } else if (asio_helper::time_point::now() >= deadline) {
            error = asio::error::timed_out;
          }

          if (error) {
            self.enqueue_to_dispatcher([callback = std::move(callback), error, session] {
              callback(error, nullptr, {.ended_session = session});
            });
            if (error == asio::error::timed_out) {
              peer->handle_error(error);
            }
            return;
          }

          self.send_request(id, not_null_shared_ptr_t<impl::peer>(peer), data, deadline, std::move(callback));
        });
  }

  void async_close_peer(peer_id id) {
    auto weak_self = weak_from_this();

    asio::post(
        io_ctx_,
        [weak_self, id] {
          if (auto self = weak_self.lock()) {
            self->close_peer(id);
          }
        });
  }

private:
  handler_signal<handlers,
                 &handlers::bound,
                 &handlers::bind_failed,
                 &handlers::session_started,
                 &handlers::session_ended,
                 &handlers::peer_error_occurred,
                 &handlers::received,
                 &handlers::request_received>
      notifications_;

  friend class server_test_access;

  template <typename Function>
  submission_result submit(peer_id id, const std::vector<uint8_t>& data, size_t body_prefix_size, Function function) {
    if (!protocol::fits_outgoing_payload(data.size(), options_.common_parameters.max_message_size, body_prefix_size) ||
        !send_submissions_.fits(data.size())) {
      return submission_result::permanent_failure;
    }

    std::shared_ptr<impl::peer> peer;
    std::lock_guard lock(submission_mutex_);
    if (!accepting_submissions_) {
      return submission_result::permanent_failure;
    }

    auto target = find_submission_target(id);
    peer = target.lock();
    if (!peer || peer->closed_on_executor()) {
      return submission_result::permanent_failure;
    }
    return send_submissions_.post(
        io_ctx_, data,
        [&] {
          return [weak_self = weak_from_this(), id, target, session = peer->get_session_id(), function = std::move(function)](const auto& data) mutable {
            if (auto self = weak_self.lock()) {
              auto peer = target.lock();
              auto current = self->peers_.find(id);
              if (!peer || current == self->peers_.end() || current->second.get() != peer || !peer->is_open()) {
                peer.reset();
              }
              function(*self, peer, data, session);
            }
          };
        },
        [&] {
          return peer->send_queue_congested();
        },
        [&] {
          peer->async_send_queue_congested();
        });
  }

  [[nodiscard]] std::weak_ptr<peer> find_submission_target(peer_id id) const {
    std::lock_guard lock(exposed_peers_mutex_);
    if (auto it = exposed_peers_.find(id); it != exposed_peers_.end()) {
      return it->second;
    }
    return {};
  }

  [[nodiscard]] bool has_exposed_peer(peer_id id) const {
    std::lock_guard lock(exposed_peers_mutex_);
    return exposed_peers_.contains(id);
  }

  // This method is executed in the dispatcher thread.
  void stop(std::function<void()> completion) {
    notification_scope_.stop();
    bind_retry_task_.cancel();
    socket_path_health_check_task_.cancel();
    {
      std::lock_guard lock(exposed_peers_mutex_);
      exposed_peers_.clear();
    }
    auto weak_self = weak_from_this();

    asio::post(
        io_ctx_,
        [weak_self, completion = std::move(completion)]() mutable {
          if (auto self = weak_self.lock()) {
            self->close_acceptor();
            self->close_all_peers();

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
  void bind(std::optional<uint64_t> restart_after = std::nullopt) {
    auto weak_self = weak_from_this();
    auto notification_token = notification_scope_.capture();

    asio::post(
        io_ctx_,
        [weak_self, notification_token, restart_after] {
          auto self = weak_self.lock();
          if (!self || !self->notification_scope_.is_current(notification_token)) {
            return;
          }

          if (restart_after) {
            // A previous stop has now removed its peers from the I/O state.
            // A later stop request must keep submissions closed.
            std::lock_guard lock(self->submission_mutex_);
            if (self->stop_generation_ == *restart_after) {
              self->accepting_submissions_ = true;
            }
          }

          if (self->acceptor_) {
            return;
          }

          asio::error_code error_code;
          auto endpoint = asio_helper::make_endpoint(self->socket_file_path_,
                                                     error_code);
          if (error_code) {
            self->handle_bind_failed(error_code,
                                     notification_token);
            return;
          }

          auto resolved_socket_file_path = runtime::make_socket_file_path_key(self->socket_file_path_);
          error_code = runtime::remove_socket_file_path(self->socket_file_path_, resolved_socket_file_path);
          if (error_code) {
            self->handle_bind_failed(error_code, notification_token);
            return;
          }

          self->acceptor_ = std::make_unique<asio::local::stream_protocol::acceptor>(self->io_ctx_);

          self->acceptor_->open(endpoint.protocol(),
                                error_code);
          if (error_code) {
            self->handle_bind_failed(error_code,
                                     notification_token);
            return;
          }

          self->acceptor_->bind(endpoint,
                                error_code);
          if (error_code) {
            self->handle_bind_failed(error_code,
                                     notification_token);
            return;
          }

          error_code = runtime::set_socket_file_path_owner(resolved_socket_file_path, self.get());
          if (error_code) {
            self->handle_bind_failed(error_code, notification_token);
            return;
          }
          self->bound_socket_file_path_ = std::move(resolved_socket_file_path);

          self->acceptor_->listen(asio::socket_base::max_listen_connections,
                                  error_code);
          if (error_code) {
            self->handle_bind_failed(error_code,
                                     notification_token);
            return;
          }

          self->notification_scope_.enqueue(
              notification_token,
              [self, notification_token] {
                self->notifications_.emit(&handlers::bound);
                self->notification_scope_.enqueue(notification_token, [self] {
                  self->run_socket_path_health_check();
                });
              });

          self->accept(notification_token);
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void handle_bind_failed(const asio::error_code& error_code,
                          notification_scope::token notification_token) {
    close_acceptor();

    notification_scope_.enqueue(
        notification_token,
        [self = shared_from_this(), error_code] {
          self->notifications_.emit(&handlers::bind_failed, error_code);
          self->schedule_bind_retry();
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void accept(notification_scope::token notification_token) {
    if (!notification_scope_.is_current(notification_token) ||
        !acceptor_) {
      return;
    }

    acceptor_->async_accept(
        [self = shared_from_this(), notification_token, generation = acceptor_generation_](auto&& error_code, auto socket) {
          self->handle_accept(error_code, std::move(socket), notification_token, generation);
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void handle_accept(const asio::error_code& error_code,
                     asio::local::stream_protocol::socket socket,
                     notification_scope::token notification_token,
                     uint64_t generation) {
    // A rebind can replace the acceptor without stopping the running session.
    if (generation != acceptor_generation_ || !notification_scope_.is_current(notification_token)) {
      return;
    }

    if (error_code) {
      if (error_code != asio::error::operation_aborted) {
        close_acceptor();

        notification_scope_.enqueue(
            notification_token,
            [self = shared_from_this()] {
              self->schedule_bind_retry();
            });
      }
      return;
    }

    handle_accepted_socket(std::move(socket), notification_token);
  }

  // This method is executed in the shared I/O runtime thread.
  void handle_accepted_socket(asio::local::stream_protocol::socket socket,
                              notification_scope::token notification_token) {
    if (!notification_scope_.is_current(notification_token)) {
      asio::error_code close_error_code;
      socket.close(close_error_code);
      return;
    }

    auto credentials = impl::make_peer_credentials(socket);
    auto id = ++next_peer_id_;
    not_null_shared_ptr_t<impl::peer> p(std::make_shared<impl::peer>(weak_dispatcher_,
                                                                     std::move(socket),
                                                                     options_,
                                                                     pending_receive_count_));
    peers_.emplace(id,
                   p);
    auto weak_self = weak_from_this();
    auto weak_p = make_weak(p);

    p->set_handlers({
        .ready = [weak_self, weak_p, id, credentials, notification_token, session = p->get_session_id()] {
          if (auto self = weak_self.lock()) {
            self->notification_scope_.enqueue(
                notification_token,
                [self, weak_p, id, credentials, session] {
                  if (verify_peer_or_reject(self->verify_peer_, credentials)) {
                    {
                      std::lock_guard lock(self->exposed_peers_mutex_);
                      self->exposed_peers_.emplace(id, weak_p);
                    }
                    self->announced_sessions_.insert(session);
                    self->notifications_.emit(&handlers::session_started, session_context{session, id}, credentials);
                  } else {
                    asio::post(
                        self->io_ctx_,
                        [weak_self = self->weak_from_this(), id] {
                          if (auto self = weak_self.lock()) {
                            self->close_peer(id);
                          }
                        });
                  }
                });
          }
        },
        .received = [weak_self, id](const auto& delivery) {
          if (auto self = weak_self.lock()) {
            self->enqueue_to_dispatcher([weak_self, id, delivery] {
              if (auto self = weak_self.lock();
                  self &&
                  self->has_exposed_peer(id)) {
                self->notifications_.emit(&handlers::received, id,
                                          delivery.data);
              }
            });
          }
        },
        .request_received = [weak_self, id](auto request_id, const auto& delivery) {
          if (auto self = weak_self.lock()) {
            self->enqueue_to_dispatcher([weak_self, id, request_id, delivery] {
              if (auto self = weak_self.lock();
                  self &&
                  self->has_exposed_peer(id)) {
                self->notifications_.emit(&handlers::request_received, id,
                                          request_id,
                                          delivery.data);
              }
            });
          }
        },
        .response_received = [weak_self, id, weak_p](auto request_id, auto&& buffer) {
          auto self = weak_self.lock();
          auto p = weak_p.lock();
          if (self && p) {
            if (auto it = self->peers_.find(id);
                it != self->peers_.end() && it->second.get() == p) {
              self->request_manager_.complete_response(id, request_id, buffer, [&] {
                return p->reserve_receive_slot();
              });
            }
          }
        },
        .transport_closed = [weak_self, id](const auto& error_code) {
          if (auto self = weak_self.lock()) {
            self->request_manager_.complete_peer(id, error_code);
          }
        },
        .error_occurred = [weak_self, id](auto&& error_code) {
          if (auto self = weak_self.lock()) {
            self->enqueue_to_dispatcher([weak_self, id, error_code] {
              if (auto self = weak_self.lock();
                  self &&
                  self->has_exposed_peer(id)) {
                self->notifications_.emit(&handlers::peer_error_occurred, id,
                                          error_code);
              }
            });
          }
        },
        .closed = [weak_self, id, session = p->get_session_id()](const auto& error_code) {
          if (auto self = weak_self.lock()) {
            asio::post(
                self->io_ctx_,
                [weak_self, id] {
                  if (auto self = weak_self.lock()) {
                    self->peers_.erase(id);
                  }
                });

            // Remote disconnects and peer I/O errors bypass close_peer(), so they
            // need this notification path. For local closes, enqueue_session_ended()
            // suppresses duplicates from the async_close completion callback.
            self->enqueue_session_ended(id, session, error_code);
          }
        },
    });

    p->async_start();

    accept(notification_token);
  }

  // This method is executed in the shared I/O runtime thread.
  void close_acceptor() {
    close_socket_path_health_check_peer();

    asio::error_code error_code;
    if (acceptor_) {
      ++acceptor_generation_;
      acceptor_->cancel(error_code);
      acceptor_->close(error_code);
      acceptor_.reset();
    }

    if (bound_socket_file_path_) {
      runtime::remove_socket_file_path_if_owned(*bound_socket_file_path_,
                                                this);
      bound_socket_file_path_.reset();
    }
  }

  // This method is executed in the dispatcher thread.
  void schedule_bind_retry() {
    socket_path_health_check_task_.cancel();

    if (!notification_scope_.running()) {
      return;
    }

    schedule_after(
        *this, bind_retry_task_, options_.server_parameters.bind_retry_interval,
        [this] {
          if (!notification_scope_.running()) {
            return;
          }

          bind();
        });
  }

  // This method is executed in the dispatcher thread.
  void run_socket_path_health_check() {
    if (!notification_scope_.running()) {
      return;
    }

    socket_path_health_check();
    schedule_after(*this, socket_path_health_check_task_,
                   options_.server_parameters.socket_path_health_check_interval,
                   [this] {
                     run_socket_path_health_check();
                   });
  }

  // This method is executed in the dispatcher thread.
  // Use a fresh connection for each probe to verify that the socket path still
  // accepts new connections. Reusing an established connection would not detect
  // an unlinked or replaced socket path. Close the probe connection on completion.
  void socket_path_health_check() {
    auto weak_self = weak_from_this();
    auto notification_token = notification_scope_.capture();

    asio::post(
        io_ctx_,
        [weak_self, notification_token] {
          auto self = weak_self.lock();
          if (!self ||
              !self->notification_scope_.is_current(notification_token) ||
              !self->acceptor_ ||
              self->socket_path_health_check_timeout_) {
            return;
          }

          auto timeout = std::make_shared<asio::steady_timer>(self->io_ctx_);
          self->socket_path_health_check_timeout_ = timeout;
          asio::error_code endpoint_error_code;
          auto endpoint = asio_helper::make_endpoint(self->socket_file_path_,
                                                     endpoint_error_code);
          if (endpoint_error_code) {
            self->handle_socket_path_health_check_failed(endpoint_error_code,
                                                         notification_token, timeout);
            return;
          }

          not_null_shared_ptr_t<asio::local::stream_protocol::socket> socket(std::make_shared<asio::local::stream_protocol::socket>(self->io_ctx_));

          asio_helper::expires_after(*timeout, self->options_.server_parameters.socket_path_health_check_timeout);
          timeout->async_wait([self, socket, timeout, notification_token](const auto& error_code) {
            // Cancellation must also close a probe whose connect is still pending.
            asio::error_code close_error_code;
            socket->close(close_error_code);
            if (!error_code) {
              self->handle_socket_path_health_check_failed(asio::error::timed_out,
                                                           notification_token, timeout);
            }
          });

          socket->async_connect(
              endpoint,
              [self, socket, timeout, notification_token](auto&& error_code) mutable {
                if (!self->is_current_socket_path_health_check(notification_token, timeout)) {
                  timeout->cancel();

                  asio::error_code close_error_code;
                  socket->close(close_error_code);
                  return;
                }

                if (error_code) {
                  timeout->cancel();
                  self->handle_socket_path_health_check_failed(error_code,
                                                               notification_token, timeout);
                  return;
                }

                not_null_shared_ptr_t<impl::peer> p(std::make_shared<impl::peer>(self->weak_dispatcher_,
                                                                                 std::move(*socket),
                                                                                 self->options_,
                                                                                 self->pending_receive_count_));
                self->socket_path_health_check_peer_ = p;
                auto weak_self = self->weak_from_this();

                p->set_handlers({
                    .health_check_response_received = [weak_self, timeout, notification_token] {
                      if (auto self = weak_self.lock();
                          self && self->is_current_socket_path_health_check(notification_token, timeout)) {
                        self->close_socket_path_health_check_peer();
                      }
                    },
                    .error_occurred = [weak_self, timeout, notification_token](auto&& error_code) {
                      if (auto self = weak_self.lock();
                          self && self->notification_scope_.is_current(notification_token)) {
                        asio::post(
                            self->io_ctx_,
                            [weak_self, timeout, error_code, notification_token] {
                              if (auto self = weak_self.lock()) {
                                self->handle_socket_path_health_check_failed(error_code,
                                                                             notification_token, timeout);
                              }
                            });
                      }
                    },
                    .closed = [weak_self, timeout, notification_token](const auto&) {
                      if (auto self = weak_self.lock();
                          self && self->notification_scope_.is_current(notification_token)) {
                        asio::post(
                            self->io_ctx_,
                            [weak_self, timeout, notification_token] {
                              if (auto self = weak_self.lock()) {
                                self->handle_socket_path_health_check_failed(asio::error::eof,
                                                                             notification_token, timeout);
                              }
                            });
                      }
                    },
                });

                p->async_start();
                p->async_send_health_check();
              });
        });
  }

  // This method is executed in the shared I/O runtime thread.
  [[nodiscard]] bool is_current_socket_path_health_check(
      notification_scope::token notification_token,
      const std::shared_ptr<asio::steady_timer>& timeout) const noexcept {
    return notification_scope_.is_current(notification_token) &&
           socket_path_health_check_timeout_ == timeout;
  }

  // This method is executed in the shared I/O runtime thread.
  void handle_socket_path_health_check_failed(const asio::error_code&,
                                              notification_scope::token notification_token,
                                              const std::shared_ptr<asio::steady_timer>& timeout) {
    if (!is_current_socket_path_health_check(notification_token, timeout)) {
      return;
    }

    close_acceptor();

    notification_scope_.enqueue(
        notification_token,
        [self = shared_from_this()] {
          self->schedule_bind_retry();
        });
  }

  // This method is executed in the shared I/O runtime thread.
  void close_peer(peer_id id, const asio::error_code& session_reason = asio::error::operation_aborted) {
    if (auto it = peers_.find(id);
        it != peers_.end()) {
      request_manager_.complete_peer(id,
                                     asio::error::operation_aborted);
      // When the server initiates a disconnect, removing the peer from peers_
      // may destroy it before its queued closed signal runs. Therefore, queue
      // the server-owned notification explicitly in the async_close completion
      // callback instead of relying on that signal. This also ensures the
      // socket is closed before session_ended is delivered.
      auto session = it->second->get_session_id();
      it->second->async_close([weak_self = weak_from_this(), id, session](const auto& error) {
        if (auto self = weak_self.lock()) {
          self->enqueue_session_ended(id, session, error);
        }
      },
                              session_reason);
      peers_.erase(it);
    }
  }

  void enqueue_session_ended(peer_id id, session_id session, const asio::error_code& error) {
    enqueue_to_dispatcher([this, id, session, error] {
      {
        std::lock_guard lock(exposed_peers_mutex_);
        exposed_peers_.erase(id);
      }
      // Already queued deliveries for this peer have run or been suppressed.
      if (announced_sessions_.erase(session)) {
        notifications_.emit(&handlers::session_ended, session_context{session, id}, error);
      }
    });
  }

  // This method is executed in the shared I/O runtime thread.
  void close_socket_path_health_check_peer() {
    if (socket_path_health_check_timeout_) {
      socket_path_health_check_timeout_->cancel();
      socket_path_health_check_timeout_.reset();
    }

    if (socket_path_health_check_peer_) {
      socket_path_health_check_peer_->async_close();
      socket_path_health_check_peer_.reset();
    }
  }

  // This method is executed in the shared I/O runtime thread.
  void close_all_peers() {
    request_manager_.complete_all(asio::error::operation_aborted);

    for (auto& [id, p] : peers_) {
      p->async_close([weak_self = weak_from_this(), id, session = p->get_session_id()](const auto& error) {
        if (auto self = weak_self.lock()) {
          self->enqueue_session_ended(id, session, error);
        }
      },
                     asio::error::operation_aborted);
    }

    peers_.clear();
  }

  // This method is executed in the shared I/O runtime thread.
  void send_request(peer_id peer_id_value,
                    not_null_shared_ptr_t<impl::peer> peer,
                    const std::vector<uint8_t>& data,
                    asio::steady_timer::time_point deadline,
                    async_request_callback_with_context callback) {
    auto id = request_manager_.add_with_context(peer_id_value, deadline, std::move(callback), [this, peer_id_value, weak_peer = make_weak(peer)](auto id) {
      if (auto peer = weak_peer.lock(); peer && peer->request_waits_to_write(id)) {
        peer->handle_error(asio::error::timed_out);
      } else {
        close_peer(peer_id_value, asio::error::timed_out);
      }
    },
                                                peer->get_session_id());

    if (id) {
      peer->send_request(*id, data, deadline);
    } else {
      peer->handle_error(asio::error::no_buffer_space);
    }
  }

  // Only accessed on the dispatcher.
  std::unordered_set<session_id> announced_sessions_;
  std::filesystem::path socket_file_path_;
  server_options options_;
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
  std::unique_ptr<asio::local::stream_protocol::acceptor> acceptor_;
  uint64_t acceptor_generation_{0};
  // Remember the absolute path resolved when the socket file was created.
  // If a symlink in an intermediate directory changes while the server is
  // running, resolving socket_file_path_ again may produce a different path.
  // Cleanup must use this saved path to remove the original socket file.
  std::optional<std::filesystem::path> bound_socket_file_path_;
  std::unordered_map<peer_id, not_null_shared_ptr_t<peer>> peers_;
  mutable std::mutex exposed_peers_mutex_;
  std::unordered_map<peer_id, std::weak_ptr<peer>> exposed_peers_;
  std::shared_ptr<peer> socket_path_health_check_peer_;
  // The active timer also identifies the individual probe on the I/O thread.
  // Late callbacks from a completed probe must not affect its successor.
  std::shared_ptr<asio::steady_timer> socket_path_health_check_timeout_;
  peer_id next_peer_id_{0};
  std::atomic_bool shutdown_started_{false};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::debounced_task bind_retry_task_{*this};
  dispatcher::extra::debounced_task socket_path_health_check_task_{*this};
};

} // namespace impl

// A facade that lets the public object be destroyed without waiting for the
// I/O thread while server_state remains alive until queued shutdown work ends.
class server final : public dispatcher::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

  not_null_shared_ptr_t<impl::server_state> state_;

public:
  using handlers = impl::server_state::handlers;

  // Report invalid options or an empty verifier without throwing.
  // Standard C++ allocation failures may still throw.
  [[nodiscard]] static std::expected<std::unique_ptr<server>, make_error> make(
      std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
      const std::filesystem::path& socket_file_path,
      const server_options& options = {},
      std::function<bool(const peer_credentials&)> verify_peer = default_verify_peer) {
    if (!options.validate()) {
      return std::unexpected(make_error::invalid_options);
    }
    if (!verify_peer) {
      return std::unexpected(make_error::empty_peer_verifier);
    }
    return std::unique_ptr<server>(new server(std::move(weak_dispatcher), socket_file_path, options, std::move(verify_peer)));
  }

  // Retain the returned subscription to receive callbacks on the dispatcher.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) const {
    return state_->connect(callbacks);
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) const {
    return state_->connect(std::move(callbacks));
  }

  server(const server&) = delete;

private:
  server(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
         const std::filesystem::path& socket_file_path,
         const server_options& options,
         std::function<bool(const peer_credentials&)> verify_peer)
      : dispatcher_client(weak_dispatcher),
        state_(std::make_shared<impl::server_state>(impl::validated_arguments{},
                                                    weak_dispatcher,
                                                    socket_file_path,
                                                    options,
                                                    std::move(verify_peer))) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

public:
  ~server() override {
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

  // Submit to a peer reported through peer_connected. Congestion closes only
  // that peer with asio::error::no_buffer_space. Retry a send or request with
  // the new peer ID after peer_connected. An unavailable peer ID, a payload
  // above the message or frame limit, or a payload too large for an empty
  // queue is permanently rejected.
  [[nodiscard]] submission_result async_send(peer_id id,
                                             const std::vector<uint8_t>& data) const {
    return state_->async_send(id,
                              data);
  }

  // A rejected reply cannot be retried on a replacement connection.
  [[nodiscard]] submission_result async_respond(peer_id id,
                                                request_id request_id_value,
                                                const std::vector<uint8_t>& data) const {
    return state_->async_respond(id,
                                 request_id_value,
                                 data);
  }

  // An empty completion handler returns permanent_failure. Rejected
  // submissions do not call the handler. An accepted request whose peer is
  // no longer available completes with asio::error::not_connected.
  // The deadline includes time spent waiting to send. Expiry completes the
  // request with asio::error::timed_out and closes the connection.
  [[nodiscard]] submission_result async_request(peer_id id,
                                                const std::vector<uint8_t>& data,
                                                async_request_callback callback) const {
    return state_->async_request(id,
                                 data,
                                 std::move(callback));
  }

  [[nodiscard]] submission_result async_request(peer_id id,
                                                const std::vector<uint8_t>& data,
                                                std::chrono::milliseconds timeout,
                                                async_request_callback callback) const {
    return state_->async_request(id,
                                 data,
                                 timeout,
                                 std::move(callback));
  }

  // Session information is provided for failures caused by a connection ending.
  [[nodiscard]] submission_result async_request_with_context(peer_id id,
                                                             const std::vector<uint8_t>& data,
                                                             async_request_callback_with_context callback) const {
    return state_->async_request_with_context(id,
                                              data,
                                              std::move(callback));
  }

  [[nodiscard]] submission_result async_request_with_context(peer_id id,
                                                             const std::vector<uint8_t>& data,
                                                             std::chrono::milliseconds timeout,
                                                             async_request_callback_with_context callback) const {
    return state_->async_request_with_context(id,
                                              data,
                                              timeout,
                                              std::move(callback));
  }

  void async_close_peer(peer_id id) const {
    state_->async_close_peer(id);
  }
};

} // namespace pqrs::unix_domain_stream
