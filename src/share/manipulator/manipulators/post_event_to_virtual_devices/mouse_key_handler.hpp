#pragma once

#include "event_queue/output_press.hpp"
#include "event_queue/queue.hpp"
#include "krbn_notification_center.hpp"
#include "queue.hpp"
#include <algorithm>
#include <pqrs/dispatcher.hpp>
#include <pqrs/osx/system_preferences.hpp>

namespace krbn::manipulator::manipulators::post_event_to_virtual_devices {
class mouse_key_handler final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  class count_converter final {
  public:
    count_converter(int threshold) : threshold_(threshold) {
    }

    uint8_t update(int value) {
      int result = 0;

      count_ += value;

      while (count_ <= -threshold_) {
        if (result > -127) {
          --result;
        }
        count_ += threshold_;
      }
      while (count_ >= threshold_) {
        if (result < 127) {
          ++result;
        }
        count_ -= threshold_;
      }

      return static_cast<uint8_t>(result);
    }

    void reset() {
      count_ = 0;
    }

  private:
    int threshold_;
    int count_{0};
  };

  mouse_key_handler(queue& queue, std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher), queue_(queue) {
    dispatcher_client_constructor_guard_.initialize();
  }

  explicit mouse_key_handler(queue& queue)
      : mouse_key_handler(queue, pqrs::dispatcher::extra::get_shared_dispatcher()) {}

  ~mouse_key_handler() override {
    detach_from_dispatcher([this] {
      timer_.stop();
    });
  }

  void set_system_preferences_properties(const pqrs::osx::system_preferences::properties& value) {
    system_preferences_properties_ = value;
  }

  void push_back_mouse_key(device_id device_id,
                           const mouse_key& mouse_key,
                           const event_queue::output_press_id& press_id,
                           const std::weak_ptr<event_queue::queue>& weak_output_event_queue,
                           absolute_time_point time_stamp) {
    const auto entry = find_entry(device_id, mouse_key);
    // Equal actions on the same device contribute once while any press holds them.
    if (entry == entries_.end()) {
      entries_.push_back({device_id, mouse_key, {press_id}});
    } else if (!entry->presses.insert(press_id).second) {
      return;
    }
    active_ = true;

    weak_output_event_queue_ = weak_output_event_queue;

    start_timer(time_stamp);
  }

  void erase_mouse_key(device_id device_id,
                       const mouse_key& mouse_key,
                       const event_queue::output_press_id& press_id,
                       const std::weak_ptr<event_queue::queue>& weak_output_event_queue,
                       absolute_time_point time_stamp) {
    const auto entry = find_entry(device_id, mouse_key);
    if (entry == entries_.end() || entry->presses.erase(press_id) == 0) {
      return;
    }
    if (entry->presses.empty()) {
      entries_.erase(entry);
    }
    active_ = !entries_.empty();

    weak_output_event_queue_ = weak_output_event_queue;

    start_timer(time_stamp);
  }

  void erase_mouse_keys_by_device_id(device_id device_id,
                                     absolute_time_point time_stamp) {
    const auto removed = std::erase_if(entries_, [device_id](const auto& entry) {
      return entry.device_id == device_id;
    });
    if (removed == 0) {
      return;
    }
    active_ = !entries_.empty();

    start_timer(time_stamp);
  }

  [[nodiscard]] bool active() const {
    return active_;
  }

private:
  struct held_mouse_key final {
    krbn::device_id device_id;
    krbn::mouse_key action;
    event_queue::output_press_ids presses;
  };

  std::vector<held_mouse_key>::iterator find_entry(device_id device_id, const mouse_key& mouse_key) {
    return std::ranges::find_if(entries_, [&](const auto& entry) {
      return entry.device_id == device_id && entry.action == mouse_key;
    });
  }

  void start_timer(absolute_time_point time_stamp) {
    timer_.start(
        [this, time_stamp] {
          absolute_time_point t = time_stamp;
          if (post_event(t)) {
            t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(20));
            krbn_notification_center::get_instance().enqueue_input_event_arrived(*this);

          } else {
            timer_.stop();
          }
        },
        std::chrono::milliseconds(20));
  }

  [[nodiscard]] bool post_event(absolute_time_point time_stamp) {
    if (auto oeq = weak_output_event_queue_.lock()) {
      mouse_key total;
      for (const auto& entry : entries_) {
        total += entry.action;
      }

      if (!system_preferences_properties_.get_scroll_direction_is_natural()) {
        total.invert_wheel();
      }

      if (total.is_zero()) {
        last_mouse_key_total_ = std::nullopt;
        return false;

      } else {
        if (last_mouse_key_total_ != total) {
          last_mouse_key_total_ = total;

          x_count_converter_.reset();
          y_count_converter_.reset();
          vertical_wheel_count_converter_.reset();
          horizontal_wheel_count_converter_.reset();
        }

        double xy_scale = 1.0;
        auto c = oeq->get_manipulator_environment().get_core_configuration();
        xy_scale = static_cast<double>(c->get_selected_profile().get_virtual_hid_keyboard()->get_mouse_key_xy_scale()) / 100.0;

        pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input report;
        report.buttons = oeq->get_pointing_button_manager().make_hid_report_buttons();
        report.x = x_count_converter_.update(static_cast<int>(total.get_x() * total.get_speed_multiplier() * xy_scale));
        report.y = y_count_converter_.update(static_cast<int>(total.get_y() * total.get_speed_multiplier() * xy_scale));
        report.vertical_wheel = vertical_wheel_count_converter_.update(static_cast<int>(total.get_vertical_wheel() * total.get_speed_multiplier()));
        report.horizontal_wheel = horizontal_wheel_count_converter_.update(static_cast<int>(total.get_horizontal_wheel() * total.get_speed_multiplier()));

        queue_.emplace_back_pointing_input(report,
                                           event_type::single,
                                           time_stamp);

        return true;
      }
    }

    return false;
  }

  queue& queue_;
  pqrs::osx::system_preferences::properties system_preferences_properties_;
  std::vector<held_mouse_key> entries_;
  std::atomic<bool> active_{false};
  std::weak_ptr<event_queue::queue> weak_output_event_queue_;
  std::optional<mouse_key> last_mouse_key_total_;
  count_converter x_count_converter_{128};
  count_converter y_count_converter_{128};
  count_converter vertical_wheel_count_converter_{128};
  count_converter horizontal_wheel_count_converter_{128};

  // Construct after potentially throwing members; destruction requires detach.
  pqrs::dispatcher::extra::timer timer_{*this};
};
} // namespace krbn::manipulator::manipulators::post_event_to_virtual_devices
