#pragma once

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "file_actions.hpp"
#include "pipe.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <poll.h>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/signal_slot.hpp>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef __APPLE__
extern char** environ;
#endif

namespace pqrs::process {
// Capture output from commands such as top -l as it arrives.
class process final : public dispatcher::extra::dispatcher_client {
private:
  friend struct process_test_access;

  using output_buffer = std::shared_ptr<const std::vector<uint8_t>>;

  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct handlers final {
    std::function<void(output_buffer)> stdout_received{};
    std::function<void(output_buffer)> stderr_received{};
    std::function<void()> run_failed{};
    std::function<void(int)> exited{};
    // Terminal notification when the wait status is unavailable.
    std::function<void(const std::error_code&)> wait_failed{};
  };

  // Handlers run on the dispatcher. The connection owns all supplied handlers.
  // Output buffers are read-only. Reset or destroy the connection outside its callbacks.
  // Handler exceptions are reported to stderr and delivery continues.
  [[nodiscard]] signal_slot::scoped_connection connect(const handlers& callbacks) {
    // Copying a callable can destroy this process.
    auto weak = pqrs::make_weak(notifications_);
    return subscribe(weak, handlers(callbacks));
  }

  [[nodiscard]] signal_slot::scoped_connection connect(handlers&& callbacks) {
    return subscribe(pqrs::make_weak(notifications_), std::move(callbacks));
  }

  // Methods

  process(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
          const std::vector<std::string>& argv)
      : dispatcher_client(weak_dispatcher),
        argv_buffer_(make_argv_buffer(argv)) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  ~process() {
    bool cleanup_done = false;

    detach_from_dispatcher([this, &cleanup_done] {
      cleanup_process_resources();
      cleanup_done = true;
    });

    if (!cleanup_done) {
      cleanup_process_resources();
    }
  }

  process(const process&) = delete;
  process(process&&) = delete;
  process& operator=(const process&) = delete;
  process& operator=(process&&) = delete;

