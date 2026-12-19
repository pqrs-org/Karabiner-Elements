#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace pqrs::unix_domain_stream {

class client;
class server;

namespace impl {
class state_test_access;

// Only the checked public factories can create this token in normal code.
class validated_arguments final {
  friend class ::pqrs::unix_domain_stream::client;
  friend class ::pqrs::unix_domain_stream::server;
  friend class state_test_access;

public:
  validated_arguments(const validated_arguments&) = default;

private:
  validated_arguments() = default;
};
} // namespace impl

enum class make_error {
  invalid_options,
  empty_peer_verifier,
};

// An accepted operation entered the local submission queue. Requests report
// subsequent send or response failures through their completion handler.
enum class submission_result {
  accepted,
  // A client send or request has no active connection, or pending
  // submissions have filled the queue or triggered a pending disconnect.
  // Retry after reconnecting, using the new peer ID on a server.
  retryable,

  // Examples include a payload above the message or frame limit, a payload
  // too large for an empty submission queue, an unavailable server-side peer
  // ID, or a reply whose original connection is unavailable or congested.
  permanent_failure,
};

using peer_id = uint64_t;
using request_id = uint64_t;
using session_id = uint64_t;

struct session_context final {
  // Match session_started and session_ended on the same endpoint.
  session_id session;
  // On the server, use this ID to send to or close the peer.
  // On the client, this field is empty.
  std::optional<peer_id> peer;
};

struct request_completion_context final {
  // The ID of the session ending with this failure, if applicable.
  // Correlate it with session_ended for a session reported by session_started.
  // Submission rejection is returned directly and has no completion context.
  std::optional<session_id> ended_session;
};

using async_request_callback_with_context = std::function<void(const std::error_code&,
                                                               std::shared_ptr<std::vector<uint8_t>>,
                                                               request_completion_context)>;
using async_request_callback = std::function<void(const std::error_code&,
                                                  std::shared_ptr<std::vector<uint8_t>>)>;

namespace impl {
inline session_id make_session_id() noexcept {
  static std::atomic<session_id> next{0};
  return ++next;
}

inline async_request_callback_with_context with_context(async_request_callback callback) {
  if (!callback) {
    return {};
  }
  return [callback = std::move(callback)](const auto& error, auto data, request_completion_context) {
    callback(error, std::move(data));
  };
}
} // namespace impl

} // namespace pqrs::unix_domain_stream
