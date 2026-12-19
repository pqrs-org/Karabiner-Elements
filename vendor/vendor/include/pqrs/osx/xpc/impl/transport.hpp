#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../client_recovery.hpp"
#include "../connection.hpp"
#include "../dictionary.hpp"
#include "../error.hpp"
#include "../listener_recovery.hpp"
#include "../options.hpp"
#include "../peer.hpp"
#include "../peers.hpp"
#include "../reply_token.hpp"
#include "../request_context.hpp"
#include "../types.hpp"
#include "send_submission_queue.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <dispatch/dispatch.h>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot.hpp>
#include <type_traits>
#include <utility>
#include <xpc/xpc.h>

namespace pqrs::osx::xpc {
class client;
class listener;
} // namespace pqrs::osx::xpc

namespace pqrs::osx::xpc::impl {

template <typename Options>
struct transport_role_storage;

template <>
struct transport_role_storage<listener_options> final {
  connection listener;
};

template <>
struct transport_role_storage<client_options> final {
};

template <typename Options>
struct transport_handlers;

template <>
struct transport_handlers<listener_options> final {
  std::function<void()> listener_started{};
  std::function<void(const listener_recovery_request&)> listener_recovery_required{};
  std::function<void(const peer_context&)> session_started{};
  std::function<void(const peer_context&, const std::error_code&)> session_ended{};
  // Reports a listener peer failure before its session starts.
  std::function<void(const peer_context&, const std::error_code&)> peer_setup_failed{};
  std::function<void(const peer_context&, std::shared_ptr<const std::vector<uint8_t>>)> message_received{};
  std::function<void(const request_context&, std::shared_ptr<const std::vector<uint8_t>>)> request_received{};

  [[nodiscard]] bool empty() const noexcept {
    return !listener_started &&
           !listener_recovery_required &&
           !session_started &&
           !session_ended &&
           !peer_setup_failed &&
           !message_received &&
           !request_received;
  }
};

template <>
struct transport_handlers<client_options> final {
  std::function<void(const client_recovery_request&)> client_recovery_required{};
  std::function<void(const std::error_code&)> connection_retry_scheduled{};
  std::function<void(const peer_context&)> session_started{};
  std::function<void(const peer_context&, const std::error_code&)> session_ended{};
  std::function<void(const peer_context&, std::shared_ptr<const std::vector<uint8_t>>)> message_received{};
  std::function<void(const request_context&, std::shared_ptr<const std::vector<uint8_t>>)> request_received{};

  [[nodiscard]] bool empty() const noexcept {
    return !client_recovery_required &&
           !connection_retry_scheduled &&
           !session_started &&
           !session_ended &&
           !message_received &&
           !request_received;
  }
};

template <typename Options>
class transport : public pqrs::dispatcher::dispatcher_client {
  friend class ::pqrs::osx::xpc::client;
  friend class ::pqrs::osx::xpc::listener;
  friend class transport_test_access;

  // The transport queue owns shutdown. The dispatcher can claim failure
  // before its cleanup block runs on that queue.
  enum class lifecycle_state {
    active,
    stopping,
    stopped,
    recovery_required,
    failure_pending,
    failed,
  };

  pqrs::dispatcher::dispatcher_client_constructor_exception_guard constructor_guard_{*this};

public:
  using handlers = transport_handlers<Options>;

  // All handlers and completions run on the supplied dispatcher. Empty handlers
  // are skipped. Keep the connection alive while its handlers are needed.
  // Reset it and destroy or recreate the transport outside signal delivery.
  // If a handler throws, the remaining subscribers still receive that notification.
  // During explicit stop, exceptions are logged so cleanup can finish. In normal
  // operation, the first exception triggers recovery.
  // session_started reports a peer ready for application messages.
  // session_ended reports the end of an established session. Use context.session
  // to correlate these notifications and failures of pending requests.
  // Terminal failures stop processing, abandon pending operations, and report
  // the recommended recovery action. Clear active session state when replacing
  // a failed transport.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    // Copying a callable can destroy this transport.
    auto weak = pqrs::make_weak(notifications_);
    return subscribe(weak, handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    return subscribe(pqrs::make_weak(notifications_), std::move(callbacks));
  }

private:
  transport(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
            const Options& options)
      : dispatcher_client(dispatcher),
        options_(options) {
    static_assert(std::is_same_v<Options,
                                 listener_options> ||
                  std::is_same_v<Options,
                                 client_options>);

    constructor_guard_.initialize([&] {
      queue_ = dispatch_queue_create("org.pqrs.xpc.transport",
                                     DISPATCH_QUEUE_SERIAL);
    });
  }

  transport(const transport&) = delete;

public:
  ~transport() override {
    detach_from_dispatcher();

    dispatch_sync(
        queue_,
        ^{
          *alive_ = false;
          if constexpr (is_listener()) {
            role_storage_.listener.cancel();
          }
          clear_peers();
        });

    dispatch_release(queue_);
  }

