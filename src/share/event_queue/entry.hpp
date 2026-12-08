#pragma once

// `krbn::event_queue::entry` can be used safely in a multi-threaded environment.

#include "event.hpp"
#include "event_time_stamp.hpp"
#include "json_utility.hpp"
#include "output_press.hpp"
#include "state.hpp"
#include "types.hpp"
#include <pqrs/gsl.hpp>
#include <pqrs/json.hpp>
#include <utility>
#include <variant>

namespace krbn::event_queue {

class entry final {
  friend class queue;

public:
  struct parameters final {
    krbn::device_id device_id{0};
    krbn::event_queue::event_time_stamp event_time_stamp;
    krbn::event_queue::event event;
    krbn::event_type event_type{krbn::event_type::key_down};
    // Some HID events carry a value, such as the sum of buttons pressed on a foot pedal.
    std::optional<event_integer_value::value_t> event_integer_value;
    // Once an event is manipulated, it keeps that state across pipeline stages.
    krbn::event_queue::state state{krbn::event_queue::state::original};
    // Apply modifier state now and let a later output event synchronize it to HID.
    bool lazy{false};
    // A manipulator marks consumed input invalid for the rest of the stage.
    krbn::validity validity{krbn::validity::valid};
    // The input ended without a physical key-up.
    bool interrupted{false};
    // A vk_none output explicitly requests a report for its accompanying modifiers.
    bool sync_hid_modifiers{false};
    // Carries press identity, source devices, and modifier suppression state.
    // Keep this field last and add new fields above it.
    press_tracking_data press_tracking;
  };

  // Constructors

  explicit entry(const parameters& parameters)
      : parameters_(parameters) {
  }

  entry(const entry& other)
      : parameters_(other.make_parameters()) {
  }

  entry& operator=(const entry& other) {
    auto parameters = other.make_parameters();
    std::lock_guard<std::mutex> lock(mutex_);
    parameters_ = std::move(parameters);
    return *this;
  }

  static entry make_from_json(const nlohmann::json& json) {
    return entry(make_parameters_from_json(json));
  }

  static parameters make_parameters_from_json(const nlohmann::json& json) {
    parameters result;

    if (json.is_object()) {
      if (auto v = krbn::json_utility::find_optional<uint32_t>(json, "device_id")) {
        result.device_id = device_id(*v);
      }

      if (auto v = json.find("event_time_stamp"); v != json.end()) {
        result.event_time_stamp = event_time_stamp::make_from_json(*v);
      }

      if (auto v = krbn::json_utility::find_optional<int>(json, "validity")) {
        result.validity = static_cast<validity>(*v);
      }

      if (auto v = krbn::json_utility::find_optional<state>(json, "state")) {
        result.state = *v;
      }

      if (auto v = krbn::json_utility::find_optional<bool>(json, "lazy")) {
        result.lazy = *v;
      }

      if (auto v = krbn::json_utility::find_optional<bool>(json, "interrupted")) {
        result.interrupted = *v;
      }

      if (auto v = krbn::json_utility::find_optional<bool>(json, "sync_hid_modifiers")) {
        result.sync_hid_modifiers = *v;
      }

      if (krbn::json_utility::find_optional<bool>(json, "output_only_modifier").value_or(false)) {
        result.press_tracking = press_tracking_data::make_output_only_modifier_adjustment();
      }

      if (auto v = json.find("event"); v != json.end()) {
        result.event = event::make_from_json(*v);
      }

      if (auto v = json.find("event_type"); v != json.end()) {
        result.event_type = v->get<event_type>();
      }

      if (auto v = json.find("event_integer_value"); v != json.end()) {
        result.event_integer_value = v->get<event_integer_value::value_t>();
      }
    }

    return result;
  }

  // Methods

  [[nodiscard]] device_id get_device_id() const {
    // We don't have to use mutex since there is not setter.

    return parameters_.device_id;
  }

  [[nodiscard]] const event_time_stamp& get_event_time_stamp() const {
    // We don't have to use mutex since there is not setter.

    return parameters_.event_time_stamp;
  }

  [[nodiscard]] event_time_stamp& get_event_time_stamp() {
    return const_cast<event_time_stamp&>(static_cast<const entry&>(*this).get_event_time_stamp());
  }

