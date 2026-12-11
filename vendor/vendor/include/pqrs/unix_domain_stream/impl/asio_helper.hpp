#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#ifdef ASIO_STANDALONE
#include <asio.hpp>
#else
#define ASIO_STANDALONE
#include <asio.hpp>
#undef ASIO_STANDALONE
#endif

#include <chrono>
#include <filesystem>

namespace pqrs::unix_domain_stream::impl::asio_helper {

// Convert endpoint construction errors into the same error-code path as I/O errors.
inline asio::local::stream_protocol::endpoint make_endpoint(const std::filesystem::path& path,
                                                            asio::error_code& error_code) {
  // This library manages filesystem sockets. An embedded NUL can make the
  // OS interpret a different pathname from the one supplied by the caller.
  const auto& pathname = path.native();
  if (pathname.empty() || pathname.find(std::filesystem::path::value_type{}) != pathname.npos) {
    error_code = asio::error::invalid_argument;
    return {};
  }

  try {
    auto endpoint = asio::local::stream_protocol::endpoint(pathname);
    error_code.clear();
    return endpoint;
  } catch (const asio::system_error& error) {
    error_code = error.code();
    return {};
  }
}

namespace time_point {

[[nodiscard]] inline asio::steady_timer::time_point now() noexcept {
  return asio::steady_timer::clock_type::now();
}

[[nodiscard]] inline asio::steady_timer::time_point after(std::chrono::milliseconds delay) noexcept {
  const auto current = now();
  if (delay <= std::chrono::milliseconds::zero()) {
    return current;
  }

  // Clamp both the conversion to clock ticks and the addition to current time.
  using clock_duration = asio::steady_timer::duration;
  constexpr auto max_delay = std::chrono::duration_cast<std::chrono::milliseconds>(clock_duration::max());
  constexpr auto latest = asio::steady_timer::time_point::max();
  if (delay > max_delay) {
    return latest;
  }

  const auto interval = std::chrono::duration_cast<clock_duration>(delay);
  return current > latest - interval ? latest : current + interval;
}

} // namespace time_point

inline void expires_after(asio::steady_timer& timer, std::chrono::milliseconds delay) {
  timer.expires_at(time_point::after(delay));
}

} // namespace pqrs::unix_domain_stream::impl::asio_helper
