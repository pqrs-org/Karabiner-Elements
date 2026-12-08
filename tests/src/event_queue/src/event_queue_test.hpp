#include "event_queue/input_press_tracker.hpp"
#include "test.hpp"
#include <boost/ut.hpp>

namespace {
krbn::event_queue::event a_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
krbn::event_queue::event b_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
krbn::event_queue::event caps_lock_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_caps_lock));
krbn::event_queue::event escape_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_escape));
krbn::event_queue::event left_control_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_left_control));
krbn::event_queue::event left_shift_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_left_shift));
krbn::event_queue::event right_control_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_right_control));
krbn::event_queue::event right_shift_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_right_shift));
krbn::event_queue::event spacebar_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_spacebar));
krbn::event_queue::event tab_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_tab));

krbn::event_queue::event mute_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::consumer,
                                 pqrs::hid::usage::consumer::mute));

krbn::event_queue::event button2_event(
    krbn::momentary_switch_event(pqrs::hid::usage_page::button,
                                 pqrs::hid::usage::button::button_2));

auto caps_lock_state_changed_1_event = krbn::event_queue::event::make_caps_lock_state_changed_event(1);
auto caps_lock_state_changed_0_event = krbn::event_queue::event::make_caps_lock_state_changed_event(0);

auto device_keys_and_pointing_buttons_are_released_event = krbn::event_queue::event::make_device_keys_and_pointing_buttons_are_released_event();
} // namespace

