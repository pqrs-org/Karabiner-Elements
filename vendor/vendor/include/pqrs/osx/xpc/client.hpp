#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "impl/transport.hpp"

namespace pqrs::osx::xpc {

// Handlers and completions run on the supplied dispatcher.
// connection_retry_scheduled reports failures that this client retries
// automatically.
// On client_recovery_required, defer destruction until signal delivery has
// returned, then follow client_recovery_request::recommended_action.
class client final : private impl::transport<client_options> {
public:
  // Report invalid options without throwing. Standard C++ allocation failures may still throw.
  [[nodiscard]] static std::expected<std::unique_ptr<client>, make_error> make(
      std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
      const client_options& options = {}) {
    if (!options.validate()) {
      return std::unexpected(make_error::invalid_options);
    }
    return std::unique_ptr<client>(new client(std::move(dispatcher), options));
  }

private:
  client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
         const client_options& options)
      : impl::transport<client_options>(dispatcher, options) {}

public:
  ~client() override = default;

  using impl::transport<client_options>::async_cancel_peer;
  using impl::transport<client_options>::async_reply;
  using impl::transport<client_options>::async_request;
  using impl::transport<client_options>::async_request_parameters;
  using impl::transport<client_options>::async_request_with_context;
  using impl::transport<client_options>::async_request_with_context_parameters;
  using impl::transport<client_options>::async_send;
  using impl::transport<client_options>::async_start;
  using impl::transport<client_options>::async_stop;
  using impl::transport<client_options>::connect;
  using impl::transport<client_options>::dispatcher_thread;
  using impl::transport<client_options>::enqueue_to_dispatcher;
  using impl::transport<client_options>::handlers;
};

} // namespace pqrs::osx::xpc
