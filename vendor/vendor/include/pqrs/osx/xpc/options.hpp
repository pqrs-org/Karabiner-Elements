#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "object.hpp"
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

namespace pqrs::osx::xpc {

struct common_options {
  struct parameters final {
    // Code signing requirement that remote peers must satisfy, in either role.
    // nullopt skips this check and permits unsigned peers for development.
    // An invalid requirement prevents the connection from being used.
    std::optional<std::string> signing_requirement;

    // Maximum payload size in bytes for outgoing and incoming messages/replies.
    // Does not include XPC protocol metadata. Zero permits only empty payloads.
    size_t max_message_size{32 * 1024};

    // Request deadline measured from submission, including the initial handshake.
    // Expiration invalidates the peer and fails its pending requests.
    // Must be positive and no greater than one hour.
    // Expiration is checked before sending, on reply, and on the periodic transport tick.
    std::chrono::milliseconds request_timeout{15000};

    // Interval for checking request deadlines and scheduling connection retries.
    // Shorter intervals improve responsiveness but increase timer wakeups.
    // Must be positive and no greater than one hour.
    std::chrono::milliseconds tick_interval{1000};

    // Per transport, bound the application payloads waiting for the XPC queue.
    // The count must be positive. A zero byte limit permits only empty payloads.
    // A submission too large to fit in an empty queue is rejected without
    // invalidating its peer. Congestion caused by pending submissions rejects
    // the new submission and invalidates the affected ready peer with
    // errc::send_queue_full. Clients reconnect at their configured interval.
    size_t max_pending_send_count{4096};
    size_t max_pending_send_bytes{64 * 1024 * 1024};

    // Per peer, bound messages, requests, and successful replies awaiting or
    // undergoing dispatcher delivery. Saturation invalidates the peer with
    // errc::receive_queue_full. Must be positive.
    size_t max_pending_receive_count{1024};

    // Per client or listener, bound the same deliveries across all peers,
    // including deliveries queued before a disconnect. Saturation closes only
    // the peer whose delivery exceeds the limit with errc::receive_queue_full.
    // Must be positive.
    size_t max_total_pending_receive_count{4096};

    // Per peer, bound outgoing application requests awaiting a reply.
    // Overflow invalidates the peer with errc::too_many_requests.
    // Must be positive. The internal handshake uses a separate slot.
    size_t max_pending_request_count{128};

    [[nodiscard]] bool validate() const noexcept {
      return request_timeout.count() > 0 &&
             request_timeout <= std::chrono::hours{1} &&
             tick_interval.count() > 0 &&
             tick_interval <= std::chrono::hours{1} &&
             max_pending_send_count > 0 &&
             max_pending_receive_count > 0 &&
             max_total_pending_receive_count > 0 &&
             max_pending_request_count > 0;
    }
  };

  common_options() = default;

  explicit common_options(const parameters& parameters)
      : common_parameters(parameters) {}

  parameters common_parameters;
};

struct listener_options final : public common_options {
  struct parameters final {
    // launchd Mach service name to listen on; empty creates an anonymous listener.
    std::string service_name;

    // Maximum number of accepted peer connections retained by this listener.
    // Must be positive. Connections beyond this limit are cancelled before
    // they enter the application protocol handshake.
    // The listener does not time out accepted peers while waiting for the hello
    // message, so unsigned silent connections could occupy every slot. Production
    // listeners should set signing_requirement to restrict slots to trusted peers;
    // without that trust boundary, max_peer_count only bounds resource usage.
    size_t max_peer_count{128};
  };

  struct configuration final {
    common_options::parameters common_parameters;
    parameters listener_parameters;
  };

  listener_options() = default;

  explicit listener_options(const common_options::parameters& common_parameters)
      : common_options(common_parameters) {}

  explicit listener_options(const configuration& configuration)
      : common_options(configuration.common_parameters),
        listener_parameters(configuration.listener_parameters) {}

  [[nodiscard]] bool validate() const noexcept {
    return common_parameters.validate() &&
           listener_parameters.max_peer_count > 0;
  }

  parameters listener_parameters;
};

struct client_options final : public common_options {
  struct parameters final {
    // launchd Mach service name to connect to when endpoint is empty.
    std::string service_name;

    // Look up a named service in the privileged bootstrap domain.
    // Ignored when connecting through endpoint.
    bool privileged{false};

    // Delay before reconnecting or retrying an interrupted handshake.
    // Must be positive and no greater than one hour.
    // Retries run on the periodic transport tick.
    std::chrono::milliseconds reconnect_interval{1000};

    // Retained XPC endpoint for connecting directly to an anonymous listener.
    // Takes precedence over service_name and privileged when set.
    // Must contain an XPC endpoint; leave empty for named-service lookup.
    object endpoint{};

    [[nodiscard]] bool validate() const noexcept {
      return reconnect_interval.count() > 0 &&
             reconnect_interval <= std::chrono::hours{1} &&
             (!endpoint ||
              xpc_get_type(endpoint.get()) == XPC_TYPE_ENDPOINT);
    }
  };

  struct configuration final {
    common_options::parameters common_parameters;
    parameters client_parameters;
  };

  client_options() = default;

  explicit client_options(const common_options::parameters& common_parameters)
      : common_options(common_parameters) {}

  explicit client_options(const configuration& configuration)
      : common_options(configuration.common_parameters),
        client_parameters(configuration.client_parameters) {}

  [[nodiscard]] bool validate() const noexcept {
    return common_parameters.validate() &&
           client_parameters.validate();
  }

  parameters client_parameters;
};

} // namespace pqrs::osx::xpc
