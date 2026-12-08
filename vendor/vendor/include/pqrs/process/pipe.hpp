#pragma once

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <array>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <unistd.h>

namespace pqrs::process {
class pipe final {
public:
  pipe() {
    // Serialize pipe() and close-on-exec setup with this library's posix_spawn().
    std::lock_guard lock(spawn_mutex_);
    if (::pipe(file_descriptors_.data()) != 0) {
      file_descriptors_.fill(-1);
      return;
    }

    for (auto& fd : file_descriptors_) {
      if (!prepare_descriptor(fd)) {
        close_read_end();
        close_write_end();
        return;
      }
    }
  }

  ~pipe() {
    close_read_end();
    close_write_end();
  }

  pipe(const pipe&) = delete;
  pipe(pipe&&) = delete;
  pipe& operator=(const pipe&) = delete;
  pipe& operator=(pipe&&) = delete;

  [[nodiscard]] std::optional<int> get_read_end() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (const auto fd = file_descriptors_[0];
        fd != -1) {
      return fd;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<int> get_write_end() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (const auto fd = file_descriptors_[1];
        fd != -1) {
      return fd;
    }
    return std::nullopt;
  }

  void close_read_end() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (file_descriptors_[0] != -1) {
      close(file_descriptors_[0]);
      file_descriptors_[0] = -1;
    }
  }

  void close_write_end() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (file_descriptors_[1] != -1) {
      close(file_descriptors_[1]);
      file_descriptors_[1] = -1;
    }
  }

private:
  friend class process;

  static bool prepare_descriptor(int& fd) noexcept {
    // Keep pipe descriptors distinct from the child's standard descriptors.
    if (fd <= STDERR_FILENO) {
      const auto replacement = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      if (replacement == -1) {
        return false;
      }

      close(fd);
      fd = replacement;
      return true;
    }

    return fcntl(fd, F_SETFD, FD_CLOEXEC) != -1;
  }

  inline static std::mutex spawn_mutex_;
  std::array<int, 2> file_descriptors_{
      -1,
      -1,
  };
  mutable std::mutex mutex_;
};
} // namespace pqrs::process
