#pragma once

#include "console_user_server_client.hpp"
#include "settings.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>

class settings_console_user_server_client final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  settings_console_user_server_client(const settings_console_user_server_client&) = delete;

  settings_console_user_server_client(uid_t,
                                      krbn_console_user_server_client_status_changed_t status_changed_callback,
                                      krbn_console_user_server_client_settings_window_guidance_received_t settings_window_guidance_received_callback)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        status_changed_callback_(status_changed_callback),
        settings_window_guidance_received_callback_(settings_window_guidance_received_callback) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          start();
        },
        [this] {
          cleanup();
        });
  }

  ~settings_console_user_server_client() override {
    unregister_callbacks_and_detach();
  }

  void unregister_callbacks_and_detach() {
    std::call_once(unregister_callbacks_and_detach_once_, [this] {
      detach_from_dispatcher([this] {
        cleanup();
      });
    });
  }

  void start() {
    if (std::atomic_load(&console_user_server_client_)) {
      return;
    }

    auto client = std::make_shared<krbn::console_user_server_client>();

    client_connections_.add(client->connected.connect([this] {
      set_connected(true);

      // Swift uses the settings_window_guidance response as its once-per-second update trigger
      // for the local services guidance context as well.
      settings_window_guidance_timer_.start(
          [this] {
            async_get_settings_window_guidance();
          },
          std::chrono::seconds(1));
    }));

    client_connections_.add(client->connect_failed.connect([this](auto&&) {
      settings_window_guidance_timer_.stop();
      set_connected(false);
    }));

    client_connections_.add(client->closed.connect([this] {
      settings_window_guidance_timer_.stop();
      set_connected(false);
    }));

    client_connections_.add(client->received.connect([this](auto&& operation_type,
                                                            auto&& json) {
      if (operation_type != krbn::operation_type::settings_window_guidance) {
        return;
      }

      try {
        auto json_dump = krbn::json_utility::dump(json.at("settings_window_guidance"));
        settings_window_guidance_received_callback_(json_dump.c_str());
      } catch (const std::exception&) {
        krbn::logger::get_logger()->error("settings_console_user_server_client received data is corrupted");
      }
    }));

    std::atomic_store(&console_user_server_client_,
                      client);
  }

  void stop() {
    client_connections_.reset();
    settings_window_guidance_timer_.stop();

    std::atomic_store(&console_user_server_client_,
                      std::shared_ptr<krbn::console_user_server_client>());
    connected_.store(false);
  }

  void async_start() const {
    if (auto client = std::atomic_load(&console_user_server_client_)) {
      client->async_start();
    }
  }

  [[nodiscard]] bool connected() const {
    return connected_.load();
  }

private:
  void cleanup() {
    client_connections_.reset();
    settings_window_guidance_timer_.stop();

    auto client = std::atomic_load(&console_user_server_client_);
    std::atomic_store(&console_user_server_client_,
                      std::shared_ptr<krbn::console_user_server_client>());

    if (client) {
      client->unregister_callbacks_and_detach();
    }

    connected_.store(false);
  }

  void async_get_settings_window_guidance() const {
    if (auto client = std::atomic_load(&console_user_server_client_)) {
      client->async_get_settings_window_guidance();
    }
  }

  // This method should be called in the shared dispatcher thread.
  void set_connected(bool value) {
    if (connected_.exchange(value) != value) {
      status_changed_callback_();
    }
  }

  std::shared_ptr<krbn::console_user_server_client> console_user_server_client_;
  std::atomic_bool connected_{false};
  const krbn_console_user_server_client_status_changed_t status_changed_callback_;
  const krbn_console_user_server_client_settings_window_guidance_received_t settings_window_guidance_received_callback_;
  std::once_flag unregister_callbacks_and_detach_once_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer settings_window_guidance_timer_{*this};
  pqrs::signal_slot::scoped_connections client_connections_;
};
