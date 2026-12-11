#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../types.hpp"
#include "asio_helper.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pqrs::unix_domain_stream::impl {

class request_manager final {
public:
  request_manager(const request_manager&) = delete;

  request_manager(asio::io_context& io_ctx,
                  dispatcher::extra::dispatcher_client& dispatcher_client,
                  size_t max_pending_count)
      : io_ctx_(io_ctx),
        dispatcher_client_(dispatcher_client),
        max_pending_count_(max_pending_count) {
  }

  // Return the request ID to send, or complete with no_buffer_space at capacity.
  std::optional<request_id> add(std::optional<peer_id> peer_id_value,
                                asio::steady_timer::time_point deadline,
                                async_request_callback request_callback,
                                std::function<void(request_id)> timeout_callback = nullptr) {
    return add_with_context(peer_id_value, deadline, with_context(std::move(request_callback)),
                            std::move(timeout_callback), std::nullopt);
  }

  std::optional<request_id> add_with_context(std::optional<peer_id> peer_id_value,
                                             asio::steady_timer::time_point deadline,
                                             async_request_callback_with_context request_callback,
                                             std::function<void(request_id)> timeout_callback,
                                             std::optional<session_id> session) {
    auto existing = pending_requests_.find(peer_id_value);
    if (existing != pending_requests_.end() && existing->second.size() >= max_pending_count_) {
      deliver(std::move(request_callback), asio::error::no_buffer_space, nullptr, {.ended_session = session});
      return std::nullopt;
    }

    auto id = ++next_request_id_;
    not_null_shared_ptr_t<asio::steady_timer> timer(std::make_shared<asio::steady_timer>(io_ctx_));
    timer->expires_at(deadline);
    timer->async_wait([this, peer_id_value, id](const auto& error_code) {
      // A successful timer completion may already be queued before cancellation.
      if (!error_code) {
        expire_request(peer_id_value, id);
      }
    });

    pending_requests_[peer_id_value].emplace(id, pending_request{
                                                     .callback = std::move(request_callback),
                                                     .timer = timer,
                                                     .timeout_callback = std::move(timeout_callback),
                                                     .session = session,
                                                 });
    return id;
  }

  void complete(request_id id,
                const asio::error_code& error_code,
                std::shared_ptr<std::vector<uint8_t>> data) {
    complete_for_peer(std::nullopt, id, error_code, std::move(data));
  }

  void complete(peer_id peer_id_value,
                request_id id,
                const asio::error_code& error_code,
                std::shared_ptr<std::vector<uint8_t>> data) {
    complete_for_peer(peer_id_value, id, error_code, std::move(data));
  }

  template <typename Reserve>
  void complete_response(std::optional<peer_id> peer_id_value,
                         request_id id,
                         std::span<const uint8_t> data,
                         Reserve reserve) {
    auto peer = pending_requests_.find(peer_id_value);
    if (peer == pending_requests_.end()) {
      return;
    }
    auto request = peer->second.find(id);
    if (request == peer->second.end()) {
      return;
    }

    // The response handler can run before a timer that is already due.
    if (asio_helper::time_point::now() >= request->second.timer->expiry()) {
      expire_request(peer_id_value, id);
      return;
    }

    // A failed reservation closes the peer and completes its pending requests.
    // The borrowed response bytes are only usable after a successful reservation.
    if (auto reservation = reserve()) {
      complete_for_peer(peer_id_value, id, {},
                        std::make_shared<std::vector<uint8_t>>(data.begin(), data.end()),
                        std::move(reservation));
    }
  }

  void complete_peer(peer_id id, const asio::error_code& error_code) {
    if (auto peer = pending_requests_.extract(id); !peer.empty()) {
      complete_requests(peer.mapped(), error_code);
    }
  }

  void complete_all(const asio::error_code& error_code) {
    auto pending_requests = std::exchange(pending_requests_, {});
    for (auto& [_, requests] : pending_requests) {
      complete_requests(requests, error_code);
    }
  }

private:
  struct pending_request final {
    async_request_callback_with_context callback;
    not_null_shared_ptr_t<asio::steady_timer> timer;
    std::function<void(request_id)> timeout_callback;
    std::optional<session_id> session;
  };
  using peer_requests = std::unordered_map<request_id, pending_request>;

  peer_requests::node_type take_request(std::optional<peer_id> peer_id_value, request_id id) {
    auto peer = pending_requests_.find(peer_id_value);
    if (peer == pending_requests_.end()) {
      return {};
    }

    auto node = peer->second.extract(id);
    if (peer->second.empty()) {
      pending_requests_.erase(peer);
    }
    return node;
  }

  void complete_for_peer(std::optional<peer_id> peer_id_value,
                         request_id id,
                         const asio::error_code& error_code,
                         std::shared_ptr<std::vector<uint8_t>> data,
                         std::shared_ptr<const void> reservation = {}) {
    if (auto node = take_request(peer_id_value, id); !node.empty()) {
      complete_request(std::move(node.mapped()), error_code, std::move(data), std::move(reservation));
    }
  }

  void expire_request(std::optional<peer_id> peer_id_value, request_id id) {
    auto node = take_request(peer_id_value, id);
    if (node.empty()) {
      return;
    }

    auto& request = node.mapped();
    auto timeout_callback = std::move(request.timeout_callback);
    const request_completion_context context{
        .ended_session = timeout_callback ? request.session : std::nullopt,
    };
    complete_request(std::move(request), asio::error::timed_out, nullptr, {}, context);
    if (timeout_callback) {
      timeout_callback(id);
    }
  }

  void complete_requests(peer_requests& requests, const asio::error_code& error_code) {
    for (auto& [_, request] : requests) {
      const request_completion_context context{.ended_session = request.session};
      complete_request(std::move(request), error_code, nullptr, {}, context);
    }
  }

  void complete_request(pending_request request,
                        const asio::error_code& error_code,
                        std::shared_ptr<std::vector<uint8_t>> data,
                        std::shared_ptr<const void> reservation = {},
                        request_completion_context context = {}) {
    request.timer->cancel();
    deliver(std::move(request.callback), error_code, std::move(data), context, std::move(reservation));
  }

  void deliver(async_request_callback_with_context callback,
               const asio::error_code& error_code,
               std::shared_ptr<std::vector<uint8_t>> data,
               request_completion_context context = {},
               std::shared_ptr<const void> reservation = {}) {
    dispatcher_client_.enqueue_to_dispatcher(
        [callback = std::move(callback), error_code, data = std::move(data), context, reservation = std::move(reservation)] {
          static_cast<void>(reservation);
          callback(error_code, data, context);
        });
  }

  asio::io_context& io_ctx_;
  dispatcher::extra::dispatcher_client& dispatcher_client_;
  const size_t max_pending_count_;
  request_id next_request_id_{0};
  // Nullopt is the client's bucket. Server requests are grouped by peer ID.
  std::unordered_map<std::optional<peer_id>, peer_requests> pending_requests_;
};

} // namespace pqrs::unix_domain_stream::impl
