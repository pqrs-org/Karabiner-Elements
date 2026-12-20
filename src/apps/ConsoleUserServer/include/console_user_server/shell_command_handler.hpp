#pragma once

#include "logger.hpp"
#include <pqrs/dispatcher.hpp>
#include <pqrs/process.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>

namespace krbn::console_user_server {
class shell_command_handler final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  shell_command_handler(const shell_command_handler&) = delete;

  shell_command_handler() : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()) {
    dispatcher_client_constructor_guard_.initialize();
  }

  ~shell_command_handler() {
    detach_from_dispatcher([this] {
      process_connection_.reset();
      process_ = nullptr;
    });
  }

  void run(const std::string& command) {
    auto process = std::make_unique<pqrs::process::process>(weak_dispatcher_,
                                                            std::vector<std::string>{
                                                                "/bin/sh",
                                                                "-c",
                                                                command});

    auto connection = process->connect({
        .stdout_received = [this](const auto& buffer) {
          std::string s(buffer->begin(), buffer->end());
          format_message(s);
          if (s.size() > 0) {
            logger::get_logger()->info("shell_command stdout:{0}", s);
          }
        },
        .stderr_received = [this](const auto& buffer) {
          std::string s(buffer->begin(), buffer->end());
          format_message(s);
          if (s.size() > 0) {
            logger::get_logger()->error("shell_command stderr:{0}", s);
          }
        },
        .run_failed = [] {
          logger::get_logger()->error("shell_command: failed to launch the shell");
        },
        // .exited is omitted because no caller consumes the exit status.
        .wait_failed = [](const auto& error) {
          logger::get_logger()->error("shell_command: failed to wait for the shell: {0}", error.message());
        },
    });

    process_connection_.reset();
    process_ = std::move(process);
    process_connection_ = std::move(connection);
    process_->run();
  }

private:
  void format_message(std::string& s) {
    std::replace(s.begin(), s.end(), '\n', ' ');
    std::replace(s.begin(), s.end(), '\r', ' ');
    pqrs::string::trim(s);
    s = pqrs::string::truncate(s, 256);
  }

  std::unique_ptr<pqrs::process::process> process_;
  pqrs::signal_slot::scoped_connection process_connection_;
};
} // namespace krbn::console_user_server
