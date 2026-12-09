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
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot.hpp>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <xpc/xpc.h>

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
  std::function<void(const peer_context&)> peer_ready{};
  std::function<void(const peer_context&)> peer_interrupted{};
  std::function<void(const peer_context&, const std::error_code&)> peer_invalidated{};
  std::function<void(const peer_context&, std::shared_ptr<const std::vector<uint8_t>>)> message_received{};
  std::function<void(const request_context&, std::shared_ptr<const std::vector<uint8_t>>)> request_received{};

  [[nodiscard]] bool empty() const noexcept {
    return !listener_started &&
           !listener_recovery_required &&
           !peer_ready &&
           !peer_interrupted &&
           !peer_invalidated &&
           !message_received &&
           !request_received;
  }
};

template <>
struct transport_handlers<client_options> final {
  std::function<void(const client_recovery_request&)> client_recovery_required{};
  std::function<void(const std::error_code&)> connection_retry_scheduled{};
  std::function<void(const peer_context&)> peer_ready{};
  std::function<void(const peer_context&)> peer_interrupted{};
  std::function<void(const peer_context&, const std::error_code&)> peer_invalidated{};
  std::function<void(const peer_context&, std::shared_ptr<const std::vector<uint8_t>>)> message_received{};
  std::function<void(const request_context&, std::shared_ptr<const std::vector<uint8_t>>)> request_received{};

  [[nodiscard]] bool empty() const noexcept {
    return !client_recovery_required &&
           !connection_retry_scheduled &&
           !peer_ready &&
           !peer_interrupted &&
           !peer_invalidated &&
           !message_received &&
           !request_received;
  }
};

template <typename Options>
class transport : public pqrs::dispatcher::extra::dispatcher_client {
  friend class transport_test_access;

  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard constructor_guard_{*this};

public:
  using handlers = transport_handlers<Options>;

  // All handlers and completions run on the supplied dispatcher. Empty handlers
  // are skipped. Keep the connection alive while its handlers are needed.
  // Reset it and destroy or recreate the transport outside signal delivery.
  // If a handler throws, the remaining subscribers receive that notification
  // before the first exception is reported to the recovery path.
  // Terminal failures stop processing, abandon pending operations, and report
  // the recommended recovery action.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    // Copying a callable can destroy this transport.
    auto weak = pqrs::make_weak(notifications_);
    return subscribe(weak, handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    return subscribe(pqrs::make_weak(notifications_), std::move(callbacks));
  }

  transport(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
            const Options& options)
      : dispatcher_client(dispatcher),
        options_(options) {
    static_assert(std::is_same_v<Options,
                                 listener_options> ||
                  std::is_same_v<Options,
                                 client_options>);

    constructor_guard_.initialize([&] {
      if (!options_.validate()) {
        throw std::invalid_argument("invalid XPC transport limits");
      }

      queue_ = dispatch_queue_create("org.pqrs.xpc.transport",
                                     DISPATCH_QUEUE_SERIAL);
    });
  }

  transport(const transport&) = delete;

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
          if (started_) {
            return;
          }

          started_ = true;

          run_guarded([&] {
            start();
          });

          tick();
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

  // Constructing arguments or copying them for submission can still throw on
  // the calling thread. Exceptions during queued work are reported asynchronously.
  // Send operations retain the payload until queued work completes.
  // Callers must not mutate it through another shared reference.
  // Returns true when the local queue accepts the submission. Delivery to
  // the peer is asynchronous.
  [[nodiscard]] bool async_send(peer_id id,
                                pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data) {
    auto admission = send_submissions_.reserve(data->size());
    if (!admission.reserved) {
      if (admission.congested) {
        async_invalidate_congested_peer(id);
      }
      return false;
    }

    dispatch_async(
        queue_,
        ^{
          static_cast<void>(admission.reserved);
          run_guarded([&] {
            if (auto peer = peers_.find(id);
                peer &&
                peer->ready_for_communication()) {
              if (options_.common_parameters.max_message_size &&
                  data->size() > *options_.common_parameters.max_message_size) {
                invalidate(id,
                           errc::message_too_large);
                return;
              }

              auto message = make_message(data);
              if (!peer->get_connection().send_message(message)) {
                invalidate(id,
                           errc::connection_invalid);
              }
            }
          });
        });
    return true;
  }

  struct async_request_parameters final {
    peer_id id;
    pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data;
    pqrs::osx::xpc::completion completion;
  };

