#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "dictionary.hpp"
#include "peer.hpp"
#include "types.hpp"
#include <memory>
#include <mutex>
#include <pqrs/gsl.hpp>
#include <utility>

namespace pqrs::osx::xpc {

namespace impl {
template <typename Options>
class transport;
}

// Copies share a single-use native XPC reply. Only the owning transport may send it.
class reply_token final {
  template <typename Options>
  friend class impl::transport;

  struct state {
    state(dictionary reply, peer_id peer, std::weak_ptr<pqrs::osx::xpc::peer::session_identity> session)
        : reply_dictionary(std::move(reply)), peer(peer), session(std::move(session)) {}

    // Created from the incoming request, preserving its native XPC reply context.
    // Only the owning transport queue may access this dictionary.
    pqrs::osx::xpc::dictionary reply_dictionary;

    const peer_id peer;

    // Identifies one peer session in one transport. The peer replaces its
    // identity on interruption, so pointer comparison rejects both stale tokens
    // and tokens issued by another transport. This weak reference does not keep
    // an ended session alive.
    const std::weak_ptr<pqrs::osx::xpc::peer::session_identity> session;

    // Token copies may be submitted from different threads. Serialize the
    // admission decision so a duplicate cannot reserve capacity or report
    // congestion while the first reply is queued.
    std::mutex submission_mutex;
    bool submitted{false};
  };

  reply_token(dictionary reply, peer_id peer, std::weak_ptr<pqrs::osx::xpc::peer::session_identity> session)
      : state_(std::make_shared<state>(std::move(reply), peer, std::move(session))) {}

  pqrs::not_null_shared_ptr_t<state> state_;
};

} // namespace pqrs::osx::xpc
