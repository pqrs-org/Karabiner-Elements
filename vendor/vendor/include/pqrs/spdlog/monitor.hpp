#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::spdlog::monitor` can be used safely in a multi-threaded environment.

#include "reader.hpp"
#include "spdlog.hpp"
#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot.hpp>
#include <system_error>
#include <utility>

namespace pqrs::spdlog {
class monitor final : public dispatcher::extra::dispatcher_client {
private:
  using log_lines = pqrs::not_null_shared_ptr_t<const std::deque<std::string>>;
  using log_file_updated_signal = signal_slot::signal<void(log_lines)>;

  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(log_lines)> log_file_updated{};
  };

  // Read-only log snapshots are delivered on the dispatcher. Keep the returned
  // connection while updates are needed, and reset or destroy it outside its callback.
  // Handler exceptions are reported to stderr and delivery continues.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    // Copying a callable can destroy this monitor.
    auto weak = pqrs::make_weak(log_file_updated_);
    return subscribe(weak, callbacks);
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    auto weak = pqrs::make_weak(log_file_updated_);
    return subscribe(weak, std::move(callbacks));
  }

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
              log_lines lines = read_log_files(target_file_paths_,
                                               max_line_count_);
              (*log_file_updated_)(lines);
            }
          },
          interval);
    });
  }

private:
  static signal_slot::scoped_connection subscribe(const std::weak_ptr<log_file_updated_signal>& weak,
                                                  handlers callbacks) {
    if (!callbacks.log_file_updated) {
      return {};
    }

    if (auto signal = weak.lock()) {
      return signal->connect([callback = std::move(callbacks.log_file_updated)](log_lines lines) {
        try {
          callback(std::move(lines));
        } catch (const std::exception& error) {
          std::fprintf(stderr, "cpp-spdlog: log_file_updated handler threw: %s\n", error.what());
        } catch (...) {
          std::fputs("cpp-spdlog: log_file_updated handler threw an unknown exception\n", stderr);
        }
      });
    }

    return {};
  }

  const pqrs::not_null_shared_ptr_t<log_file_updated_signal> log_file_updated_ = std::make_shared<log_file_updated_signal>();

  std::vector<::spdlog::filename_t> target_file_paths_;
  size_t max_line_count_;

  std::unordered_map<std::string, std::uintmax_t> file_sizes_;

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer timer_{*this};
};
} // namespace pqrs::spdlog
