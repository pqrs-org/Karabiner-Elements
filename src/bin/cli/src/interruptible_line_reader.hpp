#pragma once

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace krbn::cli::interruptible_line_reader {
enum class result {
  end_of_input,
  interrupted,
  error,
};

template <typename Handler>
result read_lines(int fd,
                  const std::atomic_int& termination_signal,
                  Handler&& handler) {
  std::string pending;

  while (termination_signal.load() == 0) {
    pollfd descriptor{fd, POLLIN, 0};
    // Check the signal flag even when stdin stays open without producing data.
    constexpr int poll_timeout_ms = 100;
    auto poll_result = poll(&descriptor, 1, poll_timeout_ms);

    if (poll_result == 0) {
      continue;
    }

    if (poll_result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return result::error;
    }

    if (descriptor.revents & POLLNVAL) {
      return result::error;
    }

    if (!(descriptor.revents & (POLLIN | POLLHUP | POLLERR))) {
      continue;
    }

    char buffer[4096];
    auto size = read(fd, buffer, sizeof(buffer));

    if (size < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      return result::error;
    }

    if (size == 0) {
      if (!pending.empty() && termination_signal.load() == 0) {
        handler(pending);
      }
      return result::end_of_input;
    }

    pending.append(buffer, static_cast<std::size_t>(size));

    for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
      if (termination_signal.load() != 0) {
        return result::interrupted;
      }

      std::string line = pending.substr(0, end);
      pending.erase(0, end + 1);
      handler(line);
    }
  }

  return result::interrupted;
}
} // namespace krbn::cli::interruptible_line_reader
