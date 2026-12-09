#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../peer.hpp"
#include <cstddef>
#include <memory>
#include <mutex>
#include <pqrs/gsl.hpp>
#include <unordered_map>

namespace pqrs::osx::xpc::impl {

// Bounds application payloads waiting for the serial transport queue.
class send_submission_queue final {
  struct ready_session final {
    std::weak_ptr<peer::session_identity> session;
    bool invalidation_scheduled{false};
  };

  struct usage final {
    std::mutex mutex;
    size_t count{0};
    size_t bytes{0};
    std::unordered_map<peer_id, ready_session> ready_sessions;
  };

  struct reservation final {
    reservation(pqrs::not_null_shared_ptr_t<usage> state, size_t size)
        : state(std::move(state)), size(size) {}

    reservation(const reservation&) = delete;

    ~reservation() {
      std::lock_guard lock(state->mutex);
      --state->count;
      state->bytes -= size;
    }

    const pqrs::not_null_shared_ptr_t<usage> state;
    const size_t size;
  };

public:
  struct admission final {
    std::shared_ptr<reservation> reserved;
    bool congested{false};
  };

  send_submission_queue(size_t max_count, size_t max_bytes)
      : max_count_(max_count), max_bytes_(max_bytes) {}

  [[nodiscard]] admission reserve(size_t size) {
    if (max_count_ == 0 || size > max_bytes_) {
      return {};
    }

    std::lock_guard lock(usage_->mutex);
    if (usage_->count >= max_count_ || size > max_bytes_ - usage_->bytes) {
      return {.reserved = {}, .congested = true};
    }

    auto reserved = std::make_shared<reservation>(usage_, size);
    ++usage_->count;
    usage_->bytes += size;
    return {.reserved = std::move(reserved)};
  }

  void mark_ready(peer_id id, std::weak_ptr<peer::session_identity> session) {
    std::lock_guard lock(usage_->mutex);
    usage_->ready_sessions.insert_or_assign(id, ready_session{.session = std::move(session)});
  }

  void remove(peer_id id) {
    std::lock_guard lock(usage_->mutex);
    usage_->ready_sessions.erase(id);
  }

  void clear() {
    std::lock_guard lock(usage_->mutex);
    usage_->ready_sessions.clear();
  }

  [[nodiscard]] bool matches_ready_session(peer_id id, const std::weak_ptr<peer::session_identity>& expected) const {
    std::lock_guard lock(usage_->mutex);
    const auto it = usage_->ready_sessions.find(id);
    if (it == usage_->ready_sessions.end()) {
      return false;
    }

    const auto session = expected.lock();
    return session && it->second.session.lock() == session;
  }

  // Coalesce repeated failures and refuse to close another session for a stale reply.
  [[nodiscard]] std::weak_ptr<peer::session_identity> schedule_invalidation(
      peer_id id, const std::weak_ptr<peer::session_identity>* reply_session) {
    std::lock_guard lock(usage_->mutex);
    auto it = usage_->ready_sessions.find(id);
    if (it == usage_->ready_sessions.end() || it->second.invalidation_scheduled) {
      return {};
    }

    const auto session = it->second.session.lock();
    if (!session || (reply_session && reply_session->lock() != session)) {
      return {};
    }

    it->second.invalidation_scheduled = true;
    return session;
  }

private:
  const size_t max_count_;
  const size_t max_bytes_;
  const pqrs::not_null_shared_ptr_t<usage> usage_ = std::make_shared<usage>();
};

} // namespace pqrs::osx::xpc::impl
