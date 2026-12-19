#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "impl/transport.hpp"

namespace pqrs::osx::xpc {

// Handlers and completions run on the supplied dispatcher.
// A listener starts at most once. listener_started reports local activation.
// On listener_recovery_required, defer destruction until signal delivery has
// returned, then follow listener_recovery_request::recommended_action if
// continued service is required.
// Unexpected exceptions also stop processing and require owner recovery.
class listener final : private impl::transport<listener_options> {
public:
  // Report invalid options without throwing. Standard C++ allocation failures may still throw.
  [[nodiscard]] static std::expected<std::unique_ptr<listener>, make_error> make(
      std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
      const listener_options& options = {}) {
    if (!options.validate()) {
      return std::unexpected(make_error::invalid_options);
    }
    return std::unique_ptr<listener>(new listener(std::move(dispatcher), options));
  }

private:
  listener(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
           const listener_options& options)
      : impl::transport<listener_options>(dispatcher, options) {}

public:
  ~listener() override = default;

  using impl::transport<listener_options>::async_cancel_peer;
  using impl::transport<listener_options>::async_reply;
  using impl::transport<listener_options>::async_request;
  using impl::transport<listener_options>::async_request_parameters;
  using impl::transport<listener_options>::async_request_with_context;
  using impl::transport<listener_options>::async_request_with_context_parameters;
  using impl::transport<listener_options>::async_send;
  using impl::transport<listener_options>::async_start;
  using impl::transport<listener_options>::async_stop;
  using impl::transport<listener_options>::connect;
  using impl::transport<listener_options>::copy_endpoint;
  using impl::transport<listener_options>::dispatcher_thread;
  using impl::transport<listener_options>::enqueue_to_dispatcher;
  using impl::transport<listener_options>::handlers;
};

} // namespace pqrs::osx::xpc