  [[nodiscard]] validity get_validity() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return parameters_.validity;
  }

  void set_validity(validity value) {
    std::lock_guard<std::mutex> lock(mutex_);

    parameters_.validity = value;
  }

  [[nodiscard]] state get_state() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return parameters_.state;
  }

  void set_state(state value) {
    std::lock_guard<std::mutex> lock(mutex_);

    parameters_.state = value;
  }

  [[nodiscard]] bool get_lazy() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return parameters_.lazy;
  }

  void set_lazy(bool value) {
    std::lock_guard<std::mutex> lock(mutex_);

    parameters_.lazy = value;
  }

  [[nodiscard]] bool get_interrupted() const {
    return parameters_.interrupted;
  }

  [[nodiscard]] bool get_sync_hid_modifiers() const {
    return parameters_.sync_hid_modifiers;
  }

  [[nodiscard]] bool get_output_only_modifier() const {
    return get_press_tracking().is_output_only_modifier();
  }

  [[nodiscard]] const output_press_id& get_output_press_id() const {
    return get_press_tracking().get_output_press_id();
  }

  [[nodiscard]] const press_tracking_data& get_press_tracking() const {
    return parameters_.press_tracking;
  }

  [[nodiscard]] output_press_id get_associated_output_press_id() const {
    return get_press_tracking().get_associated_output_press_id();
  }

  [[nodiscard]] const modifier_suppression_event* get_modifier_suppression() const {
    return get_press_tracking().get_modifier_suppression();
  }

  [[nodiscard]] bool is_regular_modifier_suppression() const {
    return get_modifier_suppression() && !get_output_only_modifier();
  }

  [[nodiscard]] const event& get_event() const {
    // We don't have to use mutex since there is not setter.

    return parameters_.event;
  }

  [[nodiscard]] event_type get_event_type() const {
    // We don't have to use mutex since there is not setter.

    return parameters_.event_type;
  }

  [[nodiscard]] std::optional<event_integer_value::value_t> get_event_integer_value() const {
    // We don't have to use mutex since there is not setter.

    return parameters_.event_integer_value;
  }

  nlohmann::json to_json() const {
    auto json = nlohmann::json({
        {"device_id", type_safe::get(get_device_id())},
        {"event_time_stamp", get_event_time_stamp()},
        {"validity", static_cast<int>(get_validity())},
        {"state", get_state()},
        {"lazy", get_lazy()},
        {"event", get_event()},
        {"event_type", get_event_type()},
    });
    if (auto v = get_event_integer_value()) {
      json["event_integer_value"] = get_event_integer_value();
    }
    if (get_interrupted()) {
      json["interrupted"] = true;
    }
    if (get_sync_hid_modifiers()) {
      json["sync_hid_modifiers"] = true;
    }
    if (get_output_only_modifier()) {
      json["output_only_modifier"] = true;
    }
    return json;
  }

  bool operator==(const entry& other) const {
    return get_device_id() == other.get_device_id() &&
           get_event_time_stamp() == other.get_event_time_stamp() &&
           get_validity() == other.get_validity() &&
           get_state() == other.get_state() &&
           get_lazy() == other.get_lazy() &&
           get_interrupted() == other.get_interrupted() &&
           get_sync_hid_modifiers() == other.get_sync_hid_modifiers() &&
           get_output_only_modifier() == other.get_output_only_modifier() &&
           get_event() == other.get_event() &&
           get_event_type() == other.get_event_type() &&
           get_event_integer_value() == other.get_event_integer_value();
  }

  bool operator!=(const entry& other) const {
    return !(*this == other);
  }

private:
  [[nodiscard]] parameters make_parameters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return parameters_;
  }

  parameters parameters_;
  mutable std::mutex mutex_;
};

inline void to_json(nlohmann::json& json, const entry& value) {
  json = value.to_json();
}

typedef pqrs::not_null_shared_ptr_t<const entry> not_null_const_entry_ptr_t;
typedef pqrs::not_null_shared_ptr_t<std::vector<not_null_const_entry_ptr_t>> not_null_entries_ptr_t;

} // namespace krbn::event_queue
