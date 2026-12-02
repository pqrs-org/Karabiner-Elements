#include "../../share/json_helper.hpp"
#include "../../share/manipulator_helper.hpp"
#include "dispatcher_utility.hpp"
#include "led_override_manager.hpp"
#include "manipulator/manipulators/post_event_to_virtual_devices/post_event_to_virtual_devices.hpp"
#include "run_loop_thread_utility.hpp"
#include <boost/ut.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  auto scoped_dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
  auto scoped_run_loop_thread_manager = krbn::run_loop_thread_utility::initialize_scoped_run_loop_thread_manager(
      pqrs::cf::run_loop_thread::failure_policy::abort);

  "actual examples"_test = [] {
    auto helper = std::make_unique<krbn::unit_testing::manipulator_helper>();

    helper->run_tests(krbn::unit_testing::json_helper::load_jsonc("json/tests.json"));

    helper = nullptr;
  };

  "scroll conditions are evaluated for the device that started scrolling"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    namespace dispatcher = pqrs::dispatcher;

    auto time_source = std::make_shared<dispatcher::pseudo_time_source>();
    auto shared_dispatcher = dispatcher::extra::get_shared_dispatcher();
    auto previous_time_source = shared_dispatcher->lock_weak_time_source();
    shared_dispatcher->set_weak_time_source(time_source);
    dispatcher::extra::dispatcher_client client(shared_dispatcher);
    const auto run_on_dispatcher = [&](std::function<void()> function) {
      auto wait = pqrs::make_thread_wait();
      client.enqueue_to_dispatcher([function = std::move(function), wait] {
        function();
        wait->notify();
      });
      wait->wait_notice();
    };
    const auto advance = [&](int milliseconds) {
      time_source->set_now(dispatcher::time_point(std::chrono::milliseconds(milliseconds)));
      for (int i = 0; i < 4; ++i) {
        run_on_dispatcher([] {});
      }
    };

    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto rule = manipulator::manipulator_factory::make_manipulator(nlohmann::json::parse(R"({
      "type": "mouse_motion_to_scroll",
      "from": { "modifiers": { "mandatory": ["left_shift"] } },
      "options": { "momentum_scroll_enabled": false }
    })"),
                                                                   parameters);
    rule->push_back_condition(manipulator::condition_factory::make_condition(nlohmann::json::parse(R"({
      "type": "device_if",
      "identifiers": [{ "vendor_id": 1 }]
    })")));
    const auto allowed = device_id(1);
    const auto other = device_id(2);
    auto output = std::make_shared<queue>();
    queue input;
    manipulator::pipeline_output_state output_state;
    const auto move = [&](device_id device) {
      entry motion({
          .device_id = device,
          .event = event(pointing_motion(0, 400, 0, 0)),
          .event_type = event_type::single,
      });
      return rule->manipulate(motion, input, output, absolute_time_point(0), output_state);
    };
    const auto set_shift = [&](event_type type) {
      output->emplace_back_entry({
          .device_id = other,
          .event = event(momentary_switch_event(modifier_flag::left_shift)),
          .event_type = type,
      });
    };
    const auto has_scroll_from_allowed = [&] {
      return std::ranges::any_of(output->get_entries(), [&](const auto& entry) {
        const auto motion = entry.get_event().get_pointing_motion();
        return entry.get_device_id() == allowed && motion && motion->get_vertical_wheel() != 0;
      });
    };

    run_on_dispatcher([&] {
      for (const auto& [device, vendor] : {std::pair{allowed, 1}, std::pair{other, 2}}) {
        output->emplace_back_entry({
            .device_id = device,
            .event = event::make_device_grabbed_event(std::make_shared<device_properties>(device_properties::initialization_parameters{
                .device_id = device,
                .vendor_id = pqrs::hid::vendor_id::value_t(vendor),
                .is_pointing_device = true,
            })),
            .event_type = event_type::single,
        });
      }
      set_shift(event_type::key_down);
      expect(move(allowed) == manipulator::manipulate_result::manipulated);
      expect(move(other) == manipulator::manipulate_result::passed);
    });
    advance(200);
    run_on_dispatcher([&] {
      expect(has_scroll_from_allowed());
      output->clear_events();
      expect(move(allowed) == manipulator::manipulate_result::manipulated);
      set_shift(event_type::key_up);
    });
    advance(400);
    run_on_dispatcher([&] {
      expect(!has_scroll_from_allowed());
      set_shift(event_type::key_down);
      expect(move(allowed) == manipulator::manipulate_result::manipulated);
    });
    advance(600);
    run_on_dispatcher([&] {
      expect(has_scroll_from_allowed());
      rule->stop_action_timers_for_device(allowed);
    });
    client.detach_from_dispatcher();
    shared_dispatcher->set_weak_time_source(previous_time_source);
  };

  "secure input releases CGEventTap output across pipeline stages"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    auto first = std::make_shared<manipulator::manipulator_manager>();
    auto second = std::make_shared<manipulator::manipulator_manager>();
    auto final = std::make_shared<manipulator::manipulator_manager>();
    first->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "a" },
      "to": [{ "key_code": "b", "modifiers": ["left_shift"] }]
    })"),
                                 parameters);
    first->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "simultaneous": [{ "key_code": "x" }, { "key_code": "y" }] },
      "to": [{ "key_code": "z" }]
    })"),
                                 parameters);
    first->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "v" },
      "to": [{ "set_variable": { "name": "layer", "value": 1, "key_up_value": 0 } }]
    })"),
                                 parameters);
    first->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "w" },
      "to": [{ "set_variable": { "name": "releases", "value": 0, "key_up_expression": "releases + 1" } }]
    })"),
                                 parameters);
    second->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "b", "modifiers": { "optional": ["any"] } },
      "to": [{ "key_code": "c" }]
    })"),
                                  parameters);
    auto hid = std::make_shared<manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices>(
        std::weak_ptr<console_user_server_peer>(),
        std::weak_ptr<notification_message_manager>(),
        std::weak_ptr<led_override_manager>());
    final->push_back_manipulator(hid);

    auto input = std::make_shared<queue>();
    auto intermediate = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    auto posted = std::make_shared<queue>();
    manipulator::manipulator_managers_connector connector;
    connector.emplace_back_connection(first, input, intermediate);
    connector.emplace_back_connection(second, intermediate, output);
    connector.emplace_back_connection(final, output, posted);

    absolute_time_point time_stamp(0);
    input_press_tracker input_presses;
    const auto post = [&](const event& value, event_type type, device_id device) {
      time_stamp += pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(1));
      entry::parameters parameters{
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = value,
          .event_type = type,
      };
      if (value.get_type() == event::type::cgeventtap_fallback_secure_input_started) {
        input_presses.push_cgeventtap_fallback_secure_input_started(*input, parameters);
      } else {
        if (value.get_type() == event::type::device_ungrabbed) {
          input_presses.erase_device(device);
        }
        parameters.press_tracking = input_presses.track(device, value, type).value_or(output_press_id{});
        input->emplace_back_entry(parameters);
      }
      connector.manipulate(time_stamp,
                           configuration);
    };
    const auto key = [](auto usage) {
      return momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad, usage);
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto c = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_c);
    const auto d = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_d);
    const auto v = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_v);
    const auto w = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_w);
    const auto x = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_x);
    const auto shift = momentary_switch_event(modifier_flag::left_shift);
    const auto secure_input = event::make_cgeventtap_fallback_secure_input_started_event();
    expect(event::make_from_json(secure_input.to_json()) == secure_input);

    // The transition also ends the wait for the second key of a simultaneous rule.
    post(event(x), event_type::key_down, device_id(0));
    expect(!input->empty());
    post(secure_input, event_type::single, device_id(0));
    expect(input->empty());

    // Secure Event Input can swallow a's key_up. The HID queue still contains
    // the first press, and a separate HID device keeps holding d across the reset.
    post(event(d), event_type::key_down, device_id(1));
    post(event(a), event_type::key_down, device_id(0));
    post(secure_input, event_type::single, device_id(0));
    for (const auto& queue : {intermediate, output, posted}) {
      expect(!queue->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    }
    post(event(a), event_type::key_down, device_id(0));
    post(event(a), event_type::key_up, device_id(0));
    post(event(d), event_type::key_up, device_id(1));
    // The normal Shift release is lazy and is synchronized by the HID device's all-released event.
    post(event::make_device_keys_and_pointing_buttons_are_released_event(), event_type::single, device_id(1));

    using key_transition = std::pair<momentary_switch_event, event_type>;
    std::vector<key_transition> transitions;
    for (const auto& event : hid->get_queue().get_events()) {
      if (auto transition = event.get_posted_momentary_switch_event()) {
        transitions.push_back(*transition);
      }
    }
    const std::vector<key_transition> expected{
        {x, event_type::key_down},
        {x, event_type::key_up},
        {d, event_type::key_down},
        {shift, event_type::key_down},
        {c, event_type::key_down},
        {c, event_type::key_up},
        {shift, event_type::key_up},
        {shift, event_type::key_down},
        {c, event_type::key_down},
        {c, event_type::key_up},
        {d, event_type::key_up},
        {shift, event_type::key_up},
    };
    expect(transitions == expected) << nlohmann::json(hid->get_queue().get_events()).dump();

    const auto hid_device = device_id(1);
    const auto fallback_device = device_id(0);
    const auto ungrabbed = event::make_device_ungrabbed_event();

    // Both inputs hold c, even when one arrives through a chain of remappings.
    for (const auto& [ending, type] : {
             std::pair{secure_input, event_type::single},
             std::pair{event(a), event_type::key_up},
         }) {
      for (bool fallback_first : {true, false}) {
        if (fallback_first) {
          post(event(a), event_type::key_down, fallback_device);
          post(event(c), event_type::key_down, hid_device);
        } else {
          post(event(c), event_type::key_down, hid_device);
          post(event(a), event_type::key_down, fallback_device);
        }
        const auto report_count = hid->get_queue().get_events().size();
        post(ending, type, fallback_device);
        const auto count_c_releases = [&] {
          const auto& reports = hid->get_queue().get_events();
          return std::ranges::count_if(reports | std::views::drop(report_count), [&](const auto& report) {
            return report.get_posted_momentary_switch_event() == key_transition{c, event_type::key_up};
          });
        };
        expect(count_c_releases() == 0);
        post(event(c), event_type::key_up, device_id(2));
        expect(count_c_releases() == 0);
        post(event(c), event_type::key_up, hid_device);
        expect(count_c_releases() == 1);
        post(event::make_device_keys_and_pointing_buttons_are_released_event(), event_type::single, hid_device);
      }
    }

    for (const auto& [ending, device] : {std::pair{secure_input, fallback_device},
                                         std::pair{ungrabbed, hid_device}}) {
      const auto check_variables = [&](int layer, int releases) {
        for (const auto& queue : {intermediate, output, posted}) {
          const auto& environment = queue->get_manipulator_environment();
          expect(environment.get_variable("layer") == manipulator_environment_variable_value(layer));
          expect(environment.get_variable("releases") == manipulator_environment_variable_value(releases));
        }
      };
      post(event(v), event_type::key_down, device);
      post(event(w), event_type::key_down, device);
      check_variables(1, 0);
      post(ending, event_type::single, device);
      check_variables(0, 1);
      post(ending, event_type::single, device);
      check_variables(0, 1);
    }
  };

  "set_caps_lock_led"_test = [] {
    auto led_override_manager = std::make_shared<krbn::led_override_manager>();
    auto manipulator = std::make_shared<krbn::manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices>(
        std::weak_ptr<krbn::console_user_server_peer>(),
        std::weak_ptr<krbn::notification_message_manager>(),
        led_override_manager);

    auto input_event_queue = std::make_shared<krbn::event_queue::queue>();
    auto output_event_queue = std::make_shared<krbn::event_queue::queue>();

    krbn::manipulator::pipeline_output_state output_state;
    auto manipulate = [&](krbn::set_led_value value, krbn::event_type event_type, krbn::led_type type = krbn::led_type::caps_lock) {
      auto e = krbn::event_queue::event::make_set_led_event(type, value);
      krbn::event_queue::entry entry({
          .device_id = krbn::device_id(1),
          .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(0)),
          .event = e,
          .event_type = event_type,
          .state = krbn::event_queue::state::original,
      });

      manipulator->manipulate(entry,
                              *input_event_queue,
                              output_event_queue,
                              krbn::absolute_time_point(0),
                              output_state);

      // `async_set_override` runs on the dispatcher.
      auto wait = pqrs::make_thread_wait();
      led_override_manager->enqueue_to_dispatcher([wait] {
        wait->notify();
      });
      wait->wait_notice();
    };

    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == std::nullopt);

    manipulate(krbn::set_led_value::on, krbn::event_type::key_down);
    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == krbn::led_state::on);

    // key_up must not change the override, otherwise every `set_caps_lock_led` would
    // be undone as soon as the key is released.
    manipulate(krbn::set_led_value::off, krbn::event_type::key_up);
    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == krbn::led_state::on);

    manipulate(krbn::set_led_value::off, krbn::event_type::key_down);
    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == krbn::led_state::off);

    manipulate(krbn::set_led_value::automatic, krbn::event_type::key_down);
    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == std::nullopt);

    // The events are forwarded to the output queue like the other virtual events.
    expect(output_event_queue->get_entries().size() == 4_ul);
    for (const auto& e : output_event_queue->get_entries()) {
      expect(e.get_event().get_type() == krbn::event_queue::event::type::set_caps_lock_led);
    }

    // Each LED is overridden independently.
    manipulate(krbn::set_led_value::on, krbn::event_type::key_down, krbn::led_type::num_lock);
    manipulate(krbn::set_led_value::off, krbn::event_type::key_down, krbn::led_type::scroll_lock);
    expect(led_override_manager->get_override(krbn::led_type::caps_lock) == std::nullopt);
    expect(led_override_manager->get_override(krbn::led_type::num_lock) == krbn::led_state::on);
    expect(led_override_manager->get_override(krbn::led_type::scroll_lock) == krbn::led_state::off);

    manipulator = nullptr;
  };

  "mouse_key_handler.count_converter"_test = [] {
    {
      krbn::manipulator::manipulators::post_event_to_virtual_devices::mouse_key_handler::count_converter count_converter(64);
      expect(count_converter.update(32) == static_cast<uint8_t>(0));
      expect(count_converter.update(32) == static_cast<uint8_t>(1));
      expect(count_converter.update(32) == static_cast<uint8_t>(0));
      expect(count_converter.update(32) == static_cast<uint8_t>(1));

      expect(count_converter.update(16) == static_cast<uint8_t>(0));
      expect(count_converter.update(16) == static_cast<uint8_t>(0));
      expect(count_converter.update(16) == static_cast<uint8_t>(0));
      expect(count_converter.update(16) == static_cast<uint8_t>(1));

      expect(count_converter.update(-16) == static_cast<uint8_t>(0));
      expect(count_converter.update(-16) == static_cast<uint8_t>(0));
      expect(count_converter.update(-16) == static_cast<uint8_t>(0));
      expect(count_converter.update(-16) == static_cast<uint8_t>(-1));
    }
    {
      krbn::manipulator::manipulators::post_event_to_virtual_devices::mouse_key_handler::count_converter count_converter(64);
      expect(count_converter.update(128) == static_cast<uint8_t>(2));
      expect(count_converter.update(128) == static_cast<uint8_t>(2));
      expect(count_converter.update(-128) == static_cast<uint8_t>(-2));
      expect(count_converter.update(-128) == static_cast<uint8_t>(-2));
    }
  };

  return 0;
}