  void async_start() {
    dispatch_async(
        queue_,
        ^{
          if (started_ || !is_active()) {
            return;
          }

          started_ = true;

          run_guarded([&] {
            start();
          });

          tick();
        });
  }

  // Permanently stop this instance and reject subsequent submissions. Completion
  // runs on the dispatcher after session_ended for the announced sessions.
  // Retain the instance, subscriptions, and running dispatcher until completion.
  // Terminal failures use their recovery notifications.
  void async_stop(std::function<void()> completion = {}) {
    auto callback = completion ? std::make_shared<const std::function<void()>>(std::move(completion)) : nullptr;
    std::lock_guard lock(submission_mutex_);
    stop_requested_ = true;
    dispatch_async(
        queue_,
        ^{
          try {
            stop();
          } catch (...) {
            stop_on_unexpected_exception();
          }

          if (callback) {
            try {
              enqueue_notification([callback] {
                (*callback)();
              },
                                   true);
            } catch (...) {
              stop_on_unexpected_exception();
            }
          }
        });
  }

  // For anonymous listeners, after listener_started.
  [[nodiscard]] object copy_endpoint() const
    requires(std::is_same_v<Options, listener_options>)
  {
    __block object result;

    dispatch_sync(
        queue_,
        ^{
          result = role_storage_.listener.copy_endpoint();
        });

    return result;
  }

  // Callers must not mutate the shared payload. An accepted payload is retained
  // until the queued work completes. If its session closes, it is discarded.
  [[nodiscard]] submission_result async_send(peer_id id,
                                             pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data) {
    return async_send(id, std::move(data), std::nullopt);
  }

  // Pass the session from session_started to restrict acceptance to that session.
  [[nodiscard]] submission_result async_send(peer_id id,
                                             pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data,
                                             std::optional<session_id> expected_session) {
    std::lock_guard lock(submission_mutex_);
    auto admission = reserve_submission(id, data->size(), expected_session);
    if (!admission.reserved) {
      return admission.result;
    }

    dispatch_async(
        queue_,
        ^{
          static_cast<void>(admission.reserved);
          run_guarded([&] {
            if (auto peer = find_ready_peer(id, admission.session)) {
              auto message = make_message(data);
              if (!peer->get_connection().send_message(message)) {
                invalidate(id, errc::connection_invalid);
              }
            }
          });
        });
    return submission_result::accepted;
  }

  struct async_request_parameters final {
    peer_id id;
    pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data;
    pqrs::osx::xpc::completion completion;
  };

  [[nodiscard]] submission_result async_request(async_request_parameters parameters) {
    return async_request(std::move(parameters), std::nullopt);
  }

  [[nodiscard]] submission_result async_request(async_request_parameters parameters,
                                                std::optional<session_id> expected_session) {
    completion_with_context callback;
    if (parameters.completion) {
      callback = [completion = std::move(parameters.completion)](request_result result, request_completion_context) {
        completion(std::move(result));
      };
    }
    return async_request_with_context(
        {
            .id = parameters.id,
            .data = std::move(parameters.data),
            .completion = std::move(callback),
        },
        expected_session);
  }

  struct async_request_with_context_parameters final {
    peer_id id;
    pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data;
    pqrs::osx::xpc::completion_with_context completion;
  };

  // Only accepted requests invoke the completion. The deadline starts at
  // submission. Expiration before sending or while awaiting a reply closes
  // the peer, as does exceeding max_pending_request_count. Pass the session
  // from session_started to restrict acceptance to that session.
  [[nodiscard]] submission_result async_request_with_context(async_request_with_context_parameters parameters) {
    return async_request_with_context(std::move(parameters), std::nullopt);
  }

