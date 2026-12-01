#pragma once

#include "modifier_flag_manager.hpp"
#include <boost/ut.hpp>

void run_modifier_flag_changes_test() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "modifier_flag_manager::make_modifier_snapshot_changes"_test = [] {
    using namespace krbn;
    using active_modifier_flag = modifier_flag_manager::active_modifier_flag;
    using type = active_modifier_flag::type;

    const auto expect_changes = [](const modifier_flag_manager& original,
                                   const std::unordered_set<modifier_flag>& desired,
                                   const std::vector<active_modifier_flag>& expected) {
      const auto active = original.get_active_modifier_flags();
      const auto changes = original.make_modifier_snapshot_changes(desired);
      expect(changes == expected);
      expect(original.get_active_modifier_flags() == active);

      modifier_flag_manager adjusted;
      for (const auto& flag : active) {
        adjusted.push_back_active_modifier_flag(flag);
      }
      for (const auto& flag : changes) {
        adjusted.push_back_active_modifier_flag(flag);
      }
      expect(adjusted.make_modifier_flags() == desired);
      expect(adjusted.is_caps_lock_pressed_for_hid() == original.is_caps_lock_pressed_for_hid());
    };

    {
      modifier_flag_manager manager;
      const auto device = device_id(1);
      manager.push_back_active_modifier_flag({type::increase, modifier_flag::left_command, device});
      manager.push_back_active_modifier_flag({type::increase_lock, modifier_flag::left_command, device});
      manager.push_back_active_modifier_flag({type::increase_sticky, modifier_flag::left_command, device});
      manager.push_back_active_modifier_flag({type::decrease, modifier_flag::left_option, device});
      manager.push_back_active_modifier_flag({type::decrease_lock, modifier_flag::left_option, device});
      manager.push_back_active_modifier_flag({type::decrease_sticky, modifier_flag::left_option, device});
      manager.push_back_active_modifier_flag({type::increase_led_lock, modifier_flag::caps_lock, device});

      expect(manager.make_modifier_flags() == std::unordered_set<modifier_flag>{modifier_flag::caps_lock, modifier_flag::left_command});

      const auto output_device = device_id(0);
      expect_changes(manager,
                     {modifier_flag::left_shift},
                     {
                         {type::increase, modifier_flag::left_shift, output_device},
                         {type::decrease, modifier_flag::left_command, output_device},
                         {type::decrease_lock, modifier_flag::left_command, output_device},
                         {type::decrease_sticky, modifier_flag::left_command, output_device},
                         {type::decrease, modifier_flag::caps_lock, output_device},
                     });
      expect_changes(manager,
                     {modifier_flag::left_option},
                     {
                         {type::increase, modifier_flag::left_option, output_device},
                         {type::increase, modifier_flag::left_option, output_device},
                         {type::increase, modifier_flag::left_option, output_device},
                         {type::increase, modifier_flag::left_option, output_device},
                         {type::decrease, modifier_flag::left_command, output_device},
                         {type::decrease_lock, modifier_flag::left_command, output_device},
                         {type::decrease_sticky, modifier_flag::left_command, output_device},
                         {type::decrease, modifier_flag::caps_lock, output_device},
                     });
      expect_changes(manager,
                     {modifier_flag::left_command},
                     {{type::decrease, modifier_flag::caps_lock, output_device}});
    }

    {
      modifier_flag_manager manager;
      manager.push_back_active_modifier_flag({type::decrease_led_lock, modifier_flag::caps_lock, device_id(1)});
      expect(manager.make_modifier_flags().empty());
      expect_changes(manager, {}, {});
      expect_changes(manager,
                     {modifier_flag::caps_lock},
                     {{type::increase, modifier_flag::caps_lock, device_id(0)}});
    }

    {
      const modifier_flag_manager manager;
      expect(manager.make_modifier_flags().empty());
      expect_changes(manager,
                     {modifier_flag::caps_lock},
                     {{type::increase, modifier_flag::caps_lock, device_id(0)}});
    }

    {
      modifier_flag_manager manager;
      const auto caps_lock = modifier_flag::caps_lock;
      manager.push_back_active_modifier_flag({type::increase_sticky, caps_lock, device_id(1)});
      manager.push_back_active_modifier_flag({type::increase, caps_lock, device_id(1)});
      expect_changes(manager,
                     {},
                     {
                         {type::decrease, caps_lock, device_id(0)},
                         {type::decrease, caps_lock, device_id(0)},
                     });
    }

    {
      modifier_flag_manager manager;
      const auto caps_lock = modifier_flag::caps_lock;
      manager.push_back_active_modifier_flag({type::decrease, caps_lock, device_id(1)});
      expect_changes(manager,
                     {caps_lock},
                     {
                         {type::increase, caps_lock, device_id(0)},
                         {type::increase, caps_lock, device_id(0)},
                     });
    }
  };
}
