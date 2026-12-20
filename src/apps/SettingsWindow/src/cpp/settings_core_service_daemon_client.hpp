#pragma once

#include "connected_devices.hpp"
#include "core_service_daemon_client.hpp"
#include "settings.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>
#include <utility>

class settings_core_service_daemon_client final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  settings_core_service_daemon_client(const settings_core_service_daemon_client&) = delete;

  settings_core_service_daemon_client(std::function<void(const krbn::connected_devices&)> connected_devices_updated_callback,
                                      krbn_core_service_daemon_client_connected_devices_received_t connected_devices_received_callback,
                                      krbn_core_service_daemon_client_system_variables_received_t system_variables_received_callback)
      : dispatcher_client(pqrs::dispatcher::extra::get_shared_dispatcher()),
        connected_devices_updated_callback_(std::move(connected_devices_updated_callback)),
        connected_devices_received_callback_(connected_devices_received_callback),
        system_variables_received_callback_(system_variables_received_callback) {
    dispatcher_client_constructor_guard_.initialize(
        [&] {
          start();
        },
        [this] {
          cleanup();
        });
  }

  ~settings_core_service_daemon_client() override {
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
    if (std::atomic_load(&core_service_daemon_client_)) {
      return;
    }

    auto client = std::make_shared<krbn::core_service_daemon_client>();

    client_connections_.add(client->connected.connect([this] {
      if (auto client = std::atomic_load(&core_service_daemon_client_)) {
        client->async_observe_connected_devices();
      }

      system_variables_timer_.start(
          [this] {
            async_get_system_variables();
          },
          std::chrono::seconds(1));
    }));

    client_connections_.add(client->connect_failed.connect([this](auto&&) {
      system_variables_timer_.stop();
    }));

    client_connections_.add(client->closed.connect([this] {
      system_variables_timer_.stop();
    }));

    client_connections_.add(client->received.connect([this](auto&& operation_type,
                                                            auto&& json) {
      try {
        switch (operation_type) {
          case krbn::operation_type::connected_devices: {
            auto connected_devices_json = json.at("connected_devices");
            auto connected_devices = connected_devices_json.template get<krbn::connected_devices>();

            connected_devices_updated_callback_(connected_devices);

            const auto& devices = connected_devices.get_devices();
            for (std::size_t i = 0; i < devices.size(); ++i) {
              connected_devices_json[i]["device_identifiers_json_string"] =
                  devices[i].properties->get_device_identifiers().to_normalized_json().dump();
            }

            auto json_dump = krbn::json_utility::dump(connected_devices_json);

            connected_devices_received_callback_(json_dump.c_str());
            break;
          }

          case krbn::operation_type::system_variables: {
            auto json_dump = krbn::json_utility::dump(json.at("system_variables"));

            system_variables_received_callback_(json_dump.c_str());
            break;
          }

          default:
            break;
        }
      } catch (const std::exception&) {
        krbn::logger::get_logger()->error("settings_core_service_daemon_client received data is corrupted");
      }
    }));

    std::atomic_store(&core_service_daemon_client_,
                      client);
  }

  void stop() {
    client_connections_.reset();
    system_variables_timer_.stop();

    std::atomic_store(&core_service_daemon_client_,
                      std::shared_ptr<krbn::core_service_daemon_client>());
  }

  void async_start() const {
    if (auto client = std::atomic_load(&core_service_daemon_client_)) {
      client->async_start();
    }
  }

private:
  void cleanup() {
    client_connections_.reset();
    system_variables_timer_.stop();

    auto client = std::atomic_load(&core_service_daemon_client_);
    std::atomic_store(&core_service_daemon_client_,
                      std::shared_ptr<krbn::core_service_daemon_client>());

    if (client) {
      client->unregister_callbacks_and_detach();
    }
  }

  void async_get_system_variables() const {
    if (auto client = std::atomic_load(&core_service_daemon_client_)) {
      client->async_get_system_variables();
    }
  }

  const std::function<void(const krbn::connected_devices&)> connected_devices_updated_callback_;
  std::shared_ptr<krbn::core_service_daemon_client> core_service_daemon_client_;
  const krbn_core_service_daemon_client_connected_devices_received_t connected_devices_received_callback_;
  const krbn_core_service_daemon_client_system_variables_received_t system_variables_received_callback_;
  std::once_flag unregister_callbacks_and_detach_once_;

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer system_variables_timer_{*this};
  pqrs::signal_slot::scoped_connections client_connections_;
};
