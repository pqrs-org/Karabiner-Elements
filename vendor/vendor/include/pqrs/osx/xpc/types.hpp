#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <pqrs/gsl.hpp>
#include <system_error>
#include <vector>

namespace pqrs::osx::xpc {

enum class make_error {
  invalid_options,
};

// Describes local submission. Accepted requests report their eventual result
// through the completion on the dispatcher.
enum class submission_result {
  accepted,
  // A send or request has no ready peer, or pending submissions leave too
  // little room in the queue. Use the peer ID and session from session_started for
  // a new submission.
  retryable,

  // Examples include a payload above max_message_size, a payload too large
  // for an empty submission queue, or a transport stopped by a terminal error.
  // Replies also fail permanently if the token was already submitted or the
  // original session is unavailable or being closed due to congestion.
  permanent_failure,

  // The peer is ready for a different session. This rejection leaves that
  // session active. Use the latest session_started context for a new submission.
  session_mismatch,
};

using peer_id = uint64_t;
using session_id = uint64_t;

// Set only when this failure belongs to an ended peer session. It matches
// the ID in session_ended, regardless of delivery order.
// Submission rejection is returned directly and has no completion context.
struct request_completion_context final {
  std::optional<session_id> ended_session;
};

namespace impl {
inline session_id make_session_id() noexcept {
  static std::atomic<session_id> next{0};
  return ++next;
}
} // namespace impl

using request_result = std::expected<pqrs::not_null_shared_ptr_t<const std::vector<uint8_t>>, std::error_code>;
using completion_with_context = std::function<void(request_result, request_completion_context)>;
using completion = std::function<void(request_result)>;

} // namespace pqrs::osx::xpc