  [[nodiscard]] std::optional<pid_t> get_pid() const {
    std::lock_guard<std::mutex> lock(pid_mutex_);

    return pid_;
  }

private:
  void set_pid(std::optional<pid_t> value) {
    std::lock_guard<std::mutex> lock(pid_mutex_);

    pid_ = value;
  }

public:
  // An exception while starting the polling thread is propagated after reaping the child.
  void run() {
    run_impl([](auto&& function) {
      return std::thread(std::move(function));
    });
  }

private:
  template <typename StartThread>
  void run_impl(StartThread&& start_thread) {
    // `process` is a one-shot object. The pipes and file actions are created
    // in the constructor and consumed by the first run, so subsequent runs fail.
    if (run_started_.exchange(true)) {
      enqueue_to_dispatcher([this] {
        notify<&handlers::run_failed>();
      });
      return;
    }

    //
    // Run fails when no argv is specified or an output pipe is unavailable.
    //
    // Note:
    // `argv_` is assembled by `make_argv`, which always appends a trailing `nullptr`,
    // so its size is `1` when the original argv is empty.
    //

    if (argv_.size() <= 1 || !argv_[0] ||
        !stdout_pipe_->get_read_end() || !stderr_pipe_->get_read_end()) {
      enqueue_to_dispatcher([this] {
        notify<&handlers::run_failed>();
      });
      return;
    }

    //
    // Spawn a process
    //

    std::lock_guard<std::mutex> lock(thread_mutex_);

    pid_t pid;
    int spawn_error;
    {
      std::lock_guard spawn_lock(pipe::spawn_mutex_);
      spawn_error = posix_spawn(&pid,
                                argv_[0],
                                file_actions_->get_actions(),
                                nullptr,
                                &(argv_[0]),
                                environ);
    }
    if (spawn_error != 0) {
      enqueue_to_dispatcher([this] {
        notify<&handlers::run_failed>();
      });
      return;
    }

    set_pid(pid);

    stdout_pipe_->close_write_end();
    stderr_pipe_->close_write_end();

    // Start polling thread

    try {
      thread_ = start_thread([this, pid] {
        std::vector<pollfd> poll_file_descriptors;
        const auto stdout_fd = stdout_pipe_->get_read_end();
        const auto stderr_fd = stderr_pipe_->get_read_end();

        if (stdout_fd) {
          poll_file_descriptors.push_back({*stdout_fd, POLLIN, 0});
        }
        if (stderr_fd) {
          poll_file_descriptors.push_back({*stderr_fd, POLLIN, 0});
        }

        if (!poll_file_descriptors.empty()) {
          std::vector<uint8_t> buffer(32 * 1024);
          constexpr int timeout = 500;
          while (true) {
            if (std::none_of(std::begin(poll_file_descriptors),
                             std::end(poll_file_descriptors),
                             [](const auto& poll_file_descriptor) {
                               return poll_file_descriptor.fd != -1;
                             })) {
              break;
            }

            const auto poll_result = poll(poll_file_descriptors.data(), poll_file_descriptors.size(), timeout);

            if (poll_result < 0) {
              // Signals can interrupt poll/read while the child process is still
              // running. If we stop draining pipes on EINTR, the child may block
              // on a full pipe and waitpid can wait forever.
              if (errno == EINTR) {
                continue;
              }
              break;
            } else if (poll_result == 0) {
              // timeout
              if (stop_polling_on_timeout_) {
                break;
              }
              continue;
            }

            bool received = false;

            for (auto& poll_file_descriptor : poll_file_descriptors) {
              if (poll_file_descriptor.fd == -1) {
                continue;
              }

              if (poll_file_descriptor.revents & (POLLERR | POLLNVAL)) {
                poll_file_descriptor.fd = -1;
                poll_file_descriptor.events = 0;
                poll_file_descriptor.revents = 0;
                continue;
              }

              if (!(poll_file_descriptor.revents & (POLLIN | POLLHUP))) {
                poll_file_descriptor.revents = 0;
                continue;
              }

              const auto n = read(poll_file_descriptor.fd, buffer.data(), buffer.size());
              if (n == 0) {
                poll_file_descriptor.fd = -1;
                poll_file_descriptor.events = 0;
                poll_file_descriptor.revents = 0;
                continue;
              }
              if (n < 0) {
                if (errno == EINTR) {
                  poll_file_descriptor.revents = 0;
                  continue;
                }
                poll_file_descriptor.fd = -1;
                poll_file_descriptor.events = 0;
                poll_file_descriptor.revents = 0;
                break;
              }

              const auto b = std::make_shared<const std::vector<uint8_t>>(std::begin(buffer), std::begin(buffer) + n);

              if (stdout_fd && poll_file_descriptor.fd == *stdout_fd) {
                enqueue_to_dispatcher([this, b] {
                  notify<&handlers::stdout_received>(b);
                });
              } else if (stderr_fd && poll_file_descriptor.fd == *stderr_fd) {
                enqueue_to_dispatcher([this, b] {
                  notify<&handlers::stderr_received>(b);
                });
              }

              received = true;
              poll_file_descriptor.revents = 0;
            }

            if (!received) {
              continue;
            }
          }
        }

        if (auto status = reap_child(pid)) {
          enqueue_to_dispatcher([this, stat = *status] {
            notify<&handlers::exited>(stat);
          });
        } else {
          enqueue_to_dispatcher([this, error = status.error()] {
            notify<&handlers::wait_failed>(error);
          });
        }
      });
    } catch (...) {
      // The polling thread never started, so this thread owns the child cleanup.
      kill(SIGKILL);
      reap_child(pid);
      stdout_pipe_->close_read_end();
      stderr_pipe_->close_read_end();
      throw;
    }
  }

public:
  void kill(int signal) {
    std::lock_guard<std::mutex> lock(pid_mutex_);
    if (pid_ && ::kill(*pid_, signal) == 0 && signal == SIGKILL) {
      // Descendants can hold the pipes open after the child is killed.
      stop_polling_on_timeout_ = true;
    }
  }

