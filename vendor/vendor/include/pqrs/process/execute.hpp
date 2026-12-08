#pragma once

// (C) Copyright Takayama Fumihiko 2019.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "process.hpp"
#include <sstream>

namespace pqrs::process {
// Execute the command and wait for it to finish​.
class execute {
public:
  execute(const std::vector<std::string>& argv)
      : process_(dispatcher_,
                 argv) {
    // `process_.wait()` joins the polling thread, but the signal handlers are
    // invoked on the dispatcher thread. Use `wait` to ensure that the enqueued
    // output handlers and the terminal notification have been called before
    // capturing the results.
    const auto wait = pqrs::make_thread_wait();

    std::stringstream stdout;
    std::stringstream stderr;

    auto connection = process_.connect({
        .stdout_received = [&stdout](auto&& buffer) {
          for (const auto& c : *buffer) {
            stdout << c;
          }
        },
        .stderr_received = [&stderr](auto&& buffer) {
          for (const auto& c : *buffer) {
            stderr << c;
          }
        },
        .run_failed = [wait] {
          wait->notify();
        },
        .exited = [this, wait](auto&& status) {
          exit_code_ = WIFEXITED(status) ? std::optional<int>(WEXITSTATUS(status)) : std::nullopt;
          wait->notify();
        },
        .wait_failed = [wait](const auto&) {
          wait->notify();
        },
    });
    process_.run();
    process_.wait();

    wait->wait_notice();

    stdout_ = stdout.str();
    stderr_ = stderr.str();
  }

  ~execute() {
    dispatcher_->terminate();
    dispatcher_ = nullptr;
  }

  execute(const execute&) = delete;
  execute(execute&&) = delete;
  execute& operator=(const execute&) = delete;
  execute& operator=(execute&&) = delete;

  [[nodiscard]] const std::string& get_stdout() const noexcept {
    return stdout_;
  }

  [[nodiscard]] const std::string& get_stderr() const noexcept {
    return stderr_;
  }

  [[nodiscard]] const std::optional<int>& get_exit_code() const noexcept {
    return exit_code_;
  }

private:
  std::shared_ptr<dispatcher::hardware_time_source> time_source_{std::make_shared<dispatcher::hardware_time_source>()};
  std::shared_ptr<dispatcher::dispatcher> dispatcher_{std::make_shared<dispatcher::dispatcher>(time_source_)};

  process process_;

  std::string stdout_;
  std::string stderr_;
  std::optional<int> exit_code_;
};
} // namespace pqrs::process