void run_event_queue_test() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "physical press IDs follow balanced transitions per device"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    input_press_tracker tracker;
    expect(tracker.empty());
    const auto first_device = device_id(1);
    const auto second_device = device_id(2);
    const auto first = tracker.track(first_device, button2_event, event_type::key_down);
    const auto second = tracker.track(second_device, button2_event, event_type::key_down);
    expect(first && *first && second && *second && first != second);
    expect(!tracker.empty());
    expect(!tracker.track(first_device, button2_event, event_type::key_down));
    expect(tracker.track(first_device, button2_event, event_type::key_up) == first);
    expect(!tracker.empty());
    expect(!tracker.track(first_device, button2_event, event_type::key_up));

    const auto repressed = tracker.track(first_device, button2_event, event_type::key_down);
    expect(repressed && *repressed && repressed != first);
    tracker.erase_device(first_device);
    expect(!tracker.track(first_device, button2_event, event_type::key_up));
    expect(tracker.track(second_device, button2_event, event_type::key_up) == second);
    expect(tracker.empty());
    const auto move = tracker.track(first_device, event(pointing_motion{}), event_type::single);
    expect(move && !*move);
  };

  "a tap Caps Lock latch does not count as a held physical input"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    input_press_tracker tracker;
    const auto tap = device_id(0);
    const auto keyboard = device_id(1);
    const auto caps_lock = momentary_switch_event(modifier_flag::caps_lock);
    expect(tracker.track(tap, event(caps_lock), event_type::key_down).has_value());
    expect(!tracker.has_press_other_than(tap, caps_lock));

    expect(tracker.track(keyboard, event(caps_lock), event_type::key_down).has_value());
    expect(tracker.has_press_other_than(tap, caps_lock));
    tracker.erase_device(keyboard);

    expect(tracker.track(tap, a_event, event_type::key_down).has_value());
    expect(tracker.has_press_other_than(tap, caps_lock));
    expect(tracker.track(tap, a_event, event_type::key_up).has_value());
    expect(!tracker.has_press_other_than(tap, caps_lock));
    expect(tracker.track(tap, event(caps_lock), event_type::key_up).has_value());
  };

  "a disabled device only releases previously tracked presses"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    input_press_tracker tracker;
    const auto device = device_id(1);
    const auto press = tracker.track(device, a_event, event_type::key_down);
    expect(press.has_value()) << fatal;
    expect(!tracker.track(device, b_event, event_type::key_down, true));
    expect(!tracker.track(device, b_event, event_type::key_up, true));
    expect(!tracker.track(device, event(pointing_motion{}), event_type::single, true));
    expect(tracker.track(device, a_event, event_type::key_up, true) == press);
    expect(tracker.empty());
  };

  "entry"_test = [] {
    const auto press = std::make_shared<const krbn::event_queue::output_press>();
    const auto sources = std::make_shared<const std::unordered_set<krbn::device_id>>(
        std::unordered_set{krbn::device_id(1), krbn::device_id(2)});
    krbn::event_queue::entry entry1({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(100),
                                                                krbn::absolute_time_duration(10)),
        .event = a_event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
        .press_tracking = krbn::event_queue::press_tracking_data(press, sources),
    });
    auto entry2 = entry1;
    expect(entry1 == entry2);

    entry2.set_lazy(true);
    expect(entry1 != entry2);
    entry1 = entry2;
    expect(entry1 == entry2);

    krbn::event_queue::queue forwarded;
    forwarded.push_back_entry_with_event(entry1, b_event);
    const auto& replacement = forwarded.get_entries().back();
    expect(replacement.get_event() == b_event);
    expect(replacement.get_output_press_id() == press);
    expect(replacement.get_press_tracking().get_source_devices() == sources);
    expect(replacement.get_lazy());

    const auto modifier_sources = std::make_shared<const std::unordered_set<krbn::device_id>>(
        std::unordered_set{krbn::device_id(1), krbn::device_id(3)});
    const auto modifier_press = krbn::event_queue::make_accompanying_modifier_press(press, true);
    forwarded.emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event = left_shift_event,
        .press_tracking = {modifier_press, modifier_sources},
    });
    const auto& modifier = forwarded.get_entries().back();
    expect(modifier.get_output_press_id() == modifier_press);
    expect(modifier.get_associated_output_press_id() == press);
    expect(modifier.get_output_only_modifier());
    expect(modifier.get_press_tracking().get_source_devices() == modifier_sources);
  };

  "json"_test = [] {
    {
      auto expected = nlohmann::json::object({
          {"type", "momentary_switch_event"},
          {"momentary_switch_event", nlohmann::json::object({
                                         {"key_code", "a"},
                                     })},
      });
      auto json = a_event.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      auto expected = nlohmann::json::object({
          {"type", "momentary_switch_event"},
          {"momentary_switch_event", nlohmann::json::object({
                                         {"consumer_key_code", "mute"},
                                     })},
      });
      auto json = mute_event.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      auto expected = nlohmann::json::object({
          {"type", "momentary_switch_event"},
          {"momentary_switch_event", nlohmann::json::object({
                                         {"pointing_button", "button2"},
                                     })},
      });
      auto json = button2_event.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "pointing_motion";
      expected["pointing_motion"] = nlohmann::json::object();
      expected["pointing_motion"]["x"] = 1;
      expected["pointing_motion"]["y"] = 2;
      expected["pointing_motion"]["vertical_wheel"] = 3;
      expected["pointing_motion"]["horizontal_wheel"] = 4;

      krbn::pointing_motion pointing_motion;
      pointing_motion.set_x(1);
      pointing_motion.set_y(2);
      pointing_motion.set_vertical_wheel(3);
      pointing_motion.set_horizontal_wheel(4);

      auto e = krbn::event_queue::event(pointing_motion);

      auto json = e.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "caps_lock_state_changed";
      expected["caps_lock_state_changed"] = 1;
      auto json = caps_lock_state_changed_1_event.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "shell_command";
      expected["shell_command"] = "open https://pqrs.org";
      auto json = krbn::event_queue::event::make_shell_command_event("open https://pqrs.org").to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      auto user_command = nlohmann::json::object({
          {"endpoint", "/tmp/user_command_receiver.sock"},
          {"payload", nlohmann::json({"hello", "world"})},
      });
      expected["type"] = "send_user_command";
      expected["user_command"] = user_command;
      auto json = krbn::event_queue::event::make_send_user_command_event(user_command).to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "select_input_source";
      expected["input_source_specifiers"] = nlohmann::json::array();
      expected["input_source_specifiers"].push_back(nlohmann::json::object());
      expected["input_source_specifiers"].back()["language"] = "^en$";
      std::vector<pqrs::osx::input_source_selector::specifier> specifiers;
      pqrs::osx::input_source_selector::specifier s;
      s.set_language("^en$");
      specifiers.push_back(s);
      auto e = krbn::event_queue::event::make_select_input_source_event(specifiers);
      auto json = e.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "set_variable";
      expected["set_variable"] = nlohmann::json::object({
          {"name", "example1"},
          {"value", 100},
          {"type", "set"},
      });
      auto json = krbn::event_queue::event::make_set_variable_event(
                      krbn::manipulator_environment_variable_set_variable({
                          .name = "example1",
                          .value = krbn::manipulator_environment_variable_value(100),
                      }))
                      .to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "frontmost_application_changed";
      expected["frontmost_application"]["bundle_identifier"] = "com.apple.Terminal";
      expected["frontmost_application"]["file_path"] = "/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal";
      expected["frontmost_application"]["detection_source"] = "workspace";
      krbn::application application;
      application.set_bundle_identifier("com.apple.Terminal");
      application.set_file_path("/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal");
      application.set_detection_source(krbn::application::detection_source::workspace);
      auto e = krbn::event_queue::event::make_frontmost_application_changed_event(application);
      auto json = e.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "input_source_changed";
      expected["input_source_properties"]["first_language"] = "en";
      expected["input_source_properties"]["input_source_id"] = "com.apple.keylayout.US";

      pqrs::osx::input_source::properties properties;
      properties.set_first_language("en");
      properties.set_input_source_id("com.apple.keylayout.US");
      auto e = krbn::event_queue::event::make_input_source_changed_event(properties);
      auto json = e.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "system_preferences_properties_changed";
      expected["system_preferences_properties"] = nlohmann::json::object({
          {"use_fkeys_as_standard_function_keys", false},
          {"scroll_direction_is_natural", true},
      });

      pqrs::osx::system_preferences::properties properties;
      properties.set_use_fkeys_as_standard_function_keys(false);
      properties.set_scroll_direction_is_natural(true);
      auto e = krbn::event_queue::event::make_system_preferences_properties_changed_event(properties);
      auto json = e.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
    {
      nlohmann::json expected;
      expected["type"] = "device_keys_and_pointing_buttons_are_released";
      auto json = device_keys_and_pointing_buttons_are_released_event.to_json();
      expect(json == expected);
      auto event_from_json = krbn::event_queue::event::make_from_json(json);
      expect(json == event_from_json.to_json());
    }
  };

  "momentary_switch_event"_test = [] {
    expect(spacebar_event.get_if<krbn::momentary_switch_event>()->get_usage_pair() ==
           pqrs::hid::usage_pair(pqrs::hid::usage_page::keyboard_or_keypad,
                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_spacebar));

    expect(mute_event.get_if<krbn::momentary_switch_event>()->get_usage_pair() ==
           pqrs::hid::usage_pair(pqrs::hid::usage_page::consumer,
                                 pqrs::hid::usage::consumer::mute));

    expect(button2_event.get_if<krbn::momentary_switch_event>()->get_usage_pair() ==
           pqrs::hid::usage_pair(pqrs::hid::usage_page::button,
                                 pqrs::hid::usage::button::button_2));

    expect(caps_lock_state_changed_1_event.get_if<krbn::momentary_switch_event>() == nullptr);
    expect(caps_lock_state_changed_0_event.get_if<krbn::momentary_switch_event>() == nullptr);
    expect(device_keys_and_pointing_buttons_are_released_event.get_if<krbn::momentary_switch_event>() == nullptr);
  };

  "get_frontmost_application_bundle_identifier"_test = [] {
    expect(a_event.get_frontmost_application() == std::nullopt);

    {
      std::string bundle_identifier = "org.pqrs.example";
      std::string file_path = "/opt/bin/examle";
      krbn::application application;
      application.set_bundle_identifier(bundle_identifier);
      application.set_file_path(file_path);
      auto e = krbn::event_queue::event::make_frontmost_application_changed_event(application);
      expect(e.get_frontmost_application() != std::nullopt);
      expect(e.get_frontmost_application()->get_bundle_identifier() == bundle_identifier);
      expect(e.get_frontmost_application()->get_file_path() == file_path);
    }
  };

  "emplace_back_entry"_test = [] {
    // Normal order
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::left_shift) == false);

      ENQUEUE_EVENT(event_queue, 1, 200, left_shift_event, key_down);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::left_shift) == true);

      ENQUEUE_EVENT(event_queue, 1, 300, button2_event, key_down);

      expect(event_queue.get_pointing_button_manager().is_pressed(
                 pqrs::hid::usage_pair(
                     pqrs::hid::usage_page::button,
                     pqrs::hid::usage::button::button_2)) == true);

      ENQUEUE_EVENT(event_queue, 1, 400, left_shift_event, key_up);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::left_shift) == false);

      ENQUEUE_EVENT(event_queue, 1, 500, a_event, key_up);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::left_shift) == false);

      ENQUEUE_EVENT(event_queue, 1, 600, button2_event, key_up);

      expect(event_queue.get_pointing_button_manager().is_pressed(
                 pqrs::hid::usage_pair(
                     pqrs::hid::usage_page::button,
                     pqrs::hid::usage::button::button_2)) == false);

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 200, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 300, button2_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 400, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 500, a_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 600, button2_event, key_up);
      expect(event_queue.get_entries() == expected);

      expect(event_queue.get_entries()[0].get_validity() == krbn::validity::valid);
      expect(event_queue.get_entries()[0].get_lazy() == false);
    }

    // Reorder events
    {
      krbn::event_queue::queue event_queue;

      // Push `a, left_control, left_shift (key_down)` at the same time.

      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 200, spacebar_event, key_down);

      // Push `a, left_control, left_shift (key_up)` at the same time.

      ENQUEUE_EVENT(event_queue, 1, 300, left_shift_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 300, a_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 300, left_control_event, key_up);

      // Other events (not key_code) order are preserved.

      ENQUEUE_EVENT(event_queue, 1, 400, left_shift_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 400, device_keys_and_pointing_buttons_are_released_event, single);

      ENQUEUE_EVENT(event_queue, 1, 500, device_keys_and_pointing_buttons_are_released_event, single);
      ENQUEUE_EVENT(event_queue, 1, 500, left_shift_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 200, spacebar_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 300, a_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 300, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 300, left_control_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 400, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 400, device_keys_and_pointing_buttons_are_released_event, single);
      PUSH_BACK_ENTRY(expected, 1, 500, device_keys_and_pointing_buttons_are_released_event, single);
      PUSH_BACK_ENTRY(expected, 1, 500, left_shift_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, b_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, b_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, b_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, b_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, b_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, b_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_up);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, b_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, device_keys_and_pointing_buttons_are_released_event, single);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, b_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, device_keys_and_pointing_buttons_are_released_event, single);
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      // A HID report that releases left_shift and presses a.
      // QMK sends it when a key is pressed while a shifted keycode (e.g., KC_TILD) is held.
      // macOS delivers the key before the modifier.

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_up);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      // Keys released in the same report stay before the modifier key_up.

      ENQUEUE_EVENT(event_queue, 1, 100, b_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_up);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_up);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, b_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      // A report that switches from left_shift to left_control and presses a.

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_control_event, key_down);
      ENQUEUE_EVENT(event_queue, 1, 100, left_shift_event, key_up);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, left_control_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 100, left_shift_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      // Events from different devices are not reordered even if their timestamps match.

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 2, 100, left_shift_event, key_down);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      PUSH_BACK_ENTRY(expected, 2, 100, left_shift_event, key_down);
      expect(event_queue.get_entries() == expected);
    }
    {
      krbn::event_queue::queue event_queue;

      // A modifier release from another device is not moved before a key press.

      ENQUEUE_EVENT(event_queue, 1, 100, a_event, key_down);
      ENQUEUE_EVENT(event_queue, 2, 100, left_shift_event, key_up);

      event_queue.sort_events();

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, a_event, key_down);
      PUSH_BACK_ENTRY(expected, 2, 100, left_shift_event, key_up);
      expect(event_queue.get_entries() == expected);
    }
  };

  "overlapping modifier suppressions apply independently in each queue"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    const auto parent = std::make_shared<const output_press>();
    const auto press = make_accompanying_modifier_press(parent, true, true);
    const auto first = std::make_shared<const modifier_suppression>();
    const auto second = std::make_shared<const modifier_suppression>();
    entry::parameters shift{
        .device_id = device_id(1),
        .event = left_shift_event,
        .press_tracking = press,
    };
    queue upstream;
    queue downstream;
    upstream.emplace_back_entry(shift);
    downstream.push_back_entry(upstream.get_entries().back());

    shift.event_type = event_type::key_up;
    shift.press_tracking = modifier_suppression_event{.output_press_id = press, .suppression_id = first};
    upstream.emplace_back_entry(shift);
    const auto* first_suppression = upstream.get_entries().back().get_modifier_suppression();
    expect(first_suppression && first_suppression->changes_press);

    shift.press_tracking = modifier_suppression_event{.output_press_id = press, .suppression_id = second};
    upstream.emplace_back_entry(shift);
    const auto& second_suppression = upstream.get_entries().back();
    downstream.push_back_entry(second_suppression);
    const auto* upstream_transition = second_suppression.get_modifier_suppression();
    const auto* downstream_transition = downstream.get_entries().back().get_modifier_suppression();
    expect(upstream_transition && !upstream_transition->changes_press);
    expect(downstream_transition && downstream_transition->changes_press);
    expect(downstream.get_entries().back().get_output_press_id() == press);
    expect(downstream_transition && downstream_transition->suppression_id == second);

    shift.event_type = event_type::key_down;
    shift.press_tracking = modifier_suppression_event{.output_press_id = press, .suppression_id = first};
    upstream.emplace_back_entry(shift);
    expect(!upstream.get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));

    shift.press_tracking = modifier_suppression_event{.output_press_id = press, .suppression_id = second};
    upstream.emplace_back_entry(shift);
    downstream.push_back_entry(upstream.get_entries().back());
    expect(upstream.get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    expect(downstream.get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
  };

  "regular modifier suppression updates the remapped press device"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    const auto source_device = device_id(1);
    const auto output_device = device_id(2);
    const auto source = std::make_shared<const output_press>();
    const auto remapped = std::make_shared<const output_press>(source);
    const auto independent = std::make_shared<const output_press>();
    const auto suppression = std::make_shared<const modifier_suppression>();
    queue output;
    output.emplace_back_entry({
        .device_id = source_device,
        .event = left_shift_event,
        .press_tracking = independent,
    });
    entry::parameters remapped_shift{
        .device_id = output_device,
        .event = left_shift_event,
        .press_tracking = remapped,
    };
    output.emplace_back_entry(remapped_shift);

    entry::parameters change{
        .device_id = source_device,
        .event = left_shift_event,
        .event_type = event_type::key_up,
        .press_tracking = modifier_suppression_event{.output_press_id = source, .suppression_id = suppression},
    };
    output.emplace_back_entry(change);
    const auto& matching = output.get_regular_matching_modifier_flag_manager();
    const auto& hid = output.get_output_modifier_flag_manager();
    for (const auto* manager : {&matching, &hid}) {
      const auto& flags = manager->get_active_modifier_flags();
      expect(flags.size() == 1_u);
      if (flags.size() == 1) {
        expect(flags.front().get_device_id() == source_device);
        expect(flags.front().get_count() == 1_i);
      }
    }

    change.event_type = event_type::key_down;
    output.emplace_back_entry(change);
    expect(hid.active_modifier_flags_size() == 2_u);
    expect(matching.active_modifier_flags_size() == 2_u);
    change.event_type = event_type::key_up;
    output.emplace_back_entry(change);
    remapped_shift.event_type = event_type::key_up;
    output.emplace_back_entry(remapped_shift);
    change.event_type = event_type::key_down;
    output.emplace_back_entry(change);
    expect(hid.active_modifier_flags_size() == 1_u);
    expect(matching.active_modifier_flags_size() == 1_u);
  };

  "tracked modifier transitions balance only their own press"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    const auto test_press = [](bool output_only,
                               modifier_flag modifier,
                               entry::parameters down,
                               entry::parameters up) {
      queue stage;
      const auto associated = std::make_shared<const output_press>();
      const auto active = make_accompanying_modifier_press(associated, output_only);
      const auto inactive = make_accompanying_modifier_press(associated, output_only);
      const auto& hid = stage.get_output_modifier_flag_manager();
      const auto& matching = stage.get_regular_matching_modifier_flag_manager();
      down.press_tracking = active;
      stage.emplace_back_entry(down);

      up.press_tracking = inactive;
      stage.emplace_back_entry(up);
      expect(hid.is_pressed(modifier));
      expect(matching.is_pressed(modifier) == !output_only);

      stage.emplace_back_entry(down);
      expect(hid.active_modifier_flags_size() == 1_u);
      up.press_tracking = active;
      stage.emplace_back_entry(up);
      expect(hid.active_modifier_flags_size() == 0_u);
      expect(matching.active_modifier_flags_size() == 0_u);
    };
    for (const bool output_only : {false, true}) {
      test_press(output_only,
                 modifier_flag::left_shift,
                 {.event = left_shift_event},
                 {.event = left_shift_event, .event_type = event_type::key_up});
      test_press(output_only,
                 modifier_flag::caps_lock,
                 {.event = event::make_caps_lock_matching_modifier_event(true), .event_type = event_type::single},
                 {.event = event::make_caps_lock_matching_modifier_event(false), .event_type = event_type::single});
    }
  };

  "vk_none leaves sticky modifiers ready for the next key"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    queue stage;
    stage.emplace_back_entry({
        .event = event::make_sticky_modifier_event(modifier_flag::left_shift, sticky_modifier_type::on),
        .event_type = event_type::single,
    });
    const auto& hid = stage.get_output_modifier_flag_manager();
    const auto& matching = stage.get_regular_matching_modifier_flag_manager();

    stage.emplace_back_entry({.event = event(momentary_switch_event())});
    expect(hid.is_sticky_active(modifier_flag::left_shift));
    expect(matching.is_sticky_active(modifier_flag::left_shift));

    stage.emplace_back_entry({
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
    });
    expect(!hid.is_sticky_active(modifier_flag::left_shift));
    expect(!matching.is_sticky_active(modifier_flag::left_shift));
  };

  "input modifiers distinguish previously held flags from the current generated modifier"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    queue stage;
    const auto device = device_id(1);
    const auto parent = std::make_shared<const output_press>();
    const auto child = std::make_shared<const output_press>(parent);
    stage.emplace_back_entry({
        .device_id = device,
        .event = left_control_event,
    });
    stage.emplace_back_entry({
        .device_id = device,
        .event = left_shift_event,
        .press_tracking = make_accompanying_modifier_press(parent, true),
    });
    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(modifier_flag::left_option)),
        .press_tracking = make_accompanying_modifier_press(child, true),
    });

    const auto flags = stage.make_input_modifier_flags(input);
    expect(flags.for_matching == std::unordered_set{modifier_flag::left_control, modifier_flag::left_shift});
    expect(flags.output_only_for_manipulation == std::unordered_set{modifier_flag::left_shift, modifier_flag::left_option});
  };

  "press and device lifecycle flags survive JSON round trips"_test = [] {
    using namespace krbn::event_queue;

    const entry modifier({
        .event = left_shift_event,
        .event_type = krbn::event_type::key_up,
        .interrupted = true,
        .press_tracking = make_accompanying_modifier_press(std::make_shared<const output_press>(), true),
    });
    const auto decoded = entry::make_from_json(modifier.to_json());
    expect(decoded.get_output_only_modifier());
    expect(!decoded.get_output_press_id());
    expect(decoded == modifier);

    using output = event::released_device_output;
    for (const auto policy : {output::release, output::preserve}) {
      const auto notification = event::make_device_keys_and_pointing_buttons_are_released_event(policy);
      const auto json = notification.to_json();
      expect(json.contains("preserve_held_output") == (policy == output::preserve));
      expect(event::make_from_json(json) == notification);
    }

    for (const bool pending : {false, true}) {
      const auto notification = event::make_cgeventtap_fallback_secure_input_started_event(pending);
      const auto json = notification.to_json();
      expect(json.contains("has_pending_input") == pending);
      expect(event::make_from_json(json) == notification);
    }
  };

  "event tap notifications carry passive pointing input"_test = [] {
    using namespace krbn::event_queue;

    const auto button = event::make_pointing_device_event_from_event_tap_event(
        *button2_event.get_if<krbn::momentary_switch_event>());
    const auto move = event::make_pointing_device_event_from_event_tap_event();
    const auto scroll = event::make_scroll_event_from_event_tap_event();
    expect(scroll.to_json() == nlohmann::json({{"type", "scroll_event_from_event_tap"}}));
    for (const auto& notification : {button, move, scroll}) {
      expect(event::make_from_json(notification.to_json()) == notification);

      queue forwarded;
      forwarded.push_back_entry(entry({
          .event = notification,
          .event_type = krbn::event_type::key_down,
      }));
      expect(forwarded.get_entries().back().get_event() == notification);
      expect(!forwarded.get_pointing_button_manager().is_pressed(
          pqrs::hid::usage_pair(pqrs::hid::usage_page::button,
                                pqrs::hid::usage::button::button_2)));
    }
  };

  "needs_swap"_test = [] {
    krbn::event_queue::entry spacebar_down({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(100)),
        .event = spacebar_event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::entry right_shift_down({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(100)),
        .event = right_shift_event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::entry escape_down({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(200)),
        .event = escape_event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::entry spacebar_up({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(300)),
        .event = spacebar_event,
        .event_type = krbn::event_type::key_up,
        .event_integer_value = krbn::event_integer_value::value_t(0),
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::entry right_shift_up({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(300)),
        .event = right_shift_event,
        .event_type = krbn::event_type::key_up,
        .event_integer_value = krbn::event_integer_value::value_t(0),
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::entry spacebar_down_at_300({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(300)),
        .event = spacebar_event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });

    expect(krbn::event_queue::queue::needs_swap(spacebar_down, spacebar_down) == false);
    expect(krbn::event_queue::queue::needs_swap(spacebar_down, escape_down) == false);
    expect(krbn::event_queue::queue::needs_swap(escape_down, spacebar_down) == false);

    expect(krbn::event_queue::queue::needs_swap(spacebar_down, right_shift_down) == true);
    expect(krbn::event_queue::queue::needs_swap(right_shift_down, spacebar_down) == false);

    expect(krbn::event_queue::queue::needs_swap(spacebar_down, right_shift_up) == false);
    expect(krbn::event_queue::queue::needs_swap(right_shift_up, spacebar_down) == false);

    expect(krbn::event_queue::queue::needs_swap(spacebar_up, right_shift_up) == false);
    expect(krbn::event_queue::queue::needs_swap(right_shift_up, spacebar_up) == true);

    expect(krbn::event_queue::queue::needs_swap(spacebar_up, right_shift_down) == false);
    expect(krbn::event_queue::queue::needs_swap(right_shift_down, spacebar_up) == false);

    // A modifier released in the report in which a key is pressed must not apply to that key.
    expect(krbn::event_queue::queue::needs_swap(spacebar_down_at_300, right_shift_up) == true);
    expect(krbn::event_queue::queue::needs_swap(right_shift_up, spacebar_down_at_300) == false);
  };

  "increase_time_stamp_delay"_test = [] {
    {
      krbn::event_queue::queue event_queue;

      ENQUEUE_EVENT(event_queue, 1, 100, tab_event, key_down);

      event_queue.increase_time_stamp_delay(krbn::absolute_time_duration(10));

      ENQUEUE_EVENT(event_queue, 1, 200, tab_event, key_up);

      ENQUEUE_EVENT(event_queue, 1, 300, tab_event, key_down);

      ENQUEUE_EVENT(event_queue, 1, 400, tab_event, key_up);

      std::vector<krbn::event_queue::entry> expected;
      PUSH_BACK_ENTRY(expected, 1, 100, tab_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 210, tab_event, key_up);
      PUSH_BACK_ENTRY(expected, 1, 310, tab_event, key_down);
      PUSH_BACK_ENTRY(expected, 1, 410, tab_event, key_up);
      expect(event_queue.get_entries() == expected);

      while (!event_queue.empty()) {
        event_queue.erase_front_event();
      }
      expect(event_queue.get_time_stamp_delay() == krbn::absolute_time_duration(0));
    }
  };

  "caps_lock_state_changed"_test = [] {
    {
      krbn::event_queue::queue event_queue;

      // modifier_flag_manager's caps lock state will not be changed by key_down event.
      ENQUEUE_EVENT(event_queue, 1, 100, caps_lock_event, key_down);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::caps_lock) == false);

      ENQUEUE_EVENT(event_queue, 1, 100, caps_lock_state_changed_1_event, single);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::caps_lock) == true);

      // Send twice

      ENQUEUE_EVENT(event_queue, 1, 100, caps_lock_state_changed_1_event, single);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::caps_lock) == true);

      ENQUEUE_EVENT(event_queue, 1, 100, caps_lock_state_changed_0_event, single);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::caps_lock) == false);

      ENQUEUE_EVENT(event_queue, 1, 100, caps_lock_state_changed_1_event, single);

      expect(event_queue.get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::caps_lock) == true);
    }
  };

  "hash"_test = [] {
    using event = krbn::event_queue::event;
    expect(std::hash<event>{}(a_event) !=
           std::hash<event>{}(b_event));

    pqrs::osx::input_source_selector::specifier specifier1;
    specifier1.set_language("^en$");
    pqrs::osx::input_source_selector::specifier specifier2;
    specifier2.set_language("^en$");
    auto select_input_source_event1 = event::make_select_input_source_event({specifier1});
    auto select_input_source_event2 = event::make_select_input_source_event({specifier2});
    expect(select_input_source_event1 == select_input_source_event2);
    expect(std::hash<event>{}(select_input_source_event1) ==
           std::hash<event>{}(select_input_source_event2));

    auto sticky_modifier_event1 = event::make_sticky_modifier_event(
        krbn::modifier_flag::left_command,
        krbn::sticky_modifier_type::toggle);
    auto sticky_modifier_event2 = event::make_sticky_modifier_event(
        krbn::modifier_flag::left_command,
        krbn::sticky_modifier_type::toggle);
    expect(sticky_modifier_event1 == sticky_modifier_event2);
    expect(std::hash<event>{}(sticky_modifier_event1) ==
           std::hash<event>{}(sticky_modifier_event2));
  };
}