  [[nodiscard]] submission_result async_request_with_context(async_request_with_context_parameters parameters,
                                                             std::optional<session_id> expected_session) {
    const auto deadline = std::chrono::steady_clock::now() + options_.common_parameters.request_timeout;
    // Block capture must only copy a shared pointer while the submission lock
    // is held. A completion's copy constructor may run user code.
    auto request = std::make_shared<const async_request_with_context_parameters>(std::move(parameters));
    std::lock_guard lock(submission_mutex_);
    auto admission = reserve_submission(request->id, request->data->size(), expected_session);
    if (!admission.reserved) {
      return admission.result;
    }

    dispatch_async(
        queue_,
        ^{
          static_cast<void>(admission.reserved);
          run_guarded([&] {
            const auto& parameters = *request;
            auto peer = find_ready_peer(parameters.id, admission.session);
            if (!peer) {
              const request_completion_context context{
                  .ended_session = admission.session->end_notification_scheduled
                                       ? std::optional{admission.session->id}
                                       : std::nullopt,
              };
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::not_ready)), context);

            } else if (std::chrono::steady_clock::now() >= deadline) {
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::request_timeout)),
                       {.ended_session = peer->make_context(parameters.id).session});
              invalidate(parameters.id, errc::request_timeout);

            } else if (peer->get_pending_application_request_count() >= options_.common_parameters.max_pending_request_count) {
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::too_many_requests)),
                       {.ended_session = peer->make_context(parameters.id).session});
              invalidate(parameters.id, errc::too_many_requests);

            } else {
              send_request({
                  .id = parameters.id,
                  .message = make_message(parameters.data),
                  .completion = parameters.completion,
                  .deadline = deadline,
                  .handshake = false,
              });
            }
          });
        });
    return submission_result::accepted;
  }

  // A reply token belongs to its original session. A rejected reply leaves
  // the token unconsumed, so a smaller reply may fit while the session is alive.
  [[nodiscard]] submission_result async_reply(reply_token token,
                                              pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data) {
    auto& state = *token.state_;
    std::scoped_lock lock(submission_mutex_, state.submission_mutex);
    if (state.submitted) {
      return submission_result::permanent_failure;
    }

    auto admission = reserve_submission(state.peer, data->size(), std::nullopt, &state.session);
    if (!admission.reserved) {
      return submission_result::permanent_failure;
    }

    state.submitted = true;
    dispatch_async(
        queue_,
        ^{
          static_cast<void>(admission.reserved);
          run_guarded([&] {
            auto& state = *token.state_;

            auto found_peer = peers_.find(state.peer);
            // Check session identity before accessing the mutable reply dictionary,
            // which may belong to another transport's queue.
            if (!found_peer ||
                !found_peer->matches_session(state.session)) {
              return;
            }

            if (auto reply = std::move(state.reply_dictionary)) {
              reply.set_uint64(type_key,
                               static_cast<uint64_t>(message_type::data));
              reply.set_data(data_key,
                             *data);
              if (!found_peer->get_connection().send_message(reply)) {
                invalidate(state.peer,
                           errc::connection_invalid);
              }
            }
          });
        });
    return submission_result::accepted;
  }

  // Pass the session from the peer context to cancel only that session.
  // The check runs on the transport queue immediately before invalidation.
  void async_cancel_peer(peer_id id, session_id expected_session) {
    dispatch_async(
        queue_,
        ^{
          run_guarded([&] {
            auto peer = peers_.find(id);
            if (!peer || peer->make_context(id).session != expected_session) {
              return;
            }
            invalidate(id,
                       errc::cancelled);
          });
        });
  }

