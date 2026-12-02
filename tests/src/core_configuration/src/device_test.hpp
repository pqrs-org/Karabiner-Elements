#include "../../share/ut_helper.hpp"
#include "core_configuration/core_configuration.hpp"
#include <boost/ut.hpp>

void run_device_test() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "device.identifiers"_test = [] {
    // empty json
    {
      auto json = nlohmann::json::object();
      auto identifiers = json.get<krbn::device_identifiers>();
      expect(identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(0));
      expect(identifiers.get_product_id() == pqrs::hid::product_id::value_t(0));
      expect(identifiers.get_is_keyboard() == false);
      expect(identifiers.get_is_pointing_device() == false);
    }

    // load values from json
    {
      nlohmann::json json({
          {"vendor_id", 1234},
          {"product_id", 5678},
          {"device_address", "ec-ba-73-21-e6-f5"},
          {"is_keyboard", true},
          {"is_pointing_device", true},
      });
      auto identifiers = json.get<krbn::device_identifiers>();
      expect(identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(1234));
      expect(identifiers.get_product_id() == pqrs::hid::product_id::value_t(5678));
      expect(identifiers.get_device_address() == "ec-ba-73-21-e6-f5");
      expect(identifiers.get_is_keyboard() == true);
      expect(identifiers.get_is_pointing_device() == true);
    }

    // construct with vendor_id, product_id, ...
    {
      krbn::device_identifiers identifiers({
          .vendor_id = pqrs::hid::vendor_id::value_t(1234),
          .product_id = pqrs::hid::product_id::value_t(5678),
          .location_id = krbn::location_id(123456),
          .is_keyboard = true,
          .device_address = "ec-ba-73-21-e6-f5", // ignored
      });
      expect(identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(1234));
      expect(identifiers.get_product_id() == pqrs::hid::product_id::value_t(5678));
      expect(identifiers.get_device_address() == "");
      expect(identifiers.get_location_id() == krbn::location_id(0));
      expect(identifiers.get_is_keyboard() == true);
      expect(identifiers.get_is_pointing_device() == false);
    }

    // construct with additional identifier fields
    {
      krbn::device_identifiers identifiers({
          .vendor_id = pqrs::hid::vendor_id::value_t(1234),
          .product_id = pqrs::hid::product_id::value_t(5678),
          .location_id = krbn::location_id(123456),
          .is_keyboard = true,
          .device_address = "ec-ba-73-21-e6-f5",
          .serial_number = "serial",
          .transport = "Bluetooth Low Energy",
          .additional_device_identifier_fields = {"device_address", "location_id", "serial_number", "transport"},
      });
      expect(identifiers.get_device_address() == "ec-ba-73-21-e6-f5");
      expect(identifiers.get_location_id() == krbn::location_id(123456));
      expect(identifiers.get_serial_number() == "serial");
      expect(identifiers.get_transport() == "Bluetooth Low Energy");

      auto json = identifiers.to_normalized_json();
      expect(json.at("device_address") == "ec-ba-73-21-e6-f5");
      expect(json.at("location_id") == 123456);
      expect(json.at("serial_number") == "serial");
      expect(json.at("transport") == "Bluetooth Low Energy");
    }
    {
      krbn::device_identifiers identifiers({
          .is_keyboard = true,
          .device_address = "ec-ba-73-21-e6-f5",
      });
      expect(identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(0));
      expect(identifiers.get_product_id() == pqrs::hid::product_id::value_t(0));
      expect(identifiers.get_device_address() == "ec-ba-73-21-e6-f5");
      expect(identifiers.get_is_keyboard() == true);
      expect(identifiers.get_is_pointing_device() == false);
    }

    {
      krbn::device_identifiers identifiers({
          .vendor_id = pqrs::hid::vendor_id::value_t(4321),
          .product_id = pqrs::hid::product_id::value_t(8765),
          .is_pointing_device = true,
      });
      expect(identifiers.get_vendor_id() == pqrs::hid::vendor_id::value_t(4321));
      expect(identifiers.get_product_id() == pqrs::hid::product_id::value_t(8765));
      expect(identifiers.get_device_address() == "");
      expect(identifiers.get_is_keyboard() == false);
      expect(identifiers.get_is_pointing_device() == true);
    }
  };

  "device.identifiers.to_json"_test = [] {
    {
      auto json = nlohmann::json::object();
      auto identifiers = json.get<krbn::device_identifiers>();
      expect(json == nlohmann::json(identifiers)) << UT_SHOW_LINE;
    }
    {
      nlohmann::json json({
          {"is_pointing_device", true},
          {"dummy", {{"keep_me", true}}},
      });
      auto identifiers = json.get<krbn::device_identifiers>();
      nlohmann::json expected({
          {"dummy", {{"keep_me", true}}},
          {"is_pointing_device", true},
      });
      expect(nlohmann::json(identifiers) == expected) << UT_SHOW_LINE;
    }
  };

  "device.find_default_value"_test = [] {
    auto json = nlohmann::json::object();
    krbn::core_configuration::details::device device(json,
                                                     krbn::core_configuration::error_handling::strict);
    expect(0.1_d == device.find_default_value(
                        device.get_game_pad_xy_stick_deadzone()));
    expect(0.02_d == device.find_default_value(
                         device.get_game_pad_xy_stick_delta_magnitude_detection_threshold()));
    expect(1.0_d == device.find_default_value(
                        device.get_game_pad_xy_stick_continued_movement_absolute_magnitude_threshold()));
    expect(20_i == device.find_default_value(
                       device.get_game_pad_xy_stick_continued_movement_interval_milliseconds()));
    expect(0.1_d == device.find_default_value(
                        device.get_game_pad_wheels_stick_deadzone()));
    expect(0.02_d == device.find_default_value(
                         device.get_game_pad_wheels_stick_delta_magnitude_detection_threshold()));
    expect(1.0_d == device.find_default_value(
                        device.get_game_pad_wheels_stick_continued_movement_absolute_magnitude_threshold()));
    expect(10_i == device.find_default_value(
                       device.get_game_pad_wheels_stick_continued_movement_interval_milliseconds()));
  };

  "device"_test = [] {
    // empty json
    {
      auto json = nlohmann::json::object();
      krbn::core_configuration::details::device device(json,
                                                       krbn::core_configuration::error_handling::strict);
      expect(pqrs::hid::vendor_id::value_t(0) == device.get_identifiers().get_vendor_id());
      expect(pqrs::hid::product_id::value_t(0) == device.get_identifiers().get_product_id());
      expect("" == device.get_identifiers().get_device_address());
      expect(false == device.get_identifiers().get_is_keyboard());
      expect(false == device.get_identifiers().get_is_pointing_device());
      expect(false == device.get_ignore());
      expect(false == device.get_manipulate_caps_lock_led());
      expect(false == device.get_swap_grave_accent_and_non_us_backslash());
      expect(false == device.get_treat_as_built_in_keyboard());
      expect(false == device.get_disable_built_in_keyboard_if_exists());
      {
        auto& v = device.get_pointing_motion_xy_multiplier();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_pointing_motion_wheels_multiplier();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_xy_stick_deadzone();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_xy_stick_delta_magnitude_detection_threshold();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_xy_stick_continued_movement_absolute_magnitude_threshold();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_xy_stick_continued_movement_interval_milliseconds();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_wheels_stick_deadzone();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_wheels_stick_delta_magnitude_detection_threshold();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_wheels_stick_continued_movement_absolute_magnitude_threshold();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_wheels_stick_continued_movement_interval_milliseconds();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_stick_x_formula();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_stick_y_formula();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_stick_vertical_wheel_formula();
        expect(device.find_default_value(v) == v);
      }
      {
        auto& v = device.get_game_pad_stick_horizontal_wheel_formula();
        expect(device.find_default_value(v) == v);
      }
    }

    // load values from json
    {
      nlohmann::json json({
          {"identifiers", {
                              {"vendor_id", 1234},
                              {"product_id", 5678},
                              {"device_address", "ec-ba-73-21-e6-f5"},
                              {"is_keyboard", true},
                              {"is_pointing_device", true},
                          }},
          {"disable_built_in_keyboard_if_exists", true},
          {"ignore", true},
          {"manipulate_caps_lock_led", false},
          {"swap_grave_accent_and_non_us_backslash", true},
          {"treat_as_built_in_keyboard", false},
          {"pointing_motion_xy_multiplier", 2.0},
          {"pointing_motion_wheels_multiplier", 0.5},
          {"game_pad_xy_stick_deadzone", 0.2},
          {"game_pad_xy_stick_delta_magnitude_detection_threshold", 0.1},
          {"game_pad_xy_stick_continued_movement_absolute_magnitude_threshold", 0.5},
          {"game_pad_xy_stick_continued_movement_interval_milliseconds", 15},
          // string
          {"game_pad_stick_x_formula", "cos(radian) * acceleration * 127"},
          // array of string
          {"game_pad_stick_y_formula", nlohmann::json::array({
                                           "if (acceleration < 0.5,",
                                           "  cos(radian) * acceleration * 127 * 0.5,",
                                           "  cos(radian) * acceleration * 127",
                                           ")",
                                       })},
      });
      krbn::core_configuration::details::device device(json,
                                                       krbn::core_configuration::error_handling::strict);
      expect(device.get_identifiers().get_vendor_id() == pqrs::hid::vendor_id::value_t(1234));
      expect(device.get_identifiers().get_product_id() == pqrs::hid::product_id::value_t(5678));
      expect(device.get_identifiers().get_device_address() == "ec-ba-73-21-e6-f5");
      expect(device.get_identifiers().get_is_keyboard() == true);
      expect(device.get_identifiers().get_is_pointing_device() == true);
      expect(device.get_ignore() == true);
      expect(device.get_manipulate_caps_lock_led() == false);
      expect(device.get_swap_grave_accent_and_non_us_backslash() == true);
      expect(device.get_treat_as_built_in_keyboard() == false);
      expect(device.get_disable_built_in_keyboard_if_exists() == true);
      expect(device.get_pointing_motion_xy_multiplier() == 2.0);
      expect(device.get_pointing_motion_wheels_multiplier() == 0.5);
      expect(device.get_game_pad_xy_stick_deadzone() == 0.2);
      expect(device.get_game_pad_xy_stick_delta_magnitude_detection_threshold() == 0.1);
      expect(device.get_game_pad_xy_stick_continued_movement_absolute_magnitude_threshold() == 0.5);
      expect(device.get_game_pad_xy_stick_continued_movement_interval_milliseconds() == 15);
      expect(device.get_game_pad_stick_x_formula() == "cos(radian) * acceleration * 127");
      expect(device.get_game_pad_stick_y_formula() == "if (acceleration < 0.5,\n"
                                                      "  cos(radian) * acceleration * 127 * 0.5,\n"
                                                      "  cos(radian) * acceleration * 127\n"
                                                      ")");
    }

    // Coordinate between settings
    {
      nlohmann::json json({
          {"identifiers", {
                              {"vendor_id", 1234},
                              {"product_id", 5678},
                              {"is_pointing_device", true},
                          }},
          {"treat_as_built_in_keyboard", true},
          {"disable_built_in_keyboard_if_exists", true},
      });
      {
        // disable_built_in_keyboard_if_exists will be false when treat_as_built_in_keyboard is true.

        krbn::core_configuration::details::device device(json,
                                                         krbn::core_configuration::error_handling::strict);
        expect(device.get_treat_as_built_in_keyboard() == true);
        expect(device.get_disable_built_in_keyboard_if_exists() == false);

        // disable_built_in_keyboard_if_exists will be false even set true.

        device.set_disable_built_in_keyboard_if_exists(true); // ignored
        expect(device.get_disable_built_in_keyboard_if_exists() == false);

        // If treat_as_built_in_keyboard is false, disable_built_in_keyboard_if_exists can be true.

        device.set_treat_as_built_in_keyboard(false);
        expect(device.get_treat_as_built_in_keyboard() == false);
        expect(device.get_disable_built_in_keyboard_if_exists() == false);

        device.set_disable_built_in_keyboard_if_exists(true);
        expect(device.get_disable_built_in_keyboard_if_exists() == true);

        // disable_built_in_keyboard_if_exists will be false if treat_as_built_in_keyboard is set true

        device.set_treat_as_built_in_keyboard(true);
        expect(device.get_treat_as_built_in_keyboard() == true);
        expect(device.get_disable_built_in_keyboard_if_exists() == false);
      }
    }
  };

  "device.to_json"_test = [] {
    {
      auto json = nlohmann::json::object();
      krbn::core_configuration::details::device empty_device(json,
                                                             krbn::core_configuration::error_handling::strict);
      expect(json == empty_device.to_json()) << UT_SHOW_LINE;
    }

    {
      nlohmann::json json({
          {"dummy", {{"keep_me", true}}},
          {"identifiers", {
                              {
                                  "is_keyboard",
                                  true,
                              },
                              {
                                  "dummy",
                                  {{"keep_me", true}},
                              },
                          }},
          {"ignore", true},
          {"manipulate_caps_lock_led", false},
          {"swap_grave_accent_and_non_us_backslash", true},
          {"treat_as_built_in_keyboard", true},
          {"pointing_motion_xy_multiplier", 2.0},
          {"pointing_motion_wheels_multiplier", 0.5},
          {"mouse_discard_horizontal_wheel", true},
          {"mouse_discard_vertical_wheel", true},
          {"mouse_discard_x", true},
          {"mouse_discard_y", true},
          {"mouse_flip_horizontal_wheel", true},
          {"mouse_flip_vertical_wheel", true},
          {"mouse_flip_x", true},
          {"mouse_flip_y", true},
          {"mouse_swap_wheels", true},
          {"mouse_swap_xy", true},
          {"game_pad_swap_sticks", true},
          {"game_pad_xy_stick_deadzone", 0.2},
          {"game_pad_xy_stick_delta_magnitude_detection_threshold", 0.1},
          {"game_pad_xy_stick_continued_movement_absolute_magnitude_threshold", 0.5},
          {"game_pad_xy_stick_continued_movement_interval_milliseconds", 10},
          {"game_pad_wheels_stick_continued_movement_absolute_magnitude_threshold", 0.08},
          {"game_pad_wheels_stick_continued_movement_interval_milliseconds", 40},
          {"game_pad_stick_x_formula", "cos(radian) * acceleration * 127"},
          {"game_pad_stick_y_formula", nlohmann::json::array({
                                           "var a := acceleration ^ 2;",
                                           "sin(radian) * a * 127",
                                       })},
          {"game_pad_stick_vertical_wheel_formula", "sgn(sin(radian))"},
          {"game_pad_stick_horizontal_wheel_formula", "sgn(cos(radian))"},
      });
      krbn::core_configuration::details::device device(json,
                                                       krbn::core_configuration::error_handling::strict,
                                                       [](const auto&) {
                                                         return krbn::core_configuration::details::device::default_values{
                                                             .ignore = false,
                                                             .manipulate_caps_lock_led = true,
                                                         };
                                                       });
      nlohmann::json expected({
          {"dummy", {{"keep_me", true}}},
          {"identifiers", {
                              {
                                  "dummy",
                                  {{"keep_me", true}},
                              },
                              {
                                  "is_keyboard",
                                  true,
                              },
                          }},
          {"ignore", true},
          {"game_pad_swap_sticks", true},
          {"game_pad_xy_stick_deadzone", 0.2},
          {"game_pad_xy_stick_delta_magnitude_detection_threshold", 0.1},
          {"game_pad_xy_stick_continued_movement_absolute_magnitude_threshold", 0.5},
          {"game_pad_xy_stick_continued_movement_interval_milliseconds", 10},
          {"game_pad_wheels_stick_continued_movement_absolute_magnitude_threshold", 0.08},
          {"game_pad_wheels_stick_continued_movement_interval_milliseconds", 40},
          {"game_pad_stick_x_formula", "cos(radian) * acceleration * 127"},
          {"game_pad_stick_y_formula", nlohmann::json::array({
                                           "var a := acceleration ^ 2;",
                                           "sin(radian) * a * 127",
                                       })},
          {"game_pad_stick_vertical_wheel_formula", "sgn(sin(radian))"},
          {"game_pad_stick_horizontal_wheel_formula", "sgn(cos(radian))"},
          {"manipulate_caps_lock_led", false},
          {"mouse_discard_horizontal_wheel", true},
          {"mouse_discard_vertical_wheel", true},
          {"mouse_discard_x", true},
          {"mouse_discard_y", true},
          {"mouse_flip_horizontal_wheel", true},
          {"mouse_flip_vertical_wheel", true},
          {"mouse_flip_x", true},
          {"mouse_flip_y", true},
          {"mouse_swap_wheels", true},
          {"mouse_swap_xy", true},
          {"pointing_motion_xy_multiplier", 2.0},
          {"pointing_motion_wheels_multiplier", 0.5},
          {"swap_grave_accent_and_non_us_backslash", true},
          {"treat_as_built_in_keyboard", true},
      });
      expect(device.to_json() == expected) << UT_SHOW_LINE;
    }
  };

  "device.validate_stick_formula"_test = [] {
    expect(krbn::core_configuration::details::device::validate_stick_formula("cos(radian) * delta_magnitude"));
    expect(!krbn::core_configuration::details::device::validate_stick_formula("cos("));
  };

  "device ignores invalid modifications in loose mode"_test = [] {
    using krbn::core_configuration::details::device;
    using krbn::core_configuration::error_handling;

    for (const auto& key : {
             "simple_modifications",
             "fn_function_keys",
         }) {
      device d(nlohmann::json({{key, nullptr}}),
               error_handling::loose);
      expect(!d.to_json().contains(key));
    }
  };

  "device.logitech_hidpp"_test = [] {
    using krbn::core_configuration::details::device;
    using krbn::core_configuration::error_handling;

    // Absent by default
    {
      device d(nlohmann::json::object(), error_handling::strict);
      expect(!d.get_logitech_hidpp());
      expect(!d.to_json().contains("logitech_hidpp"));
    }

    // Empty settings are accepted and omitted from the normalized JSON.
    for (const auto& logitech_hidpp : {
             nlohmann::json::object(),
             nlohmann::json({{"enabled", false}}),
             nlohmann::json({{"buttons", nlohmann::json::array()}}),
             nlohmann::json({{"enabled", false}, {"buttons", nlohmann::json::array()}}),
         }) {
      device d(nlohmann::json({{"logitech_hidpp", logitech_hidpp}}),
               error_handling::strict);
      expect(d.get_logitech_hidpp().has_value());
      expect(!d.get_logitech_hidpp()->get_enabled());
      expect(d.get_logitech_hidpp()->get_buttons().empty());
      expect(!d.to_json().contains("logitech_hidpp"));
    }

    // Opt-in enabled without buttons is preserved in JSON for discovery.
    {
      nlohmann::json json({
          {"logitech_hidpp", {{"enabled", true}}},
      });
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp().has_value());
      expect(d.get_logitech_hidpp()->get_enabled());
      expect(d.get_logitech_hidpp()->get_buttons().empty());
      expect(d.to_json().at("logitech_hidpp") == nlohmann::json({{"enabled", true}}));
    }

    // Disabled with preserved buttons keeps enabled: false and buttons.
    {
      nlohmann::json json({
          {"logitech_hidpp",
           {
               {"enabled", false},
               {"buttons",
                {
                    {
                        {"control_id", 82},
                        {"enabled", true},
                        {"to", {{{"key_code", "a"}}}},
                    },
                }},
           }},
      });
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp().has_value());
      expect(!d.get_logitech_hidpp()->get_enabled());
      expect(d.to_json().at("logitech_hidpp") == json.at("logitech_hidpp"));
    }

    // Unknown keys are ignored semantically and preserved for forward compatibility.
    {
      nlohmann::json json({
          {"logitech_hidpp",
           {
               {"buttons",
                {
                    {
                        {"control_id", 196},
                        {"to", {{{"key_code", "a"}}}},
                        {"unknown", true},
                    },
                }},
               {"unknown", true},
           }},
      });
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp()->is_enabled(196));
      expect(d.to_json().at("logitech_hidpp").at("unknown") == true);
      expect(d.to_json().at("logitech_hidpp").at("buttons").at(0).at("unknown") == true);
    }

    // Load and save
    {
      nlohmann::json json({
          {"identifiers", {{"vendor_id", 1133}, {"product_id", 45111}, {"is_pointing_device", true}}},
          {"logitech_hidpp",
           {{"buttons",
             {
                 {
                     {"control_id", 196},
                     {"enabled", false},
                     {"to", {{{"key_code", "right_control"}}}},
                 },
                 {
                     {"control_id", 82},
                     {"enabled", true},
                     {"to", {{{"pointing_button", "button4"}}}},
                 },
             }}}},
      });
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp().has_value());
      expect(d.get_logitech_hidpp()->get_enabled());
      expect(d.get_logitech_hidpp()->get_enabled_control_ids() == std::vector<uint16_t>({82}));
      expect(d.get_logitech_hidpp()->is_enabled(82));
      expect(!d.get_logitech_hidpp()->is_enabled(196));
      json["logitech_hidpp"]["enabled"] = true;
      std::ranges::reverse(json["logitech_hidpp"]["buttons"]);
      expect(json == d.to_json()) << UT_SHOW_LINE;

      using button = krbn::core_configuration::details::logitech_hidpp::button;
      expect(*d.get_logitech_hidpp() == krbn::core_configuration::details::logitech_hidpp(std::vector<button>{
                                            {
                                                .control_id = 82,
                                                .to = {{{"pointing_button", "button4"}}},
                                            },
                                            {
                                                .control_id = 196,
                                                .to = {{{"key_code", "right_control"}}},
                                                .enabled = false,
                                            },
                                        }));
    }

    // Range
    {
      nlohmann::json json = {
          {"logitech_hidpp",
           {{"buttons",
             {
                 {
                     {"control_id", 1},
                     {"to", {{{"key_code", "a"}}}},
                 },
                 {
                     {"control_id", 65535},
                     {"to", {{{"key_code", "b"}}}},
                 },
             }}}},
      };
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp()->get_enabled_control_ids() == std::vector<uint16_t>({1, 65535}));
    }

    // An empty `to` diverts and discards the button input.
    {
      nlohmann::json json = {
          {"logitech_hidpp",
           {{"buttons",
             {
                 {
                     {"control_id", 196},
                     {"to", nlohmann::json::array()},
                 },
             }}}},
      };
      device d(json, error_handling::strict);
      expect(d.get_logitech_hidpp()->is_enabled(196));
      expect(d.to_json().at("logitech_hidpp") == nlohmann::json({
                                                     {"enabled", true},
                                                     {"buttons",
                                                      {
                                                          {
                                                              {"control_id", 196},
                                                              {"enabled", true},
                                                              {"to", nlohmann::json::array()},
                                                          },
                                                      }},
                                                 }));
    }

    // The first entry wins if control IDs are duplicated.
    {
      nlohmann::json json = {
          {"logitech_hidpp",
           {{"buttons",
             {
                 {
                     {"control_id", 196},
                     {"enabled", false},
                     {"to", {{{"key_code", "a"}}}},
                 },
                 {
                     {"control_id", 196},
                     {"enabled", true},
                     {"to", {{{"key_code", "b"}}}},
                 },
             }}}},
      };
      device d(json, error_handling::strict);
      const auto& buttons = d.get_logitech_hidpp()->get_buttons();
      expect(buttons.size() == 1);
      expect(buttons[0].to == nlohmann::json({{{"key_code", "a"}}}));
      expect(!buttons[0].enabled);
    }

    // A valid button before an invalid one is not partially applied in loose mode.
    {
      nlohmann::json json({
          {"logitech_hidpp",
           {{"buttons",
             {
                 {
                     {"control_id", 82},
                     {"to", {{{"key_code", "a"}}}},
                 },
                 {
                     {"control_id", 196},
                 },
             }}}},
      });
      device d(json, error_handling::loose);
      expect(!d.get_logitech_hidpp());
      expect(!d.to_json().contains("logitech_hidpp"));
    }
  };
}