  // Waits for the polling thread to finish and the child to be reaped.
  // Notifications may still be queued on the dispatcher.
  void wait() {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

private:
  std::expected<int, std::error_code> reap_child(pid_t pid) {
    // Wait without consuming the status so kill() can still signal the child.
    siginfo_t info{};
    int observed;
    do {
      observed = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT);
    } while (observed == -1 && errno == EINTR);
    int error = observed == -1 ? errno : 0;

    // Serialize reaping and clearing the PID with signal delivery.
    std::lock_guard<std::mutex> lock(pid_mutex_);
    int status = 0;
    if (observed == 0) {
      pid_t reaped;
      do {
        reaped = waitpid(pid, &status, 0);
      } while (reaped == -1 && errno == EINTR);
      if (reaped == -1) {
        error = errno;
      }
    }
    pid_.reset();

    if (error != 0) {
      return std::unexpected(std::error_code(error, std::generic_category()));
    }

    return status;
  }

  using notification = std::function<void(const handlers&)>;
  using notification_signal = signal_slot::signal<void(const notification&)>;

  static signal_slot::scoped_connection subscribe(const std::weak_ptr<notification_signal>& weak,
                                                  handlers&& callbacks) {
    if (!callbacks.stdout_received && !callbacks.stderr_received &&
        !callbacks.run_failed && !callbacks.exited && !callbacks.wait_failed) {
      return {};
    }

    auto stored = std::make_shared<handlers>(std::move(callbacks));
    if (auto notifications = weak.lock()) {
      return notifications->connect([stored = std::move(stored)](const notification& deliver) {
        try {
          deliver(*stored);
        } catch (const std::exception& error) {
          std::fprintf(stderr, "cpp-process: handler threw: %s\n", error.what());
        } catch (...) {
          std::fputs("cpp-process: handler threw an unknown exception\n", stderr);
        }
      });
    }

    return {};
  }

  template <auto Member, typename... Args>
  void notify(const Args&... args) {
    (*notifications_)([&](const handlers& callbacks) {
      if (const auto& callback = callbacks.*Member) {
        callback(args...);
      }
    });
  }

  void cleanup_process_resources() {
    stop_polling_on_timeout_ = true;
    kill(SIGKILL);
    wait();

    file_actions_ = nullptr;
    stderr_pipe_ = nullptr;
    stdout_pipe_ = nullptr;
  }

  static std::vector<std::vector<char>> make_argv_buffer(const std::vector<std::string>& argv) {
    std::vector<std::vector<char>> buffer;
    buffer.reserve(argv.size());

    for (const auto& a : argv) {
      std::vector<char> b(std::begin(a), std::end(a));
      b.push_back('\0');
      buffer.push_back(std::move(b));
    }

    return buffer;
  }

  static std::vector<char*> make_argv(std::vector<std::vector<char>>& buffer) {
    std::vector<char*> argv;
    argv.reserve(buffer.size() + 1);

    for (auto&& b : buffer) {
      argv.push_back(b.data());
    }

    argv.push_back(nullptr);

    return argv;
  }

  static std::unique_ptr<file_actions> make_file_actions(const pipe& stdout_pipe,
                                                         const pipe& stderr_pipe) {
    auto actions = std::make_unique<file_actions>();

    if (const auto fd = stdout_pipe.get_read_end()) {
      actions->addclose(*fd);
    }

    if (const auto fd = stdout_pipe.get_write_end()) {
      actions->adddup2(*fd, 1);
      actions->addclose(*fd);
    }

    if (const auto fd = stderr_pipe.get_read_end()) {
      actions->addclose(*fd);
    }

    if (const auto fd = stderr_pipe.get_write_end()) {
      actions->adddup2(*fd, 2);
      actions->addclose(*fd);
    }

    return actions;
  }

  const pqrs::not_null_shared_ptr_t<notification_signal> notifications_ = std::make_shared<notification_signal>();

  std::vector<std::vector<char>> argv_buffer_;

  std::vector<char*> argv_{make_argv(argv_buffer_)};

  std::unique_ptr<pipe> stdout_pipe_{std::make_unique<pipe>()};
  std::unique_ptr<pipe> stderr_pipe_{std::make_unique<pipe>()};
  std::unique_ptr<file_actions> file_actions_{make_file_actions(*stdout_pipe_,
                                                                *stderr_pipe_)};

  std::optional<pid_t> pid_;
  mutable std::mutex pid_mutex_;

  std::thread thread_;
  std::mutex thread_mutex_;

  std::atomic<bool> stop_polling_on_timeout_{false};
  std::atomic<bool> run_started_{false};
};
} // namespace pqrs::process
