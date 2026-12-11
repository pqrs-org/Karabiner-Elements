#pragma once

#include <pqrs/dispatcher.hpp>
#include <pqrs/signal_slot/signal.hpp>

namespace krbn {
class krbn_notification_center final {
public:
  class core final {
  public:
    pqrs::signal_slot::signal<void()> input_event_arrived;

    void enqueue_input_event_arrived(pqrs::dispatcher::extra::dispatcher_client& client) {
      client.enqueue_to_dispatcher([this] {
        input_event_arrived();
      });
    }
  };

  [[nodiscard]] static core& get_instance() {
    static std::mutex mutex;
    std::lock_guard<std::mutex> guard(mutex);

    static std::unique_ptr<core> core_;
    if (!core_) {
      core_ = std::make_unique<core>();
    }

    return *core_;
  }
};
} // namespace krbn
