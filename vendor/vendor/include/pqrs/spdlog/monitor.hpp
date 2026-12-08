#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::spdlog::monitor` can be used safely in a multi-threaded environment.

#include "reader.hpp"
#include "spdlog.hpp"
#include <filesystem>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot.hpp>
#include <system_error>

namespace pqrs::spdlog {
class monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  // Signals (invoked from the dispatcher thread)

  // Keep the connection returned by connect() while updates are needed.
  signal_slot::signal<void(pqrs::not_null_shared_ptr_t<std::deque<std::string>> lines)> log_file_updated;

  // Methods

  monitor(const monitor&) = delete;

  monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
          const std::vector<::spdlog::filename_t>& target_file_paths,
          size_t max_line_count)
      : dispatcher_client(weak_dispatcher),
        target_file_paths_(target_file_paths),
        max_line_count_(max_line_count) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~monitor() override {
    detach_from_dispatcher([this] {
      timer_.stop();
    });
  }

  void async_start(std::chrono::milliseconds interval) {
    enqueue_to_dispatcher([this, interval] {
      timer_.start(
          [this] {
            bool updated = false;

            for (const auto& file_path : target_file_paths_) {
              for (const auto& monitored_file_path : {
                       file_path,
                       spdlog::make_rotated_file_path(file_path),
                   }) {
                // Log files are expected to be append-only, so file size is enough to detect updates.
                std::error_code error_code;
                auto file_size = std::filesystem::file_size(monitored_file_path, error_code);
                if (!error_code) {
                  if (auto it = file_sizes_.find(monitored_file_path);
                      it == file_sizes_.end() ||
                      it->second != file_size) {
                    file_sizes_[monitored_file_path] = file_size;
                    updated = true;
                  }
                } else if (error_code == std::errc::no_such_file_or_directory) {
                  // Rotation can leave a path temporarily absent. Forget its
                  // size so its reappearance triggers an update.
                  file_sizes_.erase(monitored_file_path);
                }
              }
            }

            if (updated) {
              auto lines = read_log_files(target_file_paths_,
                                          max_line_count_);
              log_file_updated(lines);
            }
          },
          interval);
    });
  }

private:
  std::vector<::spdlog::filename_t> target_file_paths_;
  size_t max_line_count_;

  std::unordered_map<std::string, std::uintmax_t> file_sizes_;

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer timer_{*this};
};
} // namespace pqrs::spdlog
