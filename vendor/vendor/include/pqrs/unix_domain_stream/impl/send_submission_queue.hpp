#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../types.hpp"
#include "asio_helper.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <pqrs/gsl.hpp>
#include <utility>
#include <vector>

namespace pqrs::unix_domain_stream::impl {

// Bounds payloads retained before the I/O thread can hand them to a peer.
class send_submission_queue final {
  struct usage final {
    std::mutex mutex;
    size_t count{0};
    size_t bytes{0};
  };

  class reservation final {
  public:
    reservation(const not_null_shared_ptr_t<usage>& state, size_t bytes)
        : state_(state.get()), bytes_(bytes) {}

    reservation(reservation&&) noexcept = default;

    ~reservation() {
      if (state_) {
        std::lock_guard lock(state_->mutex);
        --state_->count;
        state_->bytes -= bytes_;
      }
    }

  private:
    std::shared_ptr<usage> state_;
    size_t bytes_;
  };

public:
  send_submission_queue(size_t max_count, size_t max_bytes)
      : max_count_(max_count), max_bytes_(max_bytes) {}

  [[nodiscard]] bool fits(size_t bytes) const noexcept {
    return bytes <= max_bytes_;
  }

  // Callers must check fits before posting. Build the handler only after
  // admission so rejection leaves the callback with the caller.
  template <typename MakeFunction, typename IsPeerCongested, typename OnCongestion>
  submission_result post(asio::io_context& io_context, const std::vector<uint8_t>& data,
                         MakeFunction make_function, IsPeerCongested is_peer_congested, OnCongestion on_congestion) {
    {
      std::lock_guard lock(usage_->mutex);
      if (is_peer_congested()) {
        return submission_result::retryable;
      }
      if (usage_->count >= max_count_ || data.size() > max_bytes_ - usage_->bytes) {
        // Mark the affected peer before another submission can reserve space.
        // on_congestion posts the close without waiting for the socket executor.
        on_congestion();
        return submission_result::retryable;
      }
      ++usage_->count;
      usage_->bytes += data.size();
    }

    // If copying the payload or posting throws, the reservation is released.
    reservation reserved(usage_, data.size());
    auto payload = data;
    asio::post(io_context,
               [reserved = std::move(reserved), data = std::move(payload), function = make_function()] mutable {
                 function(data);
               });
    return submission_result::accepted;
  }

private:
  const size_t max_count_;
  const size_t max_bytes_;
  const not_null_shared_ptr_t<usage> usage_ = std::make_shared<usage>();
};

} // namespace pqrs::unix_domain_stream::impl
