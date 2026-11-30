#pragma once

class active_modifier_flag final {
public:
  enum class type {
    increase,
    decrease,
    increase_lock,
    decrease_lock,
    increase_led_lock, // Synchronized with LED state such as caps lock.
    decrease_led_lock, // Synchronized with LED state such as caps lock.
    increase_sticky,
    decrease_sticky,
    increase_caps_lock_override,
    decrease_caps_lock_override,
  };

  active_modifier_flag(type type,
                       modifier_flag modifier_flag,
                       device_id device_id) : type_(type),
                                              modifier_flag_(modifier_flag),
                                              device_id_(device_id) {
    switch (type) {
      case type::increase:
      case type::decrease:
      case type::increase_lock:
      case type::decrease_lock:
      case type::increase_sticky:
      case type::decrease_sticky:
      case type::increase_caps_lock_override:
      case type::decrease_caps_lock_override:
        break;

      case type::increase_led_lock:
      case type::decrease_led_lock:
        // The led_lock is shared by all devices because it is not sent from hardware.
        //
        // Note:
        // The caps lock state refers the virtual keyboard LED state and
        // it is not related with the caps lock key_down and key_up events.
        // (The behavior is described in docs/DEVELOPMENT.md.)

        device_id_ = krbn::device_id(0);
        break;
    }
  }

  [[nodiscard]] type get_type() const {
    return type_;
  }

  [[nodiscard]] modifier_flag get_modifier_flag() const {
    return modifier_flag_;
  }

  [[nodiscard]] device_id get_device_id() const {
    return device_id_;
  }

  [[nodiscard]] type get_inverse_type() const {
    switch (type_) {
      case type::increase:
        return type::decrease;
      case type::decrease:
        return type::increase;

      case type::increase_lock:
        return type::decrease_lock;
      case type::decrease_lock:
        return type::increase_lock;

      case type::increase_led_lock:
        return type::decrease_led_lock;
      case type::decrease_led_lock:
        return type::increase_led_lock;

      case type::increase_sticky:
        return type::decrease_sticky;
      case type::decrease_sticky:
        return type::increase_sticky;

      case type::increase_caps_lock_override:
        return type::decrease_caps_lock_override;
      case type::decrease_caps_lock_override:
        return type::increase_caps_lock_override;
    }
  }

  [[nodiscard]] int get_count() const {
    switch (type_) {
      case type::increase:
      case type::increase_lock:
      case type::increase_led_lock:
      case type::increase_sticky:
      case type::increase_caps_lock_override:
        return 1;
      case type::decrease:
      case type::decrease_lock:
      case type::decrease_led_lock:
      case type::decrease_sticky:
      case type::decrease_caps_lock_override:
        return -1;
    }
  }

  [[nodiscard]] bool any_lock() const {
    switch (type_) {
      case type::increase_lock:
      case type::decrease_lock:
      case type::increase_led_lock:
      case type::decrease_led_lock:
        return true;

      case type::increase:
      case type::decrease:
      case type::increase_sticky:
      case type::decrease_sticky:
      case type::increase_caps_lock_override:
      case type::decrease_caps_lock_override:
        return false;
    }
  }

  [[nodiscard]] bool led_lock() const {
    switch (type_) {
      case type::increase_led_lock:
      case type::decrease_led_lock:
        return true;

      case type::increase:
      case type::decrease:
      case type::increase_lock:
      case type::decrease_lock:
      case type::increase_sticky:
      case type::decrease_sticky:
      case type::increase_caps_lock_override:
      case type::decrease_caps_lock_override:
        return false;
    }
  }

  [[nodiscard]] bool sticky() const {
    switch (type_) {
      case type::increase_sticky:
      case type::decrease_sticky:
        return true;

      case type::increase:
      case type::decrease:
      case type::increase_lock:
      case type::decrease_lock:
      case type::increase_led_lock:
      case type::decrease_led_lock:
      case type::increase_caps_lock_override:
      case type::decrease_caps_lock_override:
        return false;
    }
  }

  [[nodiscard]] bool one_shot_caps_lock_override() const {
    return type_ == type::increase_caps_lock_override || type_ == type::decrease_caps_lock_override;
  }

  [[nodiscard]] bool caps_lock_hid_override() const {
    return modifier_flag_ == modifier_flag::caps_lock && (sticky() || one_shot_caps_lock_override());
  }

  [[nodiscard]] bool caps_lock_matching_override() const {
    return modifier_flag_ == modifier_flag::caps_lock && (type_ == type::increase || type_ == type::decrease);
  }

  [[nodiscard]] bool is_paired(const active_modifier_flag& other) const {
    return get_type() == other.get_inverse_type() &&
           get_modifier_flag() == other.get_modifier_flag() &&
           get_device_id() == other.get_device_id();
  }

  constexpr auto operator<=>(const active_modifier_flag&) const = default;

  nlohmann::json to_json() const {
    nlohmann::json json;

    switch (type_) {
      case type::increase:
        json["type"] = "increase";
        break;
      case type::decrease:
        json["type"] = "decrease";
        break;
      case type::increase_lock:
        json["type"] = "increase_lock";
        break;
      case type::decrease_lock:
        json["type"] = "decrease_lock";
        break;
      case type::increase_led_lock:
        json["type"] = "increase_led_lock";
        break;
      case type::decrease_led_lock:
        json["type"] = "decrease_led_lock";
        break;
      case type::increase_sticky:
        json["type"] = "increase_sticky";
        break;
      case type::decrease_sticky:
        json["type"] = "decrease_sticky";
        break;
      case type::increase_caps_lock_override:
        json["type"] = "increase_caps_lock_override";
        break;
      case type::decrease_caps_lock_override:
        json["type"] = "decrease_caps_lock_override";
        break;
    }

    json["modifier_flag"] = modifier_flag_;
    json["device_id"] = device_id_;

    return json;
  }

private:
  type type_;
  modifier_flag modifier_flag_;
  device_id device_id_;
};
