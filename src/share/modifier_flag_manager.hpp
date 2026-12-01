#pragma once

#include "types.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <thread>
#include <unordered_set>
#include <vector>

namespace krbn {
class modifier_flag_manager final {
public:
#include "modifier_flag_manager/active_modifier_flag.hpp"

  modifier_flag_manager(const modifier_flag_manager&) = delete;

  modifier_flag_manager() = default;

  void push_back_active_modifier_flag(const active_modifier_flag& flag) {
    switch (flag.get_type()) {
      case active_modifier_flag::type::increase:
      case active_modifier_flag::type::decrease:
      case active_modifier_flag::type::increase_sticky:
      case active_modifier_flag::type::decrease_sticky:
        active_modifier_flags_.push_back(flag);
        erase_pairs();
        break;

      case active_modifier_flag::type::increase_lock:
      case active_modifier_flag::type::decrease_lock:
      case active_modifier_flag::type::increase_led_lock:
        // Remove same type entries.
        active_modifier_flags_.erase(std::remove_if(std::begin(active_modifier_flags_),
                                                    std::end(active_modifier_flags_),
                                                    [&](auto& f) {
                                                      return f == flag;
                                                    }),
                                     std::end(active_modifier_flags_));

        active_modifier_flags_.push_back(flag);
        erase_pairs();
        break;

      case active_modifier_flag::type::decrease_led_lock:
        // Remove all type::increase_led_lock.
        active_modifier_flags_.erase(std::remove_if(std::begin(active_modifier_flags_),
                                                    std::end(active_modifier_flags_),
                                                    [&](auto& f) {
                                                      return f.is_paired(flag);
                                                    }),
                                     std::end(active_modifier_flags_));
        break;
    }
  }

  void erase_all_active_modifier_flags(device_id device_id) {
    active_modifier_flags_.erase(std::remove_if(std::begin(active_modifier_flags_),
                                                std::end(active_modifier_flags_),
                                                [&](const active_modifier_flag& f) {
                                                  return f.get_device_id() == device_id;
                                                }),
                                 std::end(active_modifier_flags_));
  }

  void erase_all_active_modifier_flags_except_lock_and_sticky(device_id device_id) {
    active_modifier_flags_.erase(std::remove_if(std::begin(active_modifier_flags_),
                                                std::end(active_modifier_flags_),
                                                [&](const active_modifier_flag& f) {
                                                  return f.get_device_id() == device_id && !f.any_lock() && !f.sticky();
                                                }),
                                 std::end(active_modifier_flags_));
  }

  void erase_caps_lock_sticky_modifiers() {
    std::erase_if(active_modifier_flags_, [](const auto& flag) {
      return flag.get_modifier_flag() == modifier_flag::caps_lock && flag.sticky();
    });
  }

  void erase_all_sticky_modifier_flags() {
    active_modifier_flags_.erase(std::remove_if(std::begin(active_modifier_flags_),
                                                std::end(active_modifier_flags_),
                                                [&](const active_modifier_flag& f) {
                                                  return f.sticky();
                                                }),
                                 std::end(active_modifier_flags_));
  }

  void reset() {
    active_modifier_flags_.clear();
  }

  [[nodiscard]] bool is_pressed(modifier_flag modifier_flag) const {
    if (modifier_flag == modifier_flag::caps_lock) {
      return caps_lock_matching_count() > 0;
    }
    return is_pressed_for_hid(modifier_flag);
  }

  [[nodiscard]] bool is_caps_lock_pressed_for_hid() const {
    return is_pressed_for_hid(modifier_flag::caps_lock);
  }

  [[nodiscard]] const std::vector<active_modifier_flag>& get_active_modifier_flags() const {
    return active_modifier_flags_;
  }

  [[nodiscard]] size_t active_modifier_flags_size() const {
    return active_modifier_flags_.size();
  }

  [[nodiscard]] size_t led_lock_size(modifier_flag modifier_flag) const {
    return std::count_if(std::begin(active_modifier_flags_),
                         std::end(active_modifier_flags_),
                         [&](const active_modifier_flag& f) {
                           return f.get_modifier_flag() == modifier_flag && f.led_lock();
                         });
  }

  [[nodiscard]] size_t sticky_size(modifier_flag modifier_flag) const {
    return std::count_if(std::begin(active_modifier_flags_),
                         std::end(active_modifier_flags_),
                         [&](const active_modifier_flag& f) {
                           return f.get_modifier_flag() == modifier_flag && f.sticky();
                         });
  }

  [[nodiscard]] bool is_sticky_active(modifier_flag modifier_flag) const {
    auto count = std::accumulate(std::begin(active_modifier_flags_),
                                 std::end(active_modifier_flags_),
                                 0,
                                 [&](const auto& count, const auto& f) {
                                   if (f.get_modifier_flag() == modifier_flag && f.sticky()) {
                                     return count + f.get_count();
                                   }
                                   return count;
                                 });
    return count > 0;
  }

  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::modifiers make_hid_report_modifiers() const {
    pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::modifiers modifiers;

    std::array<modifier_flag, 8> modifier_flags{
        modifier_flag::left_control,
        modifier_flag::left_shift,
        modifier_flag::left_option,
        modifier_flag::left_command,
        modifier_flag::right_control,
        modifier_flag::right_shift,
        modifier_flag::right_option,
        modifier_flag::right_command,
    };
    for (const auto& m : modifier_flags) {
      if (is_pressed(m)) {
        if (auto r = make_hid_report_modifier(m)) {
          modifiers.insert(*r);
        }
      }
    }

    return modifiers;
  }