private:
  // Called with submission_mutex_ held through queue submission.
  send_submission_queue::admission reserve_submission(
      peer_id id, size_t size, std::optional<session_id> expected_session,
      const std::weak_ptr<peer::session_identity>* reply_session = nullptr) {
    if (stop_requested_ || !is_active()) {
      return {};
    }
    if (size > options_.common_parameters.max_message_size) {
      return {};
    }

    auto admission = send_submissions_.reserve(id, size, expected_session, reply_session);
    if (admission.result == submission_result::retryable && admission.session) {
      async_invalidate_congested_peer(id, admission.session);
    }
    return admission;
  }

  [[nodiscard]] peer* find_ready_peer(peer_id id,
                                      const std::weak_ptr<peer::session_identity>& session) noexcept {
    auto peer = peers_.find(id);
    return peer && peer->ready_for_communication() && peer->matches_session(session) ? peer : nullptr;
  }

  void async_invalidate_congested_peer(peer_id id,
                                       std::weak_ptr<peer::session_identity> session) {
    dispatch_async(
        queue_,
        ^{
          run_guarded([&] {
            if (auto peer = peers_.find(id); peer && peer->matches_session(session)) {
              invalidate(id, errc::send_queue_full);
            }
          });
        });
  }

  [[nodiscard]] bool is_active() const noexcept {
    return lifecycle_->load() == lifecycle_state::active;
  }

  void stop() {
    auto expected = lifecycle_state::active;
    if (!lifecycle_->compare_exchange_strong(expected, lifecycle_state::stopping)) {
      if (expected == lifecycle_state::failure_pending) {
        // Finish the claimed failure before posting stop completion.
        stop_on_unexpected_exception();
      }
      return;
    }

    if constexpr (is_listener()) {
      role_storage_.listener.cancel();
    }
    for (auto id : peers_.ids()) {
      invalidate(id, errc::cancelled);
    }
    lifecycle_->store(lifecycle_state::stopped);
  }

  void clear_peers() {
    send_submissions_.clear();
    peers_.clear();
  }

  enum class message_type : uint64_t {
    hello = 1,
    hello_reply,
    data,
  };

  enum class peer_failure_action {
    interrupt,
    invalidate,
  };

  static constexpr char type_key[]{"type"};
  static constexpr char data_key[]{"data"};

  [[nodiscard]] static constexpr bool is_listener() noexcept {
    return std::is_same_v<Options,
                          listener_options>;
  }

  [[nodiscard]] std::chrono::milliseconds reconnect_interval() const noexcept {
    if constexpr (is_listener()) {
      // Listeners do not retry handshakes or reconnect their accepted peers.
      return std::chrono::milliseconds::zero();
    } else {
      return options_.client_parameters.reconnect_interval;
    }
  }

  // All transport state changes run on queue_. Never unwind into libdispatch.
  template <typename Function>
  void run_guarded(Function&& function) noexcept {
    const auto state = lifecycle_->load();
    if (state != lifecycle_state::active && state != lifecycle_state::recovery_required) {
      return;
    }

    try {
      function();
    } catch (...) {
      stop_on_unexpected_exception();
    }
  }

  void stop_on_unexpected_exception() noexcept {
    try {
      const auto state = lifecycle_->load();
      if (state != lifecycle_state::active &&
          state != lifecycle_state::stopping &&
          state != lifecycle_state::failure_pending) {
        return;
      }

      lifecycle_->store(lifecycle_state::failed);
      // Stop potentially partially updated state without replaying messages.
      if constexpr (is_listener()) {
        role_storage_.listener.cancel();
      }
      clear_peers();

      enqueue_to_dispatcher([this] {
        try {
          if constexpr (is_listener()) {
            listener_recovery_request request{
                .error = make_error_code(errc::unexpected_exception),
                .recommended_action = listener_recovery_action::recreate_listener,
            };
            notify<&handlers::listener_recovery_required>(request);
          } else {
            client_recovery_request request{
                .error = make_error_code(errc::unexpected_exception),
                .recommended_action = client_recovery_action::recreate_client,
            };
            notify<&handlers::client_recovery_required>(request);
          }
        } catch (...) {
          std::fputs("XPC transport error creation or notification threw an exception\n",
                     stderr);
        }
      });
    } catch (...) {
      // Reporting is best effort; never unwind into libdispatch.
      std::fputs("XPC transport exception could not be reported\n", stderr);
    }
  }

  [[nodiscard]] listener_recovery_action recommended_listener_recovery_action(errc error) const noexcept
    requires(std::is_same_v<Options, listener_options>)
  {
    if (error == errc::invalid_signing_requirement) {
      return listener_recovery_action::correct_configuration;
    }

    if (error == errc::connection_invalid &&
        !options_.listener_parameters.service_name.empty()) {
      return listener_recovery_action::restart_process;
    }

    return listener_recovery_action::recreate_listener;
  }

  [[nodiscard]] client_recovery_action recommended_client_recovery_action(errc error) const noexcept
    requires(std::is_same_v<Options, client_options>)
  {
    switch (error) {
      case errc::signature_rejected:
        return client_recovery_action::recreate_client_after_peer_update;

      case errc::invalid_signing_requirement:
        return client_recovery_action::correct_configuration;

      default:
        return client_recovery_action::recreate_client;
    }
  }

  void terminate_listener(errc error)
    requires(std::is_same_v<Options, listener_options>)
  {
    auto expected = lifecycle_state::active;
    if (!lifecycle_->compare_exchange_strong(expected, lifecycle_state::recovery_required)) {
      return;
    }

    role_storage_.listener.cancel();
    clear_peers();

    listener_recovery_request request{
        .error = make_error_code(error),
        .recommended_action = recommended_listener_recovery_action(error),
    };

    enqueue_notification([this, request] {
      notify<&handlers::listener_recovery_required>(request);
    });
  }

  void terminate_client(errc error,
                        std::optional<peer_id> invalidated_peer = std::nullopt)
    requires(std::is_same_v<Options, client_options>)
  {
    auto expected = lifecycle_state::active;
    if (!lifecycle_->compare_exchange_strong(expected, lifecycle_state::recovery_required)) {
      return;
    }

    // Invalidate after leaving the active state to suppress automatic retry.
    if (invalidated_peer) {
      invalidate(*invalidated_peer,
                 error);
    }

    clear_peers();

    client_recovery_request request{
        .error = make_error_code(error),
        .recommended_action = recommended_client_recovery_action(error),
    };

    enqueue_notification([this, request] {
      notify<&handlers::client_recovery_required>(request);
    });
  }

  using notification = std::function<void(const handlers&)>;
  using notification_signal = signal_slot::signal<void(const notification&, std::exception_ptr&)>;

  static signal_slot::scoped_connection subscribe(const std::weak_ptr<notification_signal>& weak,
                                                  handlers&& callbacks) {
    if (callbacks.empty()) {
      return {};
    }

    auto stored = std::make_shared<handlers>(std::move(callbacks));
    if (auto notifications = weak.lock()) {
      return notifications->connect([stored = std::move(stored)](const notification& deliver, std::exception_ptr& first_error) {
        try {
          deliver(*stored);
        } catch (...) {
          if (!first_error) {
            first_error = std::current_exception();
          }
        }
      });
    }

    return {};
  }

  template <auto Member, typename... Args>
  void notify(const Args&... args) {
    std::exception_ptr first_error;
    (*notifications_)([&](const handlers& callbacks) {
      if (const auto& callback = callbacks.*Member) {
        callback(args...);
      }
    },
                      first_error);
    if (first_error) {
      std::rethrow_exception(first_error);
    }
  }

  template <typename Function>
  void enqueue_notification(Function&& function, bool deliver_after_failure = false) {
    enqueue_to_dispatcher([this, lifecycle = lifecycle_, function = std::forward<Function>(function), deliver_after_failure] {
      const auto state = lifecycle->load();
      if (!deliver_after_failure &&
          (state == lifecycle_state::failure_pending || state == lifecycle_state::failed)) {
        return;
      }

      try {
        function();
      } catch (...) {
        auto expected = lifecycle_state::active;
        if (deliver_after_failure ||
            !lifecycle->compare_exchange_strong(expected, lifecycle_state::failure_pending)) {
          // Shutdown already owns the transport. Let its callbacks drain.
          std::fputs("XPC shutdown callback threw an exception\n", stderr);
          return;
        }
        auto alive = alive_;
        dispatch_async(
            queue_,
            ^{
              // This block can run after destruction. The captured lifetime flag
              // survives the transport and is accessed only on queue_. Check it
              // before touching this; stop_on_unexpected_exception() cleans up protocol state on this queue.
              if (!*alive) {
                return;
              }

              stop_on_unexpected_exception();
            });
      }
    });
  }

  bool apply_peer_signing_requirement(connection& connection) const {
    return !options_.common_parameters.signing_requirement ||
           connection.set_peer_code_signing_requirement(
               options_.common_parameters.signing_requirement->c_str()) == 0;
  }

  static errc connection_error(xpc_object_t event) {
    if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
      return errc::connection_interrupted;
    }

    if (event == XPC_ERROR_PEER_CODE_SIGNING_REQUIREMENT) {
      return errc::signature_rejected;
    }

    return errc::connection_invalid;
  }

  static dictionary make_message(const pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>>& data) {
    dictionary result;
    result.set_uint64(type_key, static_cast<uint64_t>(message_type::data));
    result.set_data(data_key,
                    *data);
    return result;
  }

  struct received_message final {
    message_type type;
    std::shared_ptr<const std::vector<uint8_t>> data;
  };

  std::expected<received_message, errc> read_message(xpc_object_t event,
                                                     std::optional<message_type> expected_type = {}) const {
    auto message = dictionary::from_xpc_object(event);
    if (!message) {
      return std::unexpected(connection_error(event));
    }

    auto raw_type = message->get_uint64(type_key);
    if (!raw_type) {
      return std::unexpected(errc::invalid_message);
    }

    auto type = static_cast<message_type>(*raw_type);
    if ((type != message_type::hello &&
         type != message_type::hello_reply &&
         type != message_type::data) ||
        (expected_type &&
         type != *expected_type) ||
        // hello_reply must arrive through the reply handler registered by
        // send_message_with_reply when sending hello, with expected_type set to
        // hello_reply. Reject hello_reply messages received through any other path.
        (!expected_type &&
         type == message_type::hello_reply)) {
      return std::unexpected(errc::invalid_message);
    }

    // Control messages have no application payload.
    if (type != message_type::data) {
      return received_message{
          .type = type,
          .data = {},
      };
    }

    auto value = message->get_data(data_key,
                                   {
                                       .max_size = options_.common_parameters.max_message_size,
                                   });
    if (!value) {
      return std::unexpected(value.error());
    }

    return received_message{
        .type = type,
        .data = std::make_shared<const std::vector<uint8_t>>(std::move(*value)),
    };
  }

  void start() {
    if constexpr (is_listener()) {
      start_listener();
    } else {
      start_client();
    }
  }

  void start_listener()
    requires(std::is_same_v<Options, listener_options>)
  {
    auto& listener = role_storage_.listener;

    listener = connection::create_listener(options_,
                                           queue_);
    if (!listener.get()) {
      terminate_listener(errc::connection_invalid);
      return;
    }

    if (!apply_peer_signing_requirement(listener)) {
      terminate_listener(errc::invalid_signing_requirement);
      return;
    }

    auto alive = alive_;
    listener.set_event_handler(
        ^(xpc_object_t event) {
          if (!*alive) {
            return;
          }

          run_guarded([&] {
            if (xpc_get_type(event) == XPC_TYPE_CONNECTION) {
              // Take ownership before checking the limit so a rejected suspended
              // connection is resumed, cancelled, and released by RAII.
              auto peer_connection = connection::from_peer(static_cast<xpc_connection_t>(event));

              if (!is_active() ||
                  peers_.size() >= options_.listener_parameters.max_peer_count) {
                return;
              }

              // Reject this connection if its signing requirement cannot be applied.
              if (!add_peer(std::move(peer_connection))) {
                return;
              }
            } else {
              terminate_listener(connection_error(event));
            }
          });
        });

    listener.resume();

    enqueue_notification([this] {
      notify<&handlers::listener_started>();
    });
  }

  void start_client()
    requires(std::is_same_v<Options, client_options>)
  {
    auto connection = connection::create_client(options_,
                                                queue_);
    if (!connection.get()) {
      enqueue_notification([this] {
        notify<&handlers::connection_retry_scheduled>(make_error_code(errc::connection_invalid));
      });

      reconnect_at_ = std::chrono::steady_clock::now() + reconnect_interval();
      return;
    }

    auto added_peer = add_peer(std::move(connection));
    if (!added_peer) {
      terminate_client(added_peer.error());
    }
  }

  [[nodiscard]] std::expected<peer_id, errc> add_peer(connection connection) {
    connection.set_target_queue(queue_);

    if (!apply_peer_signing_requirement(connection)) {
      return std::unexpected(errc::invalid_signing_requirement);
    }

    auto added_peer = peers_.add(std::move(connection));
    auto id = added_peer.first;
    auto& peer_connection = added_peer.second.get_connection();

    auto alive = alive_;
    peer_connection.set_event_handler(
        ^(xpc_object_t event) {
          if (!*alive) {
            return;
          }

          run_guarded([&] {
            handle_event(id,
                         event);
          });
        });

    peer_connection.resume();

    if (!is_listener()) {
      begin_handshake(id);
    }

    return id;
  }

  void begin_handshake(peer_id id) {
    dictionary message;
    message.set_uint64(type_key,
                       static_cast<uint64_t>(message_type::hello));

    send_request({
        .id = id,
        .message = message,
        .completion = {},
        .deadline = std::chrono::steady_clock::now() + options_.common_parameters.request_timeout,
        .handshake = true,
    });
  }

  void mark_ready_for_communication(peer_id id,
                                    peer& peer) {
    if (!peer.mark_ready_for_communication()) {
      return;
    }

    send_submissions_.mark_ready(id, peer.get_session());
    auto context = peer.make_context(id);
    enqueue_notification([this, context] {
      notify<&handlers::session_started>(context);
    });
  }

  // XPC transfers the request's reply context at most once.
  // Ordinary messages have no reply context.
  static std::optional<dictionary> create_reply(xpc_object_t request) noexcept {
    auto reply = adopt_xpc_object(xpc_dictionary_create_reply(request));
    return dictionary::from_xpc_object(reply.get());
  }

  void handle_event(peer_id id,
                    xpc_object_t event) {
    auto found_peer = peers_.find(id);
    if (!found_peer) {
      return;
    }

    auto data = read_message(event);
    if (!data) {
      handle_connection_event_failure(id,
                                      data.error());
      return;
    }

    auto reply = create_reply(event);
    if (data->type == message_type::hello) {
      handle_hello(id,
                   *found_peer,
                   std::move(reply));
    } else {
      handle_application_message(id,
                                 *found_peer,
                                 std::move(reply),
                                 data->data);
    }
  }

  void handle_hello(peer_id id,
                    peer& target_peer,
                    std::optional<dictionary> reply) {
    if (!is_listener() ||
        !reply) {
      invalidate(id,
                 errc::invalid_message);
      return;
    }

    mark_ready_for_communication(id,
                                 target_peer);
    reply->set_uint64(type_key,
                      static_cast<uint64_t>(message_type::hello_reply));

    if (!target_peer.get_connection().send_message(*reply)) {
      invalidate(id,
                 errc::connection_invalid);
    }
  }

  void handle_application_message(peer_id id,
                                  peer& target_peer,
                                  std::optional<dictionary> reply,
                                  std::shared_ptr<const std::vector<uint8_t>> data) {
    // Reply handlers and event handlers have no cross-handler ordering guarantee.
    // Any application message from the server demonstrates that the connection
    // is ready, even if it arrives before the handshake reply handler runs.
    if (!target_peer.ready_for_communication()) {
      if (is_listener()) {
        invalidate(id,
                   errc::not_ready);
        return;
      }

      mark_ready_for_communication(id,
                                   target_peer);
    }

    auto reservation = target_peer.reserve_receive_slot(options_.common_parameters.max_pending_receive_count,
                                                        pending_receive_count_,
                                                        options_.common_parameters.max_total_pending_receive_count);
    if (!reservation) {
      invalidate(id, errc::receive_queue_full);
      return;
    }

    if (reply) {
      auto token = reply_token(std::move(*reply), id, target_peer.get_session());

      auto context = request_context{
          .peer = target_peer.make_context(id),
          .reply = token,
      };

      enqueue_notification([this, context, data, reservation = std::move(reservation)] {
        static_cast<void>(reservation);
        notify<&handlers::request_received>(context,
                                            data);
      });

    } else {
      auto context = target_peer.make_context(id);
      enqueue_notification([this, context, data, reservation = std::move(reservation)] {
        static_cast<void>(reservation);
        notify<&handlers::message_received>(context,
                                            data);
      });
    }
  }

  struct send_request_parameters final {
    peer_id id;
    // Borrowed only for the duration of send_request; never captured by queued work.
    const dictionary& message;
    pqrs::osx::xpc::completion_with_context completion;
    std::chrono::steady_clock::time_point deadline;
    bool handshake;
  };

  void send_request(const send_request_parameters& parameters) {
    // The asynchronous reply handler needs its own copy of the peer ID.
    auto id = parameters.id;

    auto peer = peers_.find(id);
    if (!peer) {
      complete(parameters.completion,
               std::unexpected(make_error_code(errc::not_ready)));
      return;
    }

    // Request ID wraparound is intentionally permitted.
    auto request = ++next_request_id_;

    peer->add_pending_request(
        request,
        pqrs::osx::xpc::peer::pending_request{
            .completion = parameters.completion,
            .deadline = parameters.deadline,
            .handshake = parameters.handshake,
        });

    auto alive = alive_;
    connection::send_message_with_reply_parameters send_message_parameters{
        .message = parameters.message,
        .queue = queue_,
    };
    // Assign the Block separately because clang-format misformats a Block in a designated initializer.
    send_message_parameters.handler = ^(xpc_object_t event) {
      if (!*alive) {
        return;
      }

      run_guarded([&] {
        handle_reply(id,
                     request,
                     event);
      });
    };

    auto sent = peer->get_connection().send_message_with_reply(send_message_parameters);
    if (!sent) {
      // Invalidation consumes pending requests and reports their failure immediately.
      invalidate(id,
                 errc::connection_invalid);
    }
  }

  void handle_reply(peer_id id,
                    uint64_t request_id,
                    xpc_object_t event) {
    auto found_peer = peers_.find(id);
    if (!found_peer) {
      return;
    }

    auto request_state = found_peer->take_pending_request(request_id);
    if (!request_state) {
      return;
    }

    if (std::chrono::steady_clock::now() >= request_state->deadline) {
      complete(request_state->completion,
               std::unexpected(make_error_code(errc::request_timeout)),
               {.ended_session = found_peer->make_context(id).session});
      invalidate(id, errc::request_timeout);
      return;
    }

    auto data = read_message(event,
                             request_state->handshake
                                 ? message_type::hello_reply
                                 : message_type::data);
    if (!data) {
      handle_reply_failure(id,
                           *request_state,
                           data.error(),
                           event);
      return;
    }

    if (request_state->handshake) {
      mark_ready_for_communication(id,
                                   *found_peer);
    } else if (request_state->completion) {
      auto reservation = found_peer->reserve_receive_slot(options_.common_parameters.max_pending_receive_count,
                                                          pending_receive_count_,
                                                          options_.common_parameters.max_total_pending_receive_count);
      if (!reservation) {
        complete(std::move(request_state->completion), std::unexpected(make_error_code(errc::receive_queue_full)),
                 {.ended_session = found_peer->make_context(id).session});
        invalidate(id, errc::receive_queue_full);
        return;
      }

      complete(std::move(request_state->completion),
               pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>>(std::move(data->data)),
               {}, std::move(reservation));
    }
  }

  void handle_reply_failure(peer_id id,
                            const peer::pending_request& request_state,
                            errc error,
                            xpc_object_t event) {
    // The invalidation reply can arrive before the connection event. An
    // interrupted application reply can also mean the remote discarded it.
    const bool ends_session = event == XPC_ERROR_CONNECTION_INVALID ||
                              request_state.handshake ||
                              (!is_listener() && error == errc::signature_rejected) ||
                              xpc_get_type(event) == XPC_TYPE_DICTIONARY;
    request_completion_context context;
    if (ends_session) {
      if (auto found = peers_.find(id); found && found->ready_for_communication()) {
        context.ended_session = found->make_context(id).session;
      }
    }
    complete(request_state.completion, std::unexpected(make_error_code(error)), context);

    if (request_state.handshake &&
        error == errc::connection_interrupted) {
      // XPC can reuse this connection. Retry the probe without replacing it.
      fail_peer(id,
                error,
                peer_failure_action::interrupt);
      return;
    }

    if constexpr (!is_listener()) {
      if (error == errc::signature_rejected) {
        // A client-side signing requirement cannot become satisfied by retrying.
        terminate_client(error,
                         id);
        return;
      }
    }

    if (ends_session) {
      invalidate(id,
                 error);
    }
  }

  void complete(completion_with_context callback,
                request_result result,
                request_completion_context context = {},
                std::shared_ptr<const void> reservation = {}) {
    if (callback) {
      enqueue_notification([callback = std::move(callback), result = std::move(result), context, reservation = std::move(reservation)] {
        static_cast<void>(reservation);
        callback(result, context);
      });
    }
  }

  void fail_all_pending_requests(peer& peer,
                                 errc error, std::optional<session_id> session) {
    for (const auto& [id, request] : peer.take_pending_requests()) {
      complete(request.completion,
               std::unexpected(make_error_code(error)), {.ended_session = session});
    }
  }

  void handle_connection_event_failure(peer_id id,
                                       errc error) {
    fail_peer(id,
              error,
              error == errc::connection_interrupted
                  ? peer_failure_action::interrupt
                  : peer_failure_action::invalidate);
  }

  void invalidate(peer_id id,
                  errc reason) {
    fail_peer(id,
              reason,
              peer_failure_action::invalidate);
  }

  void fail_peer(peer_id id,
                 errc reason,
                 peer_failure_action action) {
    if (auto found_peer = peers_.find(id); found_peer) {
      auto was_ready_for_communication = found_peer->ready_for_communication();
      auto context = found_peer->make_context(id);
      auto session = found_peer->get_session().lock();

      if (action == peer_failure_action::interrupt &&
          !found_peer->mark_connection_interrupted(std::chrono::steady_clock::now() + reconnect_interval())) {
        return;
      }

      send_submissions_.remove(id);
      const auto ended_session = was_ready_for_communication ? std::optional{context.session} : std::nullopt;
      fail_all_pending_requests(*found_peer,
                                reason, ended_session);

      if (action == peer_failure_action::invalidate) {
        peers_.erase(id);
      }

      auto error = make_error_code(reason);
      if (was_ready_for_communication) {
        session->end_notification_scheduled = true;
        enqueue_notification([this, context, error] {
          notify<&handlers::session_ended>(context,
                                           error);
        });
      } else if (is_active()) {
        if constexpr (is_listener()) {
          enqueue_notification([this, context, error] {
            notify<&handlers::peer_setup_failed>(context,
                                                 error);
          });
        } else {
          enqueue_notification([this, error] {
            notify<&handlers::connection_retry_scheduled>(error);
          });
        }
      }

      if constexpr (!is_listener()) {
        if (action == peer_failure_action::invalidate && is_active()) {
          reconnect_at_ = std::chrono::steady_clock::now() + reconnect_interval();
        }
      }
    }
  }

  void tick() noexcept {
    run_guarded([&] {
      auto now = std::chrono::steady_clock::now();
      auto actions = peers_.collect_tick_actions(now);
      if (!is_listener()) {
        for (auto id : actions.handshake_retry_target_peer_ids) {
          begin_handshake(id);
        }
      }

      for (auto id : actions.expired_peer_ids) {
        invalidate(id,
                   errc::request_timeout);
      }

      if (is_active() &&
          !is_listener() &&
          peers_.empty() &&
          now >= reconnect_at_) {
        start();
      }
    });

    // tick can stop during its work. Do not reserve another timer in that case.
    if (!is_active()) {
      return;
    }

    auto alive = alive_;
    dispatch_after(
        dispatch_time(DISPATCH_TIME_NOW,
                      std::chrono::duration_cast<std::chrono::nanoseconds>(
                          options_.common_parameters.tick_interval)
                          .count()),
        queue_,
        ^{
          if (!*alive) {
            return;
          }

          tick();
        });
  }

  const Options options_;

  dispatch_queue_t queue_{nullptr};
  pqrs::not_null_shared_ptr_t<bool> alive_{std::make_shared<bool>(true)}; // only accessed on queue_
  pqrs::not_null_shared_ptr_t<std::atomic<lifecycle_state>> lifecycle_{
      std::make_shared<std::atomic<lifecycle_state>>(lifecycle_state::active)};
  bool started_{false};
  const pqrs::not_null_shared_ptr_t<notification_signal> notifications_ = std::make_shared<notification_signal>();
  [[no_unique_address]] transport_role_storage<Options> role_storage_;
  peers peers_;
  std::mutex submission_mutex_;
  bool stop_requested_{false}; // protected by submission_mutex_
  send_submission_queue send_submissions_{options_.common_parameters.max_pending_send_count,
                                          options_.common_parameters.max_pending_send_bytes};
  const pqrs::not_null_shared_ptr_t<std::atomic_size_t> pending_receive_count_{std::make_shared<std::atomic_size_t>(0)};
  uint64_t next_request_id_{0};
  std::chrono::steady_clock::time_point reconnect_at_{};
};
} // namespace pqrs::osx::xpc::impl
