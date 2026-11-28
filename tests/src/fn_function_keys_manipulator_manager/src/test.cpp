#include "../../../src/apps/CoreService/include/core_service/daemon/device_grabber_details/fn_function_keys_manipulator_manager.hpp"
#include "manipulator/manipulator_managers_connector.hpp"
#include "manipulator/manipulators/post_event_to_virtual_devices/post_event_to_virtual_devices.hpp"
#include <boost/ut.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::string_literals;
  using namespace std::literals::string_view_literals;

  "fn_function_keys_manipulator_manager"_test = [] {
    auto device_id_1 = krbn::device_id(1);
    auto state_original = krbn::event_queue::state::original;
    auto state_virtual = krbn::event_queue::state::virtual_event;

    auto b = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                   pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
    auto f1 = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_f1));
    auto f2 = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_f2));
    auto f3 = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_f3));
    auto fn = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::apple_vendor_top_case,
                                                                    pqrs::hid::usage::apple_vendor_top_case::keyboard_fn));
    auto mission_control = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::apple_vendor_keyboard,
                                                                                 pqrs::hid::usage::apple_vendor_keyboard::expose_all));
    auto spacebar = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                          pqrs::hid::usage::keyboard_or_keypad::keyboard_spacebar));
    auto released_event = krbn::event_queue::event::make_device_keys_and_pointing_buttons_are_released_event();

    auto manager = std::make_shared<krbn::core_service::daemon::device_grabber_details::fn_function_keys_manipulator_manager>();

    auto notification_message_manager = std::make_shared<krbn::notification_message_manager>();
    auto caps_lock_led_override_manager = std::make_shared<krbn::caps_lock_led_override_manager>();
    auto post_event_to_virtual_devices_manipulator = std::make_shared<krbn::manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices>(
        std::weak_ptr<krbn::console_user_server_peer>(),
        notification_message_manager,
        caps_lock_led_override_manager);
    auto post_event_to_virtual_devices_manipulator_manager = std::make_shared<krbn::manipulator::manipulator_manager>();
    post_event_to_virtual_devices_manipulator_manager->push_back_manipulator(post_event_to_virtual_devices_manipulator);

    auto core_configuration = std::make_shared<krbn::core_configuration::core_configuration>();
    auto fn_function_keys = core_configuration->get_selected_profile().get_fn_function_keys();

    // To media keys
    fn_function_keys->replace_pair(0,
                                   R"( { "key_code": "f1" } )",
                                   R"( [ { "apple_vendor_keyboard_key_code" : "mission_control" } ] )");

    // To function keys
    fn_function_keys->replace_pair(1,
                                   R"( { "key_code": "f2" } )",
                                   R"( [ { "key_code" : "f3" } ] )");

    // To standard keys
    fn_function_keys->replace_pair(2,
                                   R"( { "key_code": "f3" } )",
                                   R"( [ { "key_code" : "spacebar" } ] )");

    //
    // input events
    //

    auto input_event_queue = std::make_shared<krbn::event_queue::queue>();
    auto t = krbn::absolute_time_point(1);

    auto emplace_back_entry = [&](const krbn::event_queue::event& event,
                                  krbn::event_type event_type,
                                  std::optional<krbn::event_integer_value::value_t> event_integer_value,
                                  krbn::event_queue::state state) {
      input_event_queue->emplace_back_entry({
          .device_id = device_id_1,
          .event_time_stamp = krbn::event_queue::event_time_stamp(t),
          .event = event,
          .event_type = event_type,
          .event_integer_value = event_integer_value,
          .original_event = event,
          .state = state,
      });
    };

    // f1 key_down
    emplace_back_entry(f1,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // f1 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f1,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(released_event,
                       krbn::event_type::single,
                       std::nullopt,
                       state_virtual);

    // f2 key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f2,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // Press and release b while f2 is still held.
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(b,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(b,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // f2 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    const auto f2_key_up_time = t;
    emplace_back_entry(f2,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // f3 key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f3,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // f3 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f3,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // fn key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(fn,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // fn+f1 key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f1,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // fn+f1 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f1,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // fn+f2 key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f2,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // fn+f2 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f2,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // fn+f3 key_down
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f3,
                       krbn::event_type::key_down,
                       krbn::event_integer_value::value_t(1),
                       state_original);

    // fn+f3 key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(f3,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    // fn key_up
    t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
    emplace_back_entry(fn,
                       krbn::event_type::key_up,
                       krbn::event_integer_value::value_t(0),
                       state_original);

    //
    // use_fkeys_as_standard_function_keys: false
    // (f1 -> mission_control, fn+f1 -> f1)
    //

    {
      pqrs::osx::system_preferences::properties properties;
      properties.set_use_fkeys_as_standard_function_keys(false);

      manager->update(core_configuration->get_selected_profile(), properties);

      auto input_event_queue_copy = std::make_shared<krbn::event_queue::queue>();
      auto complex_modifications_output_queue = std::make_shared<krbn::event_queue::queue>();
      auto intermediate_event_queue = std::make_shared<krbn::event_queue::queue>();
      auto output_event_queue = std::make_shared<krbn::event_queue::queue>();
      auto complex_modifications_manager = std::make_shared<krbn::manipulator::manipulator_manager>();

      auto connector = std::make_shared<krbn::manipulator::manipulator_managers_connector>();
      connector->emplace_back_connection(complex_modifications_manager,
                                         input_event_queue_copy,
                                         complex_modifications_output_queue);
      connector->emplace_back_connection(pqrs::make_weak(manager->get_manipulator_manager()),
                                         intermediate_event_queue);
      connector->emplace_back_connection(post_event_to_virtual_devices_manipulator_manager,
                                         output_event_queue);

      //
      // manipulate
      //

      for (const auto& e : input_event_queue->get_entries()) {
        input_event_queue_copy->push_back_entry(e);
        connector->manipulate(e.get_event_time_stamp().get_time_stamp(),
                              core_configuration);
        if (e.get_event() == b && e.get_event_type() == krbn::event_type::key_down) {
          expect(output_event_queue->get_output_modifier_flag_manager().is_pressed(krbn::modifier_flag::fn));
          expect(!output_event_queue->make_modifier_flags_for_matching(e).contains(krbn::modifier_flag::fn));
        }
        if (e.get_event_time_stamp().get_time_stamp() == f2_key_up_time) {
          // Both f3 and fn release reports must be queued before another input arrives.
          expect(post_event_to_virtual_devices_manipulator->get_queue().get_events().size() == 8_u);
        }
      }

      auto events = nlohmann::json(post_event_to_virtual_devices_manipulator->get_queue().get_events());
      // std::cout << events << std::endl;

      // f1 -> mission_control
      auto index = 0;
      expect("apple_vendor_keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_keyboard_key_code": "mission_control" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("apple_vendor_keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // f2 -> f3
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_top_case_key_code": "keyboard_fn" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }] )"_json == events[index][events[index]["type"]]["keys"]);

      // b goes down and up while both f3 and the injected fn are held.
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }, { "key_code": "b" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // f3 -> spacebar
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "spacebar" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn key_down
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_top_case_key_code": "keyboard_fn" }] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f1 -> fn+f1
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f1" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f2 -> fn+f2
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f2" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f3 -> fn+f3
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn key_up
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // check size
      expect(index + 1 == events.size());

      // cleanup
      post_event_to_virtual_devices_manipulator->clear_queue();

      // The internal fn+f2 -> fn+f2 rule must carry optional modifiers
      // generated by the complex modification for the same physical key.
      auto rule = R"({
        "type": "basic",
        "from": { "key_code": "z" },
        "to": [{ "key_code": "f2", "modifiers": ["fn", "left_control"] }]
      })"_json;
      complex_modifications_manager->push_back_manipulator(
          std::make_shared<krbn::manipulator::manipulators::basic::basic>(
              rule,
              std::make_shared<krbn::core_configuration::details::complex_modifications_parameters>()));

      auto z = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                     pqrs::hid::usage::keyboard_or_keypad::keyboard_z));
      auto manipulate_key = [&](const krbn::event_queue::event& event, krbn::event_type event_type) {
        t += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(100));
        input_event_queue_copy->emplace_back_entry({
            .device_id = device_id_1,
            .event_time_stamp = krbn::event_queue::event_time_stamp(t),
            .event = event,
            .event_type = event_type,
            .event_integer_value = krbn::event_integer_value::value_t(event_type == krbn::event_type::key_down ? 1 : 0),
            .original_event = event,
            .state = state_original,
        });
        connector->manipulate(t, core_configuration);
      };

      auto last_keyboard_report = [&] {
        auto reports = nlohmann::json(post_event_to_virtual_devices_manipulator->get_queue().get_events());
        return reports.empty() ? nlohmann::json() : reports.back().value("keyboard_input", nlohmann::json());
      };

      const auto& modifiers = output_event_queue->get_output_modifier_flag_manager();
      manipulate_key(z, krbn::event_type::key_down);
      expect(modifiers.is_pressed(krbn::modifier_flag::fn));
      expect(last_keyboard_report() == R"({ "keys": [{ "key_code": "f2" }], "modifiers": ["left_control"] })"_json);

      manipulate_key(z, krbn::event_type::key_up);
      expect(last_keyboard_report() == R"({ "keys": [], "modifiers": ["left_control"] })"_json);
      expect(!modifiers.is_pressed(krbn::modifier_flag::left_control));
      expect(!modifiers.is_pressed(krbn::modifier_flag::fn));

      manipulate_key(z, krbn::event_type::key_down);
      manipulate_key(b, krbn::event_type::key_down);
      expect(last_keyboard_report() == R"({ "keys": [{ "key_code": "f2" }, { "key_code": "b" }], "modifiers": [] })"_json);
      manipulate_key(b, krbn::event_type::key_up);
      manipulate_key(z, krbn::event_type::key_up);
      expect(!modifiers.is_pressed(krbn::modifier_flag::left_control));
      expect(!modifiers.is_pressed(krbn::modifier_flag::fn));

      post_event_to_virtual_devices_manipulator->clear_queue();
    }

    //
    // use_fkeys_as_standard_function_keys: true
    // (f1 -> f1, fn+f1 -> mission_control)
    //

    {
      pqrs::osx::system_preferences::properties properties;
      properties.set_use_fkeys_as_standard_function_keys(true);

      manager->update(core_configuration->get_selected_profile(), properties);

      auto input_event_queue_copy = std::make_shared<krbn::event_queue::queue>();
      auto intermediate_event_queue = std::make_shared<krbn::event_queue::queue>();
      auto output_event_queue = std::make_shared<krbn::event_queue::queue>();

      auto connector = std::make_shared<krbn::manipulator::manipulator_managers_connector>();
      connector->emplace_back_connection(pqrs::make_weak(manager->get_manipulator_manager()),
                                         input_event_queue_copy,
                                         intermediate_event_queue);
      connector->emplace_back_connection(post_event_to_virtual_devices_manipulator_manager,
                                         output_event_queue);

      //
      // manipulate
      //

      for (const auto& e : input_event_queue->get_entries()) {
        input_event_queue_copy->push_back_entry(e);
        connector->manipulate(e.get_event_time_stamp().get_time_stamp(),
                              core_configuration);
      }

      auto events = nlohmann::json(post_event_to_virtual_devices_manipulator->get_queue().get_events());
      std::cout << events << std::endl;

      // f1 -> f1
      auto index = 0;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f1" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // f2 -> f2
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f2" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f2" }, { "key_code": "b" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f2" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // f3 -> f3
      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn key_down
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_top_case_key_code": "keyboard_fn" }] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f1 -> fn+mission_control
      ++index;
      expect("apple_vendor_keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_keyboard_key_code": "mission_control" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("apple_vendor_keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f2 -> f3
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "f3" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn+f3 -> fn+spacebar
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "apple_vendor_top_case_key_code": "keyboard_fn" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [{ "key_code": "spacebar" }] )"_json == events[index][events[index]["type"]]["keys"]);

      ++index;
      expect("keyboard_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // fn key_up
      ++index;
      expect("apple_vendor_top_case_input"sv == events[index]["type"].get<std::string>());
      expect(R"( [] )"_json == events[index][events[index]["type"]]["keys"]);

      // check size
      expect(index + 1 == events.size());

      // cleanup
      post_event_to_virtual_devices_manipulator->clear_queue();
    }
  };

  return 0;
}
