#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../peer.hpp"
#include "../types.hpp"
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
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
    submission_result result{submission_result::permanent_failure};
    std::shared_ptr<reservation> reserved;
    std::shared_ptr<peer::session_identity> session;
  };

  send_submission_queue(size_t max_count, size_t max_bytes)
      : max_count_(max_count), max_bytes_(max_bytes) {}

  [[nodiscard]] admission reserve(peer_id id, size_t size,
                                  std::optional<session_id> expected_session,
                                  const std::weak_ptr<peer::session_identity>* reply_session) {
    if (size > max_bytes_) {
      return {};
    }

    std::lock_guard lock(usage_->mutex);
    auto it = usage_->ready_sessions.find(id);
    auto session = it == usage_->ready_sessions.end() ? nullptr : it->second.session.lock();
    if (!session) {
      return {.result = submission_result::retryable};
    }
    if (expected_session && session->id != *expected_session) {
      return {.result = submission_result::session_mismatch};
    }
    if (reply_session && reply_session->lock() != session) {
      return {};
    }
    if (it->second.invalidation_scheduled) {
      return {.result = submission_result::retryable};
    }
    if (usage_->count >= max_count_ || size > max_bytes_ - usage_->bytes) {
      // Only the first rejection schedules invalidation for this session.
      it->second.invalidation_scheduled = true;
      return {.result = submission_result::retryable, .session = std::move(session)};
    }

    auto reserved = std::make_shared<reservation>(usage_, size);
    ++usage_->count;
    usage_->bytes += size;
    return {.result = submission_result::accepted, .reserved = std::move(reserved), .session = std::move(session)};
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

private:
  const size_t max_count_;
  const size_t max_bytes_;
  const pqrs::not_null_shared_ptr_t<usage> usage_ = std::make_shared<usage>();
};

} // namespace pqrs::osx::xpc::impl
