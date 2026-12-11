#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <asio.hpp>
#include <cerrno>
#include <filesystem>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace pqrs::unix_domain_stream::impl {

class client_state;
class runtime_test_access;
class server_state;

// The process-wide runtime owns the shared I/O executor and socket file path
// generations. Its single worker keeps those operations serialized and lets
// client and server destruction finish without joining an I/O thread.
class runtime final {
public:
  runtime(const runtime&) = delete;

private:
  friend class client_state;
  friend class runtime_test_access;
  friend class server_state;

  [[nodiscard]] static asio::io_context& get_io_context() {
    return get_instance().io_context_;
  }

  // These ownership operations use the path resolved at bind time. Do not
  // resolve it again: the original path's symlinks may have changed.
  struct socket_file_owner final {
    const server_state* server;
    dev_t device;
    ino_t inode;
  };

  [[nodiscard]] static std::error_code set_socket_file_path_owner(
      const std::filesystem::path& resolved_socket_file_path,
      const server_state* owner) {
    struct stat status{};
    if (::lstat(resolved_socket_file_path.c_str(), &status) != 0) {
      return {errno, std::generic_category()};
    }
    if (!S_ISSOCK(status.st_mode)) {
      return asio::error::address_in_use;
    }
    get_instance().socket_file_path_owners_[resolved_socket_file_path] = {
        owner, status.st_dev, status.st_ino};
    return {};
  }

  [[nodiscard]] static std::error_code remove_socket_file_path(const std::filesystem::path& socket_file_path,
                                                               const std::filesystem::path& resolved_socket_file_path) {
    auto error_code = remove_socket_file(socket_file_path);
    if (!error_code) {
      get_instance().socket_file_path_owners_.erase(resolved_socket_file_path);
    }
    return error_code;
  }

  static void remove_socket_file_path_if_owned(const std::filesystem::path& resolved_socket_file_path,
                                               const server_state* owner) {
    auto& owners = get_instance().socket_file_path_owners_;

    if (auto it = owners.find(resolved_socket_file_path);
        it != std::end(owners) &&
        it->second.server == owner) {
      const auto entry = it->second;
      owners.erase(it);

      struct stat status{};
      if (::lstat(resolved_socket_file_path.c_str(), &status) == 0 &&
          S_ISSOCK(status.st_mode) &&
          status.st_dev == entry.device &&
          status.st_ino == entry.inode) {
        ::unlink(resolved_socket_file_path.c_str());
      }
    }
  }

  static std::error_code remove_socket_file(const std::filesystem::path& path) {
    std::error_code error_code;
    const auto status = std::filesystem::symlink_status(path, error_code);
    if (error_code == std::errc::no_such_file_or_directory ||
        status.type() == std::filesystem::file_type::not_found) {
      return {};
    }
    if (error_code) {
      return error_code;
    }
    if (!std::filesystem::is_socket(status)) {
      return asio::error::address_in_use;
    }

    std::filesystem::remove(path, error_code);
    return error_code;
  }

  [[nodiscard]] static std::filesystem::path make_socket_file_path_key(const std::filesystem::path& socket_file_path) {
    std::error_code error_code;
    auto absolute_path = std::filesystem::absolute(socket_file_path, error_code);
    if (error_code) {
      return socket_file_path.lexically_normal();
    }

    auto key = std::filesystem::weakly_canonical(absolute_path, error_code);
    if (error_code) {
      return absolute_path.lexically_normal();
    }
    return key;
  }

  [[nodiscard]] static runtime& get_instance() {
    static runtime instance;
    return instance;
  }

  runtime() = default;

  ~runtime() {
    work_guard_.reset();

    if (thread_.joinable()) {
      thread_.join();
    }
  }

  asio::io_context io_context_;
  asio::executor_work_guard<asio::io_context::executor_type> work_guard_{asio::make_work_guard(io_context_)};
  std::thread thread_{[this] {
    io_context_.run();
  }};
  std::unordered_map<std::filesystem::path, socket_file_owner> socket_file_path_owners_;
};

} // namespace pqrs::unix_domain_stream::impl