  std::unordered_set<modifier_flag> make_modifier_flags() const {
    std::unordered_set<modifier_flag> modifier_flags;

    if (is_pressed(modifier_flag::caps_lock)) {
      modifier_flags.insert(modifier_flag::caps_lock);
    }
    for (auto m : regular_modifier_flags_) {
      if (is_pressed(m)) {
        modifier_flags.insert(m);
      }
    }

    return modifier_flags;
  }

  [[nodiscard]] std::vector<active_modifier_flag> make_modifier_snapshot_changes(
      const std::unordered_set<modifier_flag>& desired_flags) const {
    modifier_flag_manager simulated;
    simulated.active_modifier_flags_ = active_modifier_flags_;
    std::vector<active_modifier_flag> changes;

    for (auto modifier : regular_modifier_flags_) {
      if (desired_flags.contains(modifier)) {
        // An increase can balance a negative count before the modifier becomes pressed.
        while (!simulated.is_pressed(modifier)) {
          changes.emplace_back(active_modifier_flag::type::increase, modifier, device_id(0));
          simulated.push_back_active_modifier_flag(changes.back());
        }
      } else if (is_pressed(modifier)) {
        for (const auto& flag : active_modifier_flags_) {
          if (flag.get_modifier_flag() == modifier) {
            changes.emplace_back(flag.get_inverse_type(), modifier, device_id(0));
          }
        }
      }
    }

    // Replay Caps Lock through matching counts so the LED and sticky state
    // used by HID remain intact. Post these changes after the other modifiers.
    const auto caps_lock = modifier_flag::caps_lock;
    const auto count = caps_lock_matching_count();
    const auto delta = desired_flags.contains(caps_lock) ? std::max(0, 1 - count) : -std::max(0, count);
    const auto type = delta > 0 ? active_modifier_flag::type::increase : active_modifier_flag::type::decrease;
    for (int i = 0; i < std::abs(delta); ++i) {
      changes.emplace_back(type, caps_lock, device_id(0));
    }

    return changes;
  }

private:
  static constexpr std::array regular_modifier_flags_{
      modifier_flag::left_control,
      modifier_flag::left_shift,
      modifier_flag::left_option,
      modifier_flag::left_command,
      modifier_flag::right_control,
      modifier_flag::right_shift,
      modifier_flag::right_option,
      modifier_flag::right_command,
      modifier_flag::fn,
  };

  [[nodiscard]] int caps_lock_matching_count() const {
    // A lit LED contributes one press. Matching changes can consume that
    // press or supply additional Caps Lock presses without altering HID.
    // A mandatory suppression lasts until the rule restores it, even if the
    // LED turns off first. Its -1 can then cancel a new +1 from to.modifiers
    // in the same matching state.
    int count = is_caps_lock_pressed_for_hid() ? 1 : 0;
    for (const auto& flag : active_modifier_flags_) {
      if (flag.caps_lock_matching_override()) {
        count += flag.get_count();
      }
    }
    return count;
  }

  [[nodiscard]] bool is_pressed_for_hid(modifier_flag modifier_flag) const {
    int count = 0;
    size_t size = 0;

    int led_count = 0;

    for (const auto& f : active_modifier_flags_) {
      if (f.get_modifier_flag() == modifier_flag && !f.caps_lock_matching_override()) {
        if (f.led_lock()) {
          led_count += f.get_count();
        } else {
          count += f.get_count();
          ++size;
        }
      }
    }

    if (size == 0) {
      // Use led lock if other flags do not exist.
      return led_count > 0;
    } else {
      // Ignore led lock if other flags exist.
      return count > 0;
    }
  }

  void erase_pairs() {
    for (size_t i1 = 0; i1 < active_modifier_flags_.size(); ++i1) {
      for (size_t i2 = i1 + 1; i2 < active_modifier_flags_.size(); ++i2) {
        if (active_modifier_flags_[i1].is_paired(active_modifier_flags_[i2])) {
          active_modifier_flags_.erase(std::begin(active_modifier_flags_) + i2);
          active_modifier_flags_.erase(std::begin(active_modifier_flags_) + i1);
          if (i1 > 0) {
            --i1;
          }
          break;
        }
      }
    }
  }

  std::vector<active_modifier_flag> active_modifier_flags_;
};

inline std::ostream& operator<<(std::ostream& stream, const modifier_flag_manager::active_modifier_flag& value) {
  stream << value.to_json();
  return stream;
}

inline std::ostream& operator<<(std::ostream& stream, const std::vector<modifier_flag_manager::active_modifier_flag>& value) {
  for (const auto& v : value) {
    stream << v.to_json() << std::endl;
  }
  return stream;
}
} // namespace krbn