  // Reports submission rejection as errc::send_queue_full through the
  // completion on the dispatcher. A separate per-peer limit of 128 requests
  // awaiting replies reports errc::too_many_requests through that completion.
  void async_request(async_request_parameters parameters) {
    auto admission = send_submissions_.reserve(parameters.data->size());
    if (!admission.reserved) {
      if (admission.congested) {
        async_invalidate_congested_peer(parameters.id);
      }
      complete(std::move(parameters.completion),
               std::unexpected(make_error_code(errc::send_queue_full)));
      return;
    }

    dispatch_async(
        queue_,
        ^{
          static_cast<void>(admission.reserved);
          run_guarded([&] {
            auto peer = peers_.find(parameters.id);
            if (!peer ||
                !peer->ready_for_communication()) {
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::not_ready)));

            } else if (options_.common_parameters.max_message_size &&
                       parameters.data->size() > *options_.common_parameters.max_message_size) {
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::message_too_large)));

            } else if (peer->get_pending_request_count() >= 128) {
              complete(parameters.completion,
                       std::unexpected(make_error_code(errc::too_many_requests)));

            } else {
              send_request({
                  .id = parameters.id,
                  .message = make_message(parameters.data),
                  .completion = parameters.completion,
                  .handshake = false,
              });
            }
          });
        });
  }

  // Returns true when the local queue accepts a reply for this session.
  // A reply rejected by the queue does not consume the token, so the caller
  // can try a smaller reply if the session remains active.
  bool async_reply(reply_token token,
                   pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>> data) {
    auto& state = *token.state_;
    std::lock_guard lock(state.submission_mutex);
    if (state.submitted || !send_submissions_.matches_ready_session(state.peer, state.session)) {
      return false;
    }

    auto admission = send_submissions_.reserve(data->size());
    if (!admission.reserved) {
      if (admission.congested) {
        async_invalidate_congested_peer(state.peer, &state.session);
      }
      return false;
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
              if (options_.common_parameters.max_message_size &&
                  data->size() > *options_.common_parameters.max_message_size) {
                invalidate(state.peer,
                           errc::message_too_large);
                return;
              }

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
    return true;
  }

  void async_cancel_peer(peer_id id) {
    dispatch_async(
        queue_,
        ^{
          run_guarded([&] {
            invalidate(id,
                       errc::cancelled);
          });
        });
  }

private:
  void async_invalidate_congested_peer(peer_id id,
                                       const std::weak_ptr<peer::session_identity>* reply_session = nullptr) {
    auto session = send_submissions_.schedule_invalidation(id, reply_session);
    if (session.expired()) {
      return;
    }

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
    if (failed_->load()) {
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
      if (stopped_) {
        return;
      }

      stopped_ = true;
      failed_->store(true);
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
    if (stopped_) {
      return;
    }

    stopped_ = true;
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
    if (stopped_) {
      return;
    }

    stopped_ = true;

    // Invalidation is performed after stopped_ is set so a terminal peer
    // failure cannot schedule an automatic connection retry.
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
  void enqueue_notification(Function&& function) {
    enqueue_to_dispatcher([this, failed = failed_, function = std::forward<Function>(function)] {
      if (failed->load()) {
        return;
      }

      try {
        function();
      } catch (...) {
        // Stop subsequent notifications immediately, before queue_ handles it.
        failed->store(true);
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

              if (stopped_ ||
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
      notify<&handlers::peer_ready>(context);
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

    if (reply) {
      auto token = reply_token(std::move(*reply), id, target_peer.get_session());

      auto context = request_context{
          .peer = target_peer.make_context(id),
          .reply = token,
      };

      enqueue_notification([this, context, data] {
        notify<&handlers::request_received>(context,
                                            data);
      });

    } else {
      auto context = target_peer.make_context(id);
      enqueue_notification([this, context, data] {
        notify<&handlers::message_received>(context,
                                            data);
      });
    }
  }

  struct send_request_parameters final {
    peer_id id;
    // Borrowed only for the duration of send_request; never captured by queued work.
    const dictionary& message;
    pqrs::osx::xpc::completion completion;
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
            .deadline = std::chrono::steady_clock::now() + options_.common_parameters.request_timeout,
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
    } else {
      complete(request_state->completion,
               pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>>(data->data));
    }
  }

  void handle_reply_failure(peer_id id,
                            const peer::pending_request& request_state,
                            errc error,
                            xpc_object_t event) {
    // A reply error describes this request, not necessarily the connection.
    // A handshake interruption transitions the peer immediately so the client
    // can retry it; other connection interruptions are handled by the connection
    // event handler.
    complete(request_state.completion,
             std::unexpected(make_error_code(error)));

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

    if (request_state.handshake ||
        xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
      invalidate(id,
                 error);
    }
  }

  void complete(completion callback,
                std::expected<pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>>, std::error_code> result) {
    if (callback) {
      enqueue_notification([callback, result] {
        callback(result);
      });
    }
  }

  void fail_all_pending_requests(peer& peer,
                                 errc error) {
    for (const auto& [id, request] : peer.take_pending_requests()) {
      complete(request.completion,
               std::unexpected(make_error_code(error)));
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

      if (action == peer_failure_action::interrupt &&
          !found_peer->mark_connection_interrupted(std::chrono::steady_clock::now() + reconnect_interval())) {
        return;
      }

      send_submissions_.remove(id);
      fail_all_pending_requests(*found_peer,
                                reason);

      if (action == peer_failure_action::invalidate) {
        peers_.erase(id);
      }

      auto error = make_error_code(reason);
      if constexpr (!is_listener()) {
        if (!stopped_ &&
            !was_ready_for_communication) {
          enqueue_notification([this, error] {
            notify<&handlers::connection_retry_scheduled>(error);
          });
        }
      }

      if (action == peer_failure_action::interrupt) {
        enqueue_notification([this, context] {
          notify<&handlers::peer_interrupted>(context);
        });

      } else {
        enqueue_notification([this, context, error] {
          notify<&handlers::peer_invalidated>(context,
                                              error);
        });

        if (!is_listener() &&
            !stopped_) {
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

      if (!stopped_ &&
          !is_listener() &&
          peers_.empty() &&
          now >= reconnect_at_) {
        start();
      }
    });

    // tick can stop during its work. Do not reserve another timer in that case.
    if (stopped_ ||
        failed_->load()) {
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
  pqrs::not_null_shared_ptr_t<std::atomic<bool>> failed_{std::make_shared<std::atomic<bool>>(false)};
  bool stopped_{false}; // only accessed on queue_; set after a terminal failure
  bool started_{false};
  const pqrs::not_null_shared_ptr_t<notification_signal> notifications_ = std::make_shared<notification_signal>();
  [[no_unique_address]] transport_role_storage<Options> role_storage_;
  peers peers_;
  send_submission_queue send_submissions_{options_.common_parameters.max_pending_send_count,
                                          options_.common_parameters.max_pending_send_bytes};
  uint64_t next_request_id_{0};
  std::chrono::steady_clock::time_point reconnect_at_{};
};
} // namespace pqrs::osx::xpc::impl
