#include "../../share/json_helper.hpp"
#include "../../share/manipulator_helper.hpp"
#include "event_queue/input_press_tracker.hpp"
#include "manipulator/manipulators/nop.hpp"
#include <algorithm>
#include <array>
#include <boost/ut.hpp>
#include <numeric>
#include <pqrs/gsl.hpp>
#include <tuple>

void run_manipulator_manager_test(pqrs::not_null_shared_ptr_t<pqrs::dispatcher::pseudo_time_source> pseudo_time_source,
                                  std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher) {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "manipulator.manipulator_manager"_test = [pseudo_time_source, weak_dispatcher] {
    auto helper = std::make_unique<krbn::unit_testing::manipulator_helper>(pseudo_time_source, weak_dispatcher);
    helper->run_tests("json/manipulator_manager/test_cases",
                      krbn::unit_testing::manipulator_helper::result_type::event_queue);

    helper = nullptr;
  };

  "min_input_event_time_stamp"_test = [] {
    std::vector<pqrs::not_null_shared_ptr_t<krbn::event_queue::queue>> event_queues;
    event_queues.push_back(std::make_shared<krbn::event_queue::queue>());
    event_queues.push_back(std::make_shared<krbn::event_queue::queue>());
    event_queues.push_back(std::make_shared<krbn::event_queue::queue>());
    event_queues.push_back(std::make_shared<krbn::event_queue::queue>());
    event_queues.push_back(std::make_shared<krbn::event_queue::queue>());

    krbn::manipulator::manipulator_managers_connector connector;

    std::vector<pqrs::not_null_shared_ptr_t<krbn::manipulator::manipulator_manager>> manipulator_managers;
    for (size_t i = 0; i < event_queues.size() - 1; ++i) {
      manipulator_managers.push_back(std::make_shared<krbn::manipulator::manipulator_manager>());
    }

    for (size_t i = 0; i < manipulator_managers.size(); ++i) {
      connector.emplace_back_connection(pqrs::make_weak(manipulator_managers[i]),
                                        pqrs::make_weak(event_queues[i]),
                                        pqrs::make_weak(event_queues[i + 1]));
    }

    expect(!connector.min_input_event_time_stamp());

    // ----------------------------------------

    auto event = krbn::event_queue::event(krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                                       pqrs::hid::usage::keyboard_or_keypad::keyboard_a));

    event_queues[2]->emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(5000)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });

    expect(connector.min_input_event_time_stamp() == krbn::absolute_time_point(5000));

    // ----------------------------------------

    event_queues[0]->emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(4000)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });

    expect(connector.min_input_event_time_stamp() == krbn::absolute_time_point(4000));

    // ----------------------------------------
    // min_input_event_time_stamp uses only the front entry.

    event_queues[3]->emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(3000)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });
    event_queues[0]->emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(2000)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .state = krbn::event_queue::state::original,
    });

    expect(connector.min_input_event_time_stamp() == krbn::absolute_time_point(3000));

    // ----------------------------------------
    manipulator_managers.clear();
  };

  "from.any matches queued key presses individually"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    manipulator::manipulator_manager manager;
    manager.push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "any": "key_code" },
          "to": [{ "from_event": true }]
        })"),
        std::make_shared<core_configuration::details::complex_modifications_parameters>());
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    auto input = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    const auto b = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
    const std::array events{
        std::pair{a, event_type::key_down},
        std::pair{b, event_type::key_down},
        std::pair{a, event_type::key_up},
        std::pair{b, event_type::key_up},
    };
    for (size_t i = 0; i < events.size(); ++i) {
      const auto& [key, type] = events[i];
      input->emplace_back_entry({
          .device_id = device_id(1),
          .event_time_stamp = event_time_stamp(absolute_time_point(100 * i)),
          .event = key,
          .event_type = type,
      });
    }

    while (manager.manipulate(input, output, absolute_time_point(400), configuration)) {
    }

    const auto& entries = output->get_entries();
    expect(entries.size() == events.size());
    expect(std::ranges::equal(entries, events, {}, [](const auto& entry) {
      return std::pair{entry.get_event(), entry.get_event_type()};
    }));
  };

  "to_if_alone cancellation follows tracked source presses"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto manager = std::make_shared<manipulator::manipulator_manager>();
    auto callbacks = manager->make_output_router_callbacks();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    const auto rule = nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "a" },
      "to_if_alone": [{ "key_code": "escape" }]
    })");
    const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    const auto b = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
    const auto escape = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                     pqrs::hid::usage::keyboard_or_keypad::keyboard_escape));
    const auto entry_for = [](const event& key) {
      return entry::parameters{
          .device_id = device_id(1),
          .event = key,
      };
    };

    for (const auto& cancellation : {a, b}) {
      manager->push_back_manipulator(rule, parameters);
      auto input = std::make_shared<queue>();
      auto output = std::make_shared<queue>();
      auto source = entry_for(a);
      input->emplace_back_entry(source);
      expect(manager->manipulate(input, output, absolute_time_point(0), configuration));

      // Invalidation retains the active match and the callback created
      // before the rule was loaded still reaches its pipeline state.
      manager->invalidate_manipulators();
      callbacks.cancel_to_if_alone(entry(entry_for(cancellation)));

      source.event_type = event_type::key_up;
      source.event_time_stamp = event_time_stamp(absolute_time_point(100));
      input->emplace_back_entry(source);
      expect(manager->manipulate(input, output, absolute_time_point(100), configuration));
      const auto escape_count = std::ranges::count_if(output->get_entries(),
                                                      [&](const auto& entry) {
                                                        return entry.get_event() == escape;
                                                      });
      expect(escape_count == (cancellation == a ? 2 : 0));
      expect(!manager->manipulate(input, output, absolute_time_point(100), configuration));
      expect(manager->get_manipulators_size() == 0_ul);
    }

    manager.reset();
    callbacks.cancel_to_if_alone(entry(entry_for(b)));
  };

  "pending modifier releases stay registered until an active rule finishes"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto manager = std::make_shared<manipulator::manipulator_manager>();
    auto callbacks = manager->make_output_router_callbacks();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    manager->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "a" },
          "to": [{ "key_code": "a", "modifiers": ["left_shift"] }]
        })"),
        parameters);

    auto input = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    const auto b = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
    const auto shift = event(momentary_switch_event(modifier_flag::left_shift));
    entry::parameters source{
        .device_id = device_id(1),
        .event = a,
    };

    input->emplace_back_entry(source);
    expect(manager->manipulate(input, output, absolute_time_point(0), configuration));
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    output->clear_events();

    manager->invalidate_manipulators();
    expect(manager->get_manipulators_size() == 1_ul);

    const entry unrelated({
        .device_id = device_id(1),
        .event_time_stamp = event_time_stamp(absolute_time_point(100)),
        .event = b,
    });
    callbacks.post_deferred_modifier_key_up_events(unrelated, *output, {}, true);
    callbacks.post_deferred_modifier_key_up_events(unrelated, *output, {}, true);
    expect(output->get_entries().size() == 1_ul);
    if (!output->empty()) {
      const auto& release = output->get_entries().front();
      expect(release.get_event() == shift);
      expect(release.get_event_type() == event_type::key_up);
      expect(!release.get_lazy());
    }
    expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    output->clear_events();

    source.event_type = event_type::key_up;
    source.event_time_stamp = event_time_stamp(absolute_time_point(200));
    input->emplace_back_entry(source);
    expect(manager->manipulate(input, output, absolute_time_point(200), configuration));
    expect(!manager->manipulate(input, output, absolute_time_point(200), configuration));
    expect(manager->get_manipulators_size() == 0_ul);
    callbacks.post_deferred_modifier_key_up_events(unrelated, *output, {}, true);
    expect(output->get_entries().size() == 1_ul);
    if (!output->empty()) {
      expect(output->get_entries().front().get_event() == a);
      expect(output->get_entries().front().get_event_type() == event_type::key_up);
    }
  };

  "simultaneous matching respects Secure Input and the key-up deadline"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    const auto b = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
    const auto c = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_c));
    const auto configuration = std::make_shared<core_configuration::core_configuration>();
    const auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    const auto time_stamp = absolute_time_point(100);

    for (bool secure_input_started : {false, true}) {
      manipulator::manipulator_manager manager;
      manager.push_back_manipulator(nlohmann::json::parse(R"({
        "type": "basic",
        "from": {
          "simultaneous": [{ "key_code": "a" }, { "key_code": "b" }],
          "simultaneous_options": { "key_up_order": "strict" }
        },
        "to": [{ "key_code": "c" }]
      })"),
                                    parameters);
      auto input = std::make_shared<queue>();
      auto output = std::make_shared<queue>();
      input_press_tracker input_presses;
      const auto enqueue = [&](const event& event, event_type type) {
        entry::parameters parameters{
            .device_id = device_id(1),
            .event_time_stamp = event_time_stamp(time_stamp),
            .event = event,
            .event_type = type,
        };
        if (event.get_type() == event::type::cgeventtap_fallback_secure_input_started) {
          input_presses.push_cgeventtap_fallback_secure_input_started(*input, parameters);
        } else {
          parameters.press_tracking = input_presses.track(parameters.device_id, event, type).value_or(output_press_id{});
          input->emplace_back_entry(parameters);
        }
      };
      enqueue(a, event_type::key_down);
      if (secure_input_started) {
        enqueue(event::make_cgeventtap_fallback_secure_input_started_event(), event_type::single);
      }
      enqueue(b, event_type::key_down);

      if (secure_input_started) {
        expect(manager.manipulate(input, output, time_stamp, configuration));
        expect(std::ranges::equal(output->get_entries(), std::array{a}, {}, &entry::get_event));
      } else {
        expect(!manager.manipulate(input, output, time_stamp, configuration));
        expect(input->get_entries().size() == 2_u);
        expect(std::ranges::equal(output->get_entries(), std::array{event::make_stop_keyboard_repeat_event()}, {}, &entry::get_event));
        const auto deadline = input->get_front_event().get_event_time_stamp().make_time_stamp_with_input_delay();
        expect(deadline > time_stamp);
        output->clear_events();
        expect(manager.manipulate(input, output, deadline, configuration));
        expect(std::ranges::equal(output->get_entries(), std::array{c}, {}, &entry::get_event));
      }
    }
  };

  "overlapping simultaneous rules cannot share a queued press"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    manipulator::manipulator_manager manager;
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    manager.push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": {
        "simultaneous": [{ "key_code": "a" }, { "key_code": "c" }],
        "simultaneous_options": { "detect_key_down_uninterruptedly": true }
      },
      "to": [{ "key_code": "x" }]
    })"),
                                  parameters);
    manager.push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": {
        "simultaneous": [{ "key_code": "b" }, { "key_code": "c" }],
        "simultaneous_options": { "key_up_when": "all" }
      },
      "to": [{ "key_code": "y" }]
    })"),
                                  parameters);
    const auto key = [](auto usage) {
      return event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad, usage));
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto b = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_b);
    const auto c = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_c);
    const auto x = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_x);
    auto input = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    const auto configuration = std::make_shared<core_configuration::core_configuration>();
    input_press_tracker input_presses;
    absolute_time_point time_stamp(100);
    const auto enqueue = [&](const event& key, event_type type) {
      input->emplace_back_entry({
          .device_id = device_id(1),
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
          .press_tracking = *input_presses.track(device_id(1), key, type),
      });
      time_stamp += absolute_time_duration(10);
    };
    enqueue(a, event_type::key_down);
    enqueue(b, event_type::key_down);
    enqueue(c, event_type::key_down);
    enqueue(c, event_type::key_up);
    enqueue(a, event_type::key_up);
    enqueue(b, event_type::key_up);
    const auto after_deadline = time_stamp + pqrs::osx::chrono::make_absolute_time_duration(std::chrono::seconds(1));
    while (manager.manipulate(input, output, after_deadline, configuration)) {
    }

    const std::vector expected{
        std::pair{x, event_type::key_down},
        std::pair{b, event_type::key_down},
        std::pair{x, event_type::key_up},
        std::pair{b, event_type::key_up},
    };
    expect(std::ranges::equal(output->get_entries(), expected, {}, [](const auto& entry) {
      return std::pair{entry.get_event(), entry.get_event_type()};
    }));
  };

  "basic output can share its last time stamp with the next input"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto manager = std::make_shared<manipulator::manipulator_manager>();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    manager->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "a", "modifiers": { "optional": ["any"] } },
          "to": [{ "key_code": "b", "repeat": false }]
        })"),
        parameters);
    auto input = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    const auto key = [](auto usage) {
      return event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad, usage));
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto b = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_b);
    const auto c = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_c);
    const auto time_stamp = absolute_time_point(100);
    for (const auto& event : {a, c}) {
      input->emplace_back_entry({
          .device_id = device_id(1),
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = event,
      });
    }
    expect(manager->manipulate(input, output, time_stamp, configuration));
    expect(manager->manipulate(input, output, time_stamp, configuration));

    const std::vector expected{
        std::tuple{b, event_type::key_down, time_stamp},
        std::tuple{b, event_type::key_up, time_stamp + absolute_time_duration(1)},
        std::tuple{c, event_type::key_down, time_stamp + absolute_time_duration(1)},
    };
    expect(std::ranges::equal(output->get_entries(), expected, {}, [](const auto& entry) {
      return std::tuple{entry.get_event(), entry.get_event_type(), entry.get_event_time_stamp().get_time_stamp()};
    }));
  };

  "replacement matches the integer value and preserves output time order"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    manipulator::manipulator_manager manager;
    const auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    manager.push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "a" },
      "to": [{ "key_code": "a" }],
      "to_if_other_key_pressed": [
        {
          "other_keys": [{ "pointing_button": "button3", "integer_value": 2 }],
          "to": [{ "key_code": "y", "repeat": false, "hold_down_milliseconds": 10 }]
        },
        {
          "other_keys": [{ "pointing_button": "button3", "integer_value": 1 }],
          "to": [{ "key_code": "x", "repeat": false, "hold_down_milliseconds": 10 }]
        }
      ]
    })"),
                                  parameters);
    const auto key = [](auto usage) {
      return event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad, usage));
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto x = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_x);
    const auto button = event(momentary_switch_event(pqrs::hid::usage_page::button, pqrs::hid::usage::button::button_3));
    const auto time_stamp = absolute_time_point(100);
    const auto input = std::make_shared<queue>();
    const auto output = std::make_shared<queue>();
    const auto configuration = std::make_shared<core_configuration::core_configuration>();
    input->emplace_back_entry({
        .device_id = device_id(1),
        .event_time_stamp = event_time_stamp(time_stamp),
        .event = a,
        .press_tracking = std::make_shared<const output_press>(),
    });
    input->emplace_back_entry({
        .device_id = device_id(1),
        .event_time_stamp = event_time_stamp(time_stamp),
        .event = button,
        .event_integer_value = event_integer_value::value_t(1),
        .press_tracking = std::make_shared<const output_press>(),
    });
    while (manager.manipulate(input, output, time_stamp, configuration)) {
    }

    const std::vector expected{
        std::pair{a, event_type::key_down},
        std::pair{a, event_type::key_up},
        std::pair{x, event_type::key_down},
        std::pair{x, event_type::key_up},
        std::pair{button, event_type::key_down},
    };
    expect(std::ranges::equal(output->get_entries(), expected, {}, [](const auto& entry) {
      return std::pair{entry.get_event(), entry.get_event_type()};
    }));
    expect(std::ranges::is_sorted(output->get_entries(), {}, [](const auto& entry) {
      return entry.get_event_time_stamp().get_time_stamp();
    }));
  };

  "early key ups follow rule order and match order"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;
    namespace sender = manipulator::manipulators::basic::event_sender;

    manipulator::manipulators::nop first_rule;
    manipulator::manipulators::nop second_rule;
    pipeline_output_state state;
    state.add_rule(first_rule);
    state.add_rule(second_rule);

    queue output;
    const auto device = device_id(1);
    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
    });
    const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(input);
    const auto add_output = [&](const auto& rule, const char* modifier) {
      auto match = std::make_shared<pipeline_output_state::match>(
          std::vector{manipulator::manipulators::from_event(input)},
          std::unordered_set<modifier_flag>{},
          absolute_time_point(0),
          device,
          pipeline_output_state::modifier_snapshot{},
          std::unordered_set<modifier_flag>{});
      state.add_match(rule, match);
      const manipulator::to_event_definitions definitions{
          std::make_shared<manipulator::to_event_definition>(
              nlohmann::json{{"key_code", "b"}, {"modifiers", nlohmann::json::array({modifier})}}),
      };
      absolute_time_duration delay(0);
      expect(sender::post_key_down_output(definitions, condition_context, *match, nullptr, input, device, delay, output) ==
             pipeline_output_state::to_if_alone_cancellation::required);
    };

    add_output(second_rule, "left_option");
    add_output(first_rule, "left_shift");
    add_output(first_rule, "left_control");
    output.clear_events();

    state.post_early_key_ups(input, output, {}, true);
    const std::vector expected{
        event(momentary_switch_event(modifier_flag::left_shift)),
        event(momentary_switch_event(modifier_flag::left_control)),
        event(momentary_switch_event(modifier_flag::left_option)),
    };
    expect(std::ranges::equal(output.get_entries(), expected, {}, &entry::get_event));
    const std::vector expected_time_stamps{
        absolute_time_point(0),
        absolute_time_point(1),
        absolute_time_point(2),
    };
    expect(std::ranges::equal(output.get_entries(), expected_time_stamps, {}, [](const auto& entry) {
      return entry.get_event_time_stamp().get_time_stamp();
    }));
    expect(std::ranges::all_of(output.get_entries(), [](const auto& entry) {
      return entry.get_event_type() == event_type::key_up;
    }));
    output.push_back_entry(input);
    expect(output.get_entries().back().get_event_time_stamp().get_time_stamp() == absolute_time_point(3));
  };

  "early key-up scopes distinguish shared origin from explicitly selected releases"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;
    using scope = manipulator::deferred_modifier_key_up_event_scope;
    namespace sender = manipulator::manipulators::basic::event_sender;

    struct scenario {
      scope release_scope;
      bool select_shift;
      std::vector<std::optional<modifier_flag>> expected;
    };
    for (const auto& test : {
             scenario{scope::all, false, {modifier_flag::left_shift, modifier_flag::left_control}},
             scenario{scope::except_front_input_event, true, {modifier_flag::left_control}},
             scenario{scope::except_same_origin, false, {modifier_flag::left_control}},
             scenario{scope::except_same_origin, true, {modifier_flag::left_shift, modifier_flag::left_control}},
             scenario{scope::selected_releases, true, {modifier_flag::left_shift}},
         }) {
      manipulator::manipulators::nop rule;
      pipeline_output_state state;
      state.add_rule(rule);
      queue output;
      const auto device = device_id(1);
      const entry source({
          .device_id = device,
          .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
      });
      const auto add_output = [&](const char* modifier) {
        auto match = std::make_shared<pipeline_output_state::match>(
            std::vector{manipulator::manipulators::from_event(source)},
            std::unordered_set<modifier_flag>{},
            absolute_time_point(0),
            device,
            pipeline_output_state::modifier_snapshot{},
            std::unordered_set<modifier_flag>{});
        state.add_match(rule, match);
        const manipulator::to_event_definitions definitions{
            std::make_shared<manipulator::to_event_definition>(
                nlohmann::json{{"key_code", "b"}, {"modifiers", nlohmann::json::array({modifier})}}),
        };
        absolute_time_duration delay(0);
        const auto conditions = manipulator::conditions::make_device_and_state_condition_context(source);
        expect(sender::post_key_down_output(definitions, conditions, *match, nullptr, source, device, delay, output) ==
               pipeline_output_state::to_if_alone_cancellation::required);
      };

      add_output("left_shift");
      const auto shift_release_id = output.get_entries().front().get_output_press_id();
      const entry input(output.get_entries().back());
      add_output("left_control");
      output.clear_events();

      state.post_early_key_ups(input, output,
                               {.scope = test.release_scope,
                                .release_ids = test.select_shift ? output_press_ids{shift_release_id} : output_press_ids{}},
                               true);
      expect(std::ranges::equal(output.get_entries(), test.expected, {}, [](const auto& entry) {
        const auto* key = entry.get_event().template get_if<momentary_switch_event>();
        return key ? key->make_modifier_flag() : std::nullopt;
      }));
    }
  };

  "release independently generated modifiers with the same key and source"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto manager = std::make_shared<manipulator::manipulator_manager>();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto rule = nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "left_control", "modifiers": { "mandatory": ["left_control"] } },
      "to": [{ "key_code": "left_option" }]
    })");
    manager->push_back_manipulator(manipulator::manipulator_factory::make_manipulator(rule, parameters));

    auto input = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    const auto parent = std::make_shared<const output_press>();
    auto control = event(momentary_switch_event(modifier_flag::left_control));
    entry::parameters key{
        .device_id = device_id(1),
        .event = control,
        .state = state::manipulated,
    };
    auto post = [&](event_type type, const output_press_id& release_id) {
      key.event_type = type;
      key.press_tracking = release_id;
      input->emplace_back_entry(key);
      manager->manipulate(input, output, absolute_time_point(0), configuration);
      key.press_tracking = output_press_id{};
    };

    auto first = make_accompanying_modifier_press(parent, true, true);
    auto second = make_accompanying_modifier_press(parent, true, true);
    std::weak_ptr<const output_press> first_lifetime = first;
    std::weak_ptr<const output_press> second_lifetime = second;
    post(event_type::key_down, first);
    post(event_type::key_down, second);
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_option));
    post(event_type::key_up, first);
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_option));
    post(event_type::key_up, second);
    expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_option));
    expect(output->make_modifier_flags_for_matching(entry(key)).empty());
    output->clear_events();
    first.reset();
    second.reset();
    expect(first_lifetime.expired());
    expect(second_lifetime.expired());

    // Reuse the queues across release orders so a stale modifier or ID
    // cannot be hidden by destroying the state between trials.
    for (std::size_t count : {3, 4, 5}) {
      std::vector<std::size_t> release_order(count);
      std::iota(release_order.begin(), release_order.end(), std::size_t{0});
      do {
        std::vector<output_press_id> release_ids;
        std::vector<std::weak_ptr<const output_press>> lifetimes;
        for (std::size_t i = 0; i < count; ++i) {
          release_ids.push_back(make_accompanying_modifier_press(parent, true, true));
          lifetimes.push_back(release_ids.back());
          post(event_type::key_down, release_ids.back());
        }
        for (const auto index : release_order) {
          post(event_type::key_up, release_ids[index]);
        }

        expect(output->make_modifier_flags_for_matching(entry(key)).empty()) << count;
        expect(output->get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u) << count;
        output->clear_events();
        release_ids.clear();
        for (const auto& lifetime : lifetimes) {
          expect(lifetime.expired()) << count;
        }
      } while (std::next_permutation(release_order.begin(), release_order.end()));
    }
  };

  "release generated modifiers across the pipeline"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    // Both modifier remappings in the second stage produce Control. The
    // third stage can then consume one Control while forwarding the others.
    auto stages = nlohmann::json::parse(R"([
      [{
        "type": "basic",
        "from": { "key_code": "1" },
        "to": [{ "key_code": "1", "modifiers": ["left_control", "left_shift", "left_command"] }]
      }],
      [{
        "type": "basic",
        "from": { "key_code": "left_shift", "modifiers": { "optional": ["any"] } },
        "to": [{ "key_code": "left_control" }]
      }, {
        "type": "basic",
        "from": { "key_code": "left_command", "modifiers": { "optional": ["any"] } },
        "to": [{ "key_code": "left_control" }]
      }],
      [{
        "type": "basic",
        "from": { "key_code": "left_control", "modifiers": { "mandatory": ["left_control"] } },
        "to": [{ "key_code": "left_option" }]
      }]
    ])");
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    manipulator::manipulator_managers_connector connector;
    std::vector<std::shared_ptr<manipulator::manipulator_manager>> managers;
    std::vector<std::shared_ptr<queue>> queues{std::make_shared<queue>()};
    for (const auto& stage : stages) {
      auto manager = std::make_shared<manipulator::manipulator_manager>();
      for (const auto& rule : stage) {
        manager->push_back_manipulator(manipulator::manipulator_factory::make_manipulator(rule, parameters));
      }
      managers.push_back(manager);
      auto output = std::make_shared<queue>();
      connector.emplace_back_connection(manager, queues.back(), output);
      queues.push_back(output);
    }
    auto virtual_devices_manager = std::make_shared<manipulator::manipulator_manager>();
    virtual_devices_manager->push_back_manipulator(
        std::make_shared<manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices>(
            std::weak_ptr<console_user_server_peer>(),
            std::weak_ptr<notification_message_manager>(),
            std::weak_ptr<caps_lock_led_override_manager>()));
    queues.push_back(std::make_shared<queue>());
    connector.emplace_back_connection(virtual_devices_manager, queues.back());

    const auto one = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                  pqrs::hid::usage::keyboard_or_keypad::keyboard_1));
    const auto f12 = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                  pqrs::hid::usage::keyboard_or_keypad::keyboard_f12));
    const auto device = device_id(1);
    input_press_tracker presses;
    auto time_stamp = absolute_time_point(0);
    auto post = [&](const event& key, event_type type) {
      time_stamp += absolute_time_duration(10);
      const auto press = presses.track(device, key, type);
      queues.front()->emplace_back_entry({
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
          .press_tracking = press.value(),
      });
      connector.manipulate(time_stamp, configuration);
      queues.back()->clear_events();
      return press.value();
    };

    // Keep a physical key held on the same device throughout the trials.
    post(f12, event_type::key_down);
    for (int trial = 0; trial < 3; ++trial) {
      const auto press = post(one, event_type::key_down);
      const entry source({.device_id = device, .event = one, .press_tracking = press});
      std::vector<std::weak_ptr<const output_press>> lifetimes;
      {
        output_press_ids release_ids;
        const std::unordered_set<modifier_flag> modifiers{
            modifier_flag::left_control, modifier_flag::left_shift,
            modifier_flag::left_command, modifier_flag::left_option};
        for (const auto& queue : queues) {
          for (const auto& press : queue->capture_output_only_modifier_presses(modifiers, nullptr)) {
            if (press.press_id) {
              if (auto release = press.press_id->lock()) {
                release_ids.insert(std::move(release));
              }
            }
          }
        }
        expect(release_ids.size() == 6_u);
        output_press_ids associated_presses;
        for (const auto& release_id : release_ids) {
          expect(is_deferred_modifier_press(release_id));
          associated_presses.insert(associated_output_press(release_id));
          lifetimes.emplace_back(release_id);
        }
        expect(associated_presses.size() == 1_u);
        expect(!associated_presses.contains(nullptr));
      }

      post(one, event_type::key_up);
      for (const auto& queue : queues) {
        expect(queue->empty());
        expect(queue->make_modifier_flags_for_matching(source).empty());
      }
      for (const auto& lifetime : lifetimes) {
        expect(lifetime.expired());
      }
    }
    post(f12, event_type::key_up);
  };

  "simultaneous checks generated modifier restorations in the current stage"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    enum class suppression_location { both_queues,
                                      input_queue,
                                      output_queue,
                                      pending_input };
    for (auto location : {suppression_location::both_queues,
                          suppression_location::input_queue,
                          suppression_location::output_queue,
                          suppression_location::pending_input}) {
      manipulator::manipulator_manager manager;
      auto configuration = std::make_shared<core_configuration::core_configuration>();
      manager.push_back_manipulator(
          nlohmann::json::parse(R"({
          "type": "basic",
          "from": {
            "simultaneous": [{ "key_code": "a" }, { "key_code": "left_shift" }],
            "modifiers": { "optional": ["any"] }
          },
          "to": [{ "key_code": "b" }]
        })"),
          std::make_shared<core_configuration::details::complex_modifications_parameters>());

      auto input = std::make_shared<queue>();
      auto output = std::make_shared<queue>();
      const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                  pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
      const auto shift = event(momentary_switch_event(modifier_flag::left_shift));
      const auto shift_press = make_accompanying_modifier_press(std::make_shared<const output_press>(), true);
      const auto a_press = std::make_shared<const output_press>();
      const modifier_suppression_event first{shift_press, std::make_shared<const modifier_suppression>()};
      const modifier_suppression_event second{shift_press, std::make_shared<const modifier_suppression>()};
      const auto make_entry = [&](const event& key, event_type type, press_tracking_data tracking) {
        return entry({
            .device_id = device_id(1),
            .event_time_stamp = event_time_stamp(absolute_time_point(100)),
            .event = key,
            .event_type = type,
            .press_tracking = tracking,
        });
      };
      const auto enqueue = [&](const event& key, event_type type, press_tracking_data tracking) {
        input->push_back_entry(make_entry(key, type, tracking));
      };

      enqueue(shift, event_type::key_down, shift_press);
      enqueue(shift, event_type::key_up, first);
      if (location == suppression_location::both_queues) {
        enqueue(shift, event_type::key_up, second);
      }
      while (manager.manipulate(input, output, absolute_time_point(100), configuration)) {
      }
      expect(input->empty());
      expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
      if (location == suppression_location::input_queue) {
        input->apply_modifier_state(make_entry(shift, event_type::key_up, second));
      } else if (location == suppression_location::output_queue) {
        output->apply_modifier_state(make_entry(shift, event_type::key_up, second));
      }
      output->clear_events();

      enqueue(a, event_type::key_down, a_press);
      if (location == suppression_location::pending_input) {
        enqueue(shift, event_type::key_up, second);
      }
      enqueue(shift, event_type::key_down, first);
      enqueue(a, event_type::key_up, a_press);
      while (manager.manipulate(input, output, absolute_time_point(100), configuration)) {
      }

      expect(input->empty());
      const auto& entries = output->get_entries();
      if (location == suppression_location::input_queue) {
        const auto b = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                    pqrs::hid::usage::keyboard_or_keypad::keyboard_b));
        expect(std::ranges::count(entries, b, &entry::get_event) == 2);
      } else {
        expect(std::ranges::count(entries, a, &entry::get_event) == 2);
      }
      expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    }
  };

  "generated Caps Lock survives a downstream remap until early release"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto upstream = std::make_shared<manipulator::manipulator_manager>();
    auto downstream = std::make_shared<manipulator::manipulator_manager>();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    upstream->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "a" },
          "to": [{ "key_code": "b", "modifiers": ["caps_lock"] }]
        })"),
        parameters);
    downstream->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "b", "modifiers": { "optional": ["any"] } },
          "to": [{ "key_code": "c" }]
        })"),
        parameters);

    auto input = std::make_shared<queue>();
    auto intermediate = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    manipulator::manipulator_managers_connector connector;
    connector.emplace_back_connection(upstream, input, intermediate);
    connector.emplace_back_connection(downstream, intermediate, output);

    const auto a = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    const auto d = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                pqrs::hid::usage::keyboard_or_keypad::keyboard_d));
    const auto caps_lock = modifier_flag::caps_lock;
    const auto device = device_id(1);
    auto post = [&](const event& key, event_type type, absolute_time_point time_stamp) {
      input->emplace_back_entry({
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
      });
      connector.manipulate(time_stamp, configuration);
    };

    post(a, event_type::key_down, absolute_time_point(0));
    for (const auto& queue : {intermediate, output}) {
      expect(queue->get_output_modifier_flag_manager().is_pressed(caps_lock));
      expect(queue->get_output_modifier_flag_manager().sticky_size(caps_lock) == 0_u);
      const auto presses = queue->capture_output_only_modifier_presses({caps_lock}, nullptr);
      expect(presses.size() == 1_u && presses.front().press_id.has_value());
    }
    output->clear_events();

    const auto releases_caps_lock = [](const auto& entry) {
      return entry.get_event().get_caps_lock_matching_modifier() == false;
    };
    post(d, event_type::key_down, absolute_time_point(100));
    expect(!output->get_entries().empty() && releases_caps_lock(output->get_entries().front()));
    post(a, event_type::key_up, absolute_time_point(200));
    expect(std::ranges::count_if(output->get_entries(), releases_caps_lock) == 1);
    for (const auto& queue : {intermediate, output}) {
      expect(!queue->get_output_modifier_flag_manager().is_pressed(caps_lock));
      expect(queue->capture_output_only_modifier_presses({caps_lock}, nullptr).empty());
      expect(queue->get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u);
    }
  };

  "replacement output releases generated modifiers across pipeline stages"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto upstream = std::make_shared<manipulator::manipulator_manager>();
    auto downstream = std::make_shared<manipulator::manipulator_manager>();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    upstream->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "a" },
      "to": [{ "key_code": "a" }],
      "to_if_other_key_pressed": [{
        "other_keys": [
          { "key_code": "b", "modifiers": { "mandatory": ["left_control"] } },
          { "key_code": "b" }
        ],
        "to": [{ "key_code": "c", "modifiers": ["left_shift"] }]
      }]
    })"),
                                    parameters);
    downstream->push_back_manipulator(nlohmann::json::parse(R"({
      "type": "basic",
      "from": { "key_code": "c", "modifiers": { "optional": ["any"] } },
      "to": [{ "key_code": "d" }]
    })"),
                                      parameters);

    auto input = std::make_shared<queue>();
    auto intermediate = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    manipulator::manipulator_managers_connector connector;
    connector.emplace_back_connection(upstream, input, intermediate);
    connector.emplace_back_connection(downstream, intermediate, output);

    const auto key = [](auto usage) {
      return event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad, usage));
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto b = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_b);
    const auto d = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_d);
    const auto e = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_e);
    const auto shift = event(momentary_switch_event(modifier_flag::left_shift));
    const auto owner = device_id(1);
    const auto trigger = device_id(2);
    input_press_tracker presses;
    absolute_time_point time_stamp(0);
    const auto post = [&](const event& key, event_type type, device_id device, bool advance_time = true) {
      if (advance_time) {
        time_stamp += absolute_time_duration(100);
      }
      if (key.get_type() == event::type::device_ungrabbed) {
        presses.erase_device(device);
      }
      const auto press = presses.track(device, key, type);
      if (!press) {
        return output_press_id{};
      }
      input->emplace_back_entry({
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
          .press_tracking = *press,
      });
      connector.manipulate(time_stamp, configuration);
      return *press;
    };

    post(a, event_type::key_down, owner);
    const auto trigger_press = post(b, event_type::key_down, trigger);
    expect(static_cast<bool>(trigger_press));
    post(b, event_type::key_up, trigger);
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    expect(std::ranges::any_of(output->get_entries(),
                               [&](const auto& entry) {
                                 const auto& press = entry.get_output_press_id();
                                 return entry.get_event() == d && entry.get_event_type() == event_type::key_down &&
                                        entry.get_device_id() == owner && press && press->parent &&
                                        press->parent->parent == trigger_press;
                               }));
    expect(std::ranges::any_of(output->get_entries(),
                               [&](const auto& entry) {
                                 return entry.get_event() == b && entry.get_event_type() == event_type::key_down;
                               }));
    output->clear_events();

    const auto released = [](const auto& entry, const auto& event) {
      return entry.get_event() == event && entry.get_event_type() == event_type::key_up;
    };
    post(e, event_type::key_down, trigger);
    expect(!output->get_entries().empty() && released(output->get_entries().front(), shift));
    post(e, event_type::key_up, trigger);
    post(a, event_type::key_up, owner);

    for (const auto& event : {shift, d}) {
      expect(std::ranges::count_if(output->get_entries(),
                                   [&](const auto& entry) {
                                     return released(entry, event) && entry.get_device_id() == owner;
                                   }) == 1);
    }
    for (const auto& queue : {intermediate, output}) {
      expect(queue->get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u);
    }

    // A second physical press of the original trigger is unrelated to the
    // replacement, even when it shares the emitted device and original event.
    // Same-device presses also share a timestamp to verify that dequeuing
    // the first press ends its protection.
    const auto all_released = event::make_device_keys_and_pointing_buttons_are_released_event();
    const auto disconnect = event::make_device_ungrabbed_event();
    const auto reconnect = event::make_device_grabbed_event(
        std::make_shared<device_properties>(device_properties::initialization_parameters{
            .device_id = trigger,
            .is_keyboard = true,
        }));
    for (const auto& [trigger_device, regrab] : {std::pair{trigger, false}, std::pair{owner, false}, std::pair{trigger, true}}) {
      output->clear_events();
      post(a, event_type::key_down, owner);
      post(b, event_type::key_down, trigger_device);
      expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));

      output->clear_events();
      if (regrab) {
        post(disconnect, event_type::single, trigger_device);
        post(reconnect, event_type::single, trigger_device);
      } else {
        post(b, event_type::key_up, trigger_device, trigger_device != owner);
        if (trigger_device != owner) {
          post(all_released, event_type::single, trigger_device);
        }
      }
      expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
      expect(std::ranges::none_of(output->get_entries(),
                                  [&](const auto& entry) {
                                    return released(entry, shift) || released(entry, d);
                                  }));

      output->clear_events();
      post(b, event_type::key_down, trigger_device, trigger_device != owner);
      const auto& entries = output->get_entries();
      expect(entries.size() == 2_u);
      if (entries.size() == 2) {
        expect(released(entries.front(), shift) && !entries.front().get_lazy());
        expect(entries.back().get_event() == b && entries.back().get_event_type() == event_type::key_down);
      }
      expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));

      post(b, event_type::key_up, trigger_device);
      post(a, event_type::key_up, owner);
      for (const auto& event : {shift, d}) {
        expect(std::ranges::count_if(entries,
                                     [&](const auto& entry) {
                                       return released(entry, event);
                                     }) == 1);
      }
    }

    for (auto disconnected_device : {trigger, owner}) {
      output->clear_events();
      post(a, event_type::key_down, owner);
      post(b, event_type::key_down, trigger);
      expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
      output->clear_events();

      post(disconnect, event_type::single, disconnected_device);
      expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift) == (disconnected_device == trigger));
      expect(std::ranges::none_of(output->get_entries(),
                                  [&](const auto& entry) {
                                    return released(entry, shift) || released(entry, d);
                                  }));

      post(a, event_type::key_up, owner);
      for (const auto& event : {shift, d}) {
        expect(std::ranges::count_if(output->get_entries(),
                                     [&](const auto& entry) {
                                       return released(entry, event) && entry.get_device_id() == owner;
                                     }) == (disconnected_device == trigger ? 1 : 0));
      }
      for (const auto& queue : {intermediate, output}) {
        expect(queue->get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u);
      }
      if (disconnected_device == owner) {
        post(b, event_type::key_up, trigger);
      }
    }

    post(a, event_type::key_down, owner);
    post(b, event_type::key_down, trigger);
    post(b, event_type::key_up, trigger);
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));

    // Consuming the next trigger press without emitting a key keeps Shift held.
    upstream->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "b" },
          "to": [{ "key_code": "vk_none" }]
        })"),
        parameters);
    output->clear_events();
    post(b, event_type::key_down, trigger);
    expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
    expect(std::ranges::none_of(output->get_entries(),
                                [&](const auto& entry) {
                                  return released(entry, shift) || entry.get_event() == b;
                                }));
    post(b, event_type::key_up, trigger);
    post(a, event_type::key_up, owner);
    expect(!output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
  };

  "key-down modifier restoration follows the final configured output"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;
    namespace sender = manipulator::manipulators::basic::event_sender;

    const auto device = device_id(1);
    const auto flag = modifier_flag::left_shift;
    const event shift{momentary_switch_event(flag)};
    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
    });
    const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(input);

    for (bool final_output_is_modifier : {false, true}) {
      queue output;
      output.emplace_back_entry({.device_id = device, .event = shift});
      pipeline_output_state::match match({}, {flag}, absolute_time_point(0), device, {}, {});
      const manipulator::to_event_definitions definitions{
          std::make_shared<manipulator::to_event_definition>(nlohmann::json{{"key_code", "b"}, {"repeat", false}}),
          std::make_shared<manipulator::to_event_definition>(nlohmann::json{
              {"key_code", final_output_is_modifier ? "left_shift" : "c"},
              {"conditions", nlohmann::json::array({{{"type", "variable_if"}, {"name", "enabled"}, {"value", 1}}})},
          }),
      };
      absolute_time_duration delay(0);
      expect(sender::post_key_down_output(definitions, condition_context, match, nullptr, input, device, delay, output) ==
             pipeline_output_state::to_if_alone_cancellation::required);
      expect(output.get_output_modifier_flag_manager().is_pressed(flag) == !final_output_is_modifier);

      expect(pipeline_output_state::finish_source_output(match, input, delay, output));
      expect(output.get_output_modifier_flag_manager().is_pressed(flag));
    }
  };

  "halted output does not release another output's modifiers"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;
    namespace sender = manipulator::manipulators::basic::event_sender;

    const auto device = device_id(1);
    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
    });
    const manipulator::to_event_definitions definitions{
        std::make_shared<manipulator::to_event_definition>(nlohmann::json{{"key_code", "b"}}),
    };
    const auto condition_context = manipulator::conditions::make_device_and_state_condition_context(input);
    pipeline_output_state::match match({}, {}, absolute_time_point(0), device, {}, {});
    queue output;
    absolute_time_duration delay(0);
    std::size_t early_release_requests = 0;
    const auto router = std::make_shared<manipulator::pipeline_output_router>(
        manipulator::pipeline_output_router::callbacks{
            .post_deferred_modifier_key_up_events = [&](const auto&, auto&, const auto&, bool) {
              ++early_release_requests;
            },
        });

    sender::post_extra_output(definitions, condition_context, match, router, input, delay, output);
    expect(early_release_requests == 1_u);
    expect(output.get_entries().size() == 2_u);

    match.set_halted();
    sender::post_extra_output(definitions, condition_context, match, router, input, delay, output);
    const auto cancellation = sender::post_key_down_output(
        definitions, condition_context, match, router, input, device, delay, output);
    expect(cancellation == pipeline_output_state::to_if_alone_cancellation::not_required);
    expect(early_release_requests == 1_u);
    expect(output.get_entries().size() == 2_u);
  };

  "generated modifiers and pointing buttons get press IDs without a parent"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;

    const event shift(momentary_switch_event{modifier_flag::left_shift});
    const event button(momentary_switch_event(pqrs::hid::usage_page::button,
                                              pqrs::hid::usage::button::button_1));
    const auto sources = std::make_shared<const std::unordered_set<device_id>>(
        std::unordered_set{device_id(1), device_id(2)});
    for (const auto& key : {shift, button}) {
      const auto first = pipeline_output_state::make_key_output_press(key, {}, {}, sources);
      const auto second = pipeline_output_state::make_key_output_press(key, {}, {}, {});
      expect(first.get_output_press_id() && second.get_output_press_id() &&
             first.get_output_press_id() != second.get_output_press_id());
      expect(first.get_source_devices() == sources);
      expect(!second.get_source_devices());
    }

    const auto associated = std::make_shared<const output_press>();
    const auto source = make_accompanying_modifier_press(associated, true);
    const auto remapped = pipeline_output_state::make_key_output_press(
        shift, associated, {.output_only_modifier = true}, sources, source);
    const auto& remapped_id = remapped.get_output_press_id();
    expect(remapped_id && remapped_id != source && has_output_press_origin(remapped_id, source));
    expect(remapped.get_associated_output_press_id() == associated);
    expect(!is_deferred_modifier_press(remapped_id));
  };

  "accompanying modifiers keep distinct press IDs through release"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;

    const auto output_id = std::make_shared<const output_press>();
    const auto owner = device_id(1);
    const event_time_stamp time_stamp;
    for (const bool keep_pressed : {false, true}) {
      queue output;
      absolute_time_duration delay(0);
      const pipeline_output_state::modifier_output_context context{
          .device_id = owner,
          .time_stamp = time_stamp,
          .delay = delay,
          .queue = output,
          .associated_output_id = output_id,
      };
      const auto releases = pipeline_output_state::press_accompanying_modifiers(
          {momentary_switch_event(modifier_flag::left_shift), momentary_switch_event(modifier_flag::left_control)},
          context,
          {.output_only = true, .keep_pressed = keep_pressed});

      output_press_ids presses;
      for (const auto& entry : output.get_entries()) {
        const auto& id = entry.get_output_press_id();
        expect(id && id != output_id);
        expect(entry.get_associated_output_press_id() == output_id);
        expect(is_deferred_modifier_press(id) == keep_pressed);
        presses.insert(id);
      }
      expect(presses.size() == 2_u);
      const auto deferred = output.find_deferred_modifier_releases(
          output_press_origin{owner, output_id},
          {modifier_flag::left_shift, modifier_flag::left_control});
      expect(deferred.size() == (keep_pressed ? std::size_t(2) : std::size_t(0)));
      for (const auto& release : releases) {
        expect(presses.erase(release.event.press_tracking.get_output_press_id()) == 1_u);
        release.post(time_stamp, delay, output, pipeline_output_state::release_timing::source_key_up);
      }
      expect(presses.empty());
      expect(output.get_output_modifier_flag_manager().make_modifier_flags().empty());
    }
  };

  "restore a generated modifier to its suppressed origin"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    const auto shift_flag = modifier_flag::left_shift;
    const auto shift = event(momentary_switch_event(shift_flag));
    const auto owner = device_id(1);
    const auto associated_press = std::make_shared<const output_press>();
    const auto release_id = make_accompanying_modifier_press(associated_press, true, true);

    queue output;
    output.emplace_back_entry({
        .device_id = owner,
        .event = shift,
        .press_tracking = release_id,
    });

    const std::unordered_set<modifier_flag> modifiers{shift_flag};
    using manipulator::pipeline_output_state;
    pipeline_output_state::match match({}, modifiers, absolute_time_point(0), owner, {}, modifiers);
    absolute_time_duration delay(0);
    const event_time_stamp time_stamp;
    const pipeline_output_state::modifier_output_context suppress_context{
        .device_id = owner,
        .time_stamp = time_stamp,
        .delay = delay,
        .queue = output,
        .associated_output_id = associated_press,
    };
    pipeline_output_state::suppress_mandatory_modifiers(match, suppress_context);
    expect(!output.get_output_modifier_flag_manager().is_pressed(shift_flag));

    const pipeline_output_state::modifier_output_context restore_context{
        .device_id = device_id(2),
        .time_stamp = time_stamp,
        .delay = delay,
        .queue = output,
    };
    pipeline_output_state::restore_mandatory_modifiers(match, restore_context);
    expect(output.get_output_modifier_flag_manager().is_pressed(shift_flag));
    const output_press_origin origin{
        .device_id = owner,
        .output_press_id = associated_press,
    };
    expect(output.find_deferred_modifier_releases(origin, modifiers).contains(release_id));
    expect(output.get_entries().back().get_device_id() == owner);
    expect(output.get_entries().back().get_output_press_id() == release_id);

    pipeline_output_state::suppress_mandatory_modifiers(match, suppress_context);
    output.emplace_back_entry({
        .device_id = owner,
        .event = shift,
        .event_type = event_type::key_up,
        .press_tracking = release_id,
    });
    output.clear_events();

    pipeline_output_state::restore_mandatory_modifiers(match, restore_context);
    expect(output.empty());
    expect(!output.get_output_modifier_flag_manager().is_pressed(shift_flag));
    expect(!output.find_deferred_modifier_releases(origin, modifiers).contains(release_id));
  };

  "generated modifier snapshot balances the same press ID"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;

    const auto modifier = modifier_flag::left_shift;
    const auto shift = event(momentary_switch_event(modifier));
    const auto owner = device_id(1);
    const auto parent = std::make_shared<const output_press>();
    const auto release = make_accompanying_modifier_press(parent, true, true);
    queue output;
    output.emplace_back_entry({.device_id = owner, .event = shift, .press_tracking = release});
    const auto snapshot = pipeline_output_state::capture_modifier_snapshot(output, {modifier});
    // Hide the generated press from HID while keeping it live in its own state.
    output.emplace_back_entry({.event = shift, .event_type = event_type::key_up});
    output.clear_events();
    expect(!output.get_output_modifier_flag_manager().is_pressed(modifier));

    const auto press = std::make_shared<const output_press>();
    const event_time_stamp time_stamp;
    absolute_time_duration delay(0);
    output_press_id replay;
    {
      pipeline_output_state::scoped_modifier_snapshot scoped(snapshot,
                                                             {.device_id = owner,
                                                              .time_stamp = time_stamp,
                                                              .delay = delay,
                                                              .queue = output,
                                                              .associated_output_id = press});
      expect(output.get_output_modifier_flag_manager().is_pressed(modifier));
      const entry associated_output({.device_id = owner, .press_tracking = press});
      expect(output.make_modifier_flags_for_matching(associated_output).contains(modifier));
      if (!output.empty()) {
        replay = output.get_entries().back().get_output_press_id();
        expect(replay && replay != press && replay != release);
        expect(output.get_entries().back().get_associated_output_press_id() == press);
      }
    }
    expect(!output.get_output_modifier_flag_manager().is_pressed(modifier));
    expect(replay && !output.empty() && output.get_entries().back().get_output_press_id() == replay);
    expect(output.find_deferred_modifier_releases(output_press_origin{owner, parent}, {modifier}).contains(release));
  };

  "delayed output suppresses a regular modifier captured alongside a generated press"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;

    const auto modifier = modifier_flag::left_shift;
    const auto shift = event(momentary_switch_event(modifier));
    const auto device = device_id(1);
    const auto source_press = std::make_shared<const output_press>();
    const auto generated_press = make_accompanying_modifier_press(source_press, true, true);
    queue output;
    output.emplace_back_entry({.device_id = device, .event = shift});
    output.emplace_back_entry({.device_id = device, .event = shift, .press_tracking = generated_press});

    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
        .press_tracking = source_press,
    });
    const auto modifiers = output.make_input_modifier_flags(input);
    expect(modifiers.output_only_for_manipulation.contains(modifier));
    pipeline_output_state::match match(
        {manipulator::manipulators::from_event(input)},
        {modifier},
        absolute_time_point(0),
        device,
        pipeline_output_state::capture_modifier_snapshot(output, modifiers.for_matching, &input),
        modifiers.output_only_for_manipulation);

    // A new output operation can release the generated modifier before replay.
    output.emplace_back_entry({
        .device_id = device,
        .event = shift,
        .event_type = event_type::key_up,
        .press_tracking = generated_press,
    });
    absolute_time_duration delay(0);
    pipeline_output_state::with_extra_output_modifiers(
        match,
        pipeline_output_state::modifier_output_context::from_entry(input, delay, output),
        pipeline_output_state::extra_output_modifiers::key_down_snapshot,
        [&] {
          expect(!output.make_modifier_flags_for_matching(input).contains(modifier));
          expect(!output.get_output_modifier_flag_manager().is_pressed(modifier));
        });

    expect(output.get_regular_matching_modifier_flag_manager().is_pressed(modifier));
    expect(output.capture_output_only_modifier_presses({modifier}, &input).empty());
  };

  "delayed output suppresses generated modifiers on an upstream press"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    using manipulator::pipeline_output_state;

    const auto modifier = modifier_flag::left_shift;
    const auto shift = event(momentary_switch_event(modifier));
    const auto upstream_device = device_id(1);
    const auto device = device_id(2);
    const auto upstream_press = std::make_shared<const output_press>();
    const auto generated_press = make_accompanying_modifier_press(upstream_press, true, true);
    const auto input_press = std::make_shared<const output_press>(output_press{
        .parent = upstream_press,
        .parent_device_id = upstream_device,
    });
    queue output;
    output.emplace_back_entry({.device_id = upstream_device, .event = shift, .press_tracking = generated_press});
    output.clear_events();

    const entry input({
        .device_id = device,
        .event = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                              pqrs::hid::usage::keyboard_or_keypad::keyboard_a)),
        .press_tracking = input_press,
    });
    const auto modifiers = output.make_input_modifier_flags(input);
    expect(modifiers.for_matching.contains(modifier));
    pipeline_output_state::match match(
        {manipulator::manipulators::from_event(input)},
        {modifier},
        absolute_time_point(0),
        device,
        pipeline_output_state::capture_modifier_snapshot(output, modifiers.for_matching, &input),
        modifiers.output_only_for_manipulation);
    absolute_time_duration delay(0);
    pipeline_output_state::with_extra_output_modifiers(
        match,
        pipeline_output_state::modifier_output_context::from_entry(input, delay, output),
        pipeline_output_state::extra_output_modifiers::key_down_snapshot,
        [&] {
          expect(!output.make_modifier_flags_for_matching(input).contains(modifier));
          expect(!output.get_output_modifier_flag_manager().is_pressed(modifier));
        });

    const auto restored = output.capture_output_only_modifier_presses({modifier}, &input);
    expect(restored.size() == 1_u);
    expect(std::ranges::any_of(restored, [&](const auto& press) {
      return press.press_id && press.press_id->lock() == generated_press;
    }));
    expect(output.get_output_modifier_flag_manager().is_pressed(modifier));

    queue downstream;
    auto preview = downstream.preview_generated_modifiers();
    for (const auto& change : output.get_entries()) {
      // The downstream stage did not forward the original modifier press.
      expect(!downstream.allows_rule_matching(change));
      expect(!preview.replay(change));
      downstream.push_back_entry(change);
    }
    expect(!downstream.make_modifier_flags_for_matching(input).contains(modifier));
    expect(!downstream.get_output_modifier_flag_manager().is_pressed(modifier));

    queue remapped_output;
    const auto remapped_press = make_accompanying_modifier_press(input_press, true, false, generated_press, upstream_device);
    remapped_output.emplace_back_entry({.device_id = device, .event = shift, .press_tracking = remapped_press});
    expect(remapped_output.make_modifier_flags_for_matching(input).contains(modifier));
    auto remapped_preview = remapped_output.preview_generated_modifiers();
    entry::parameters probe{
        .device_id = device,
        .event = shift,
        .press_tracking = modifier_suppression_event{
            .output_press_id = remapped_press,
            .suppression_id = std::make_shared<const modifier_suppression>(),
        },
    };
    for (const auto& change : output.get_entries()) {
      const bool restoring = change.get_event_type() == event_type::key_down;
      expect(!remapped_preview.replay(change));
      // A normal suppression only changes the preview while the modifier is active.
      probe.event_type = event_type::key_up;
      expect(remapped_preview.replay(entry(probe)) == restoring);
      probe.event_type = event_type::key_down;
      expect(remapped_preview.replay(entry(probe)) == restoring);

      expect(!remapped_output.allows_rule_matching(change));
      remapped_output.push_back_entry(change);
      expect(remapped_output.make_modifier_flags_for_matching(input).contains(modifier) == restoring);
      expect(remapped_output.get_output_modifier_flag_manager().is_pressed(modifier) == restoring);
    }
    remapped_output.emplace_back_entry({
        .device_id = device,
        .event = shift,
        .event_type = event_type::key_up,
        .press_tracking = remapped_press,
    });
    expect(remapped_output.get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u);
  };

  "scroll restores only regular modifiers that it suppressed"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;
    const auto control = modifier_flag::left_control;
    const auto shift = modifier_flag::left_shift;
    const auto control_event = event(momentary_switch_event(control));
    const auto shift_event = event(momentary_switch_event(shift));
    const auto device = device_id(1);
    const auto control_device = device_id(2);
    const auto control_press = std::make_shared<const output_press>();
    queue output;
    output.emplace_back_entry({
        .device_id = control_device,
        .event = control_event,
        .press_tracking = control_press,
    });
    output.emplace_back_entry({
        .device_id = device,
        .event = shift_event,
        .press_tracking = make_accompanying_modifier_press(std::make_shared<const output_press>(), true),
    });
    output.clear_events();

    const event_time_stamp time_stamp;
    absolute_time_duration delay(0);
    const manipulator::pipeline_output_state::modifier_output_context context{
        .device_id = device,
        .time_stamp = time_stamp,
        .delay = delay,
        .queue = output,
    };
    manipulator::pipeline_output_state::with_suppressed_regular_modifiers(
        {control, shift, modifier_flag::left_option},
        context,
        [&] {
          expect(!output.get_output_modifier_flag_manager().is_pressed(control));
          expect(output.get_output_modifier_flag_manager().is_pressed(shift));
        });

    const auto& events = output.get_entries();
    expect(events.size() == 2_u);
    if (events.size() == 2) {
      expect(events.front().get_event() == control_event && events.front().get_event_type() == event_type::key_up);
      expect(events.back().get_event() == control_event && events.back().get_event_type() == event_type::key_down);
      for (const auto& entry : events) {
        expect(entry.get_device_id() == control_device);
        expect(entry.get_output_press_id() == control_press);
        expect(entry.is_regular_modifier_suppression());
      }
    }
    expect(output.get_output_modifier_flag_manager().is_pressed(control));
    expect(output.get_output_modifier_flag_manager().is_pressed(shift));
  };

  "all-released notice preserves output held by another device"_test = [] {
    using namespace krbn;
    using namespace krbn::event_queue;

    auto upstream = std::make_shared<manipulator::manipulator_manager>();
    auto downstream = std::make_shared<manipulator::manipulator_manager>();
    auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
    auto configuration = std::make_shared<core_configuration::core_configuration>();
    upstream->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": {
            "simultaneous": [{ "key_code": "a" }, { "key_code": "b" }],
            "simultaneous_options": { "key_up_when": "all" }
          },
          "to": [{ "key_code": "c", "modifiers": ["left_shift"] }]
        })"),
        parameters);
    downstream->push_back_manipulator(
        nlohmann::json::parse(R"({
          "type": "basic",
          "from": { "key_code": "c", "modifiers": { "optional": ["any"] } },
          "to": [{ "key_code": "d" }]
        })"),
        parameters);

    auto input = std::make_shared<queue>();
    auto intermediate = std::make_shared<queue>();
    auto output = std::make_shared<queue>();
    manipulator::manipulator_managers_connector connector;
    connector.emplace_back_connection(upstream,
                                      input,
                                      intermediate);
    connector.emplace_back_connection(downstream,
                                      intermediate,
                                      output);

    const auto key = [](auto usage) {
      return event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                          usage));
    };
    const auto a = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_a);
    const auto b = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_b);
    const auto d = key(pqrs::hid::usage::keyboard_or_keypad::keyboard_d);
    const auto released = event::make_device_keys_and_pointing_buttons_are_released_event();
    const auto shift = event(momentary_switch_event(modifier_flag::left_shift));
    const auto owner = device_id(1);
    const auto other = device_id(2);
    absolute_time_point time_stamp(0);
    const auto enqueue = [&](const event& key, event_type type, device_id device) {
      time_stamp += absolute_time_duration(100);
      input->emplace_back_entry({
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
      });
    };

    for (bool release_in_same_batch : {false, true}) {
      enqueue(a, event_type::key_down, owner);
      enqueue(b, event_type::key_down, other);
      connector.manipulate(time_stamp,
                           configuration);
      expect(output->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
      output->clear_events();

      enqueue(a, event_type::key_up, owner);
      enqueue(released, event_type::single, owner);
      if (!release_in_same_batch) {
        connector.manipulate(time_stamp,
                             configuration);
        for (const auto& queue : {intermediate, output}) {
          expect(queue->get_output_modifier_flag_manager().is_pressed(modifier_flag::left_shift));
        }
      }

      enqueue(b, event_type::key_up, other);
      enqueue(released, event_type::single, other);
      connector.manipulate(time_stamp,
                           configuration);
      expect(std::ranges::any_of(output->get_entries(),
                                 [&](const auto& entry) {
                                   return entry.get_event().preserves_held_output() &&
                                          entry.get_device_id() == owner;
                                 }));
      for (const auto& key : {shift, d}) {
        expect(std::ranges::count_if(output->get_entries(),
                                     [&](const auto& entry) {
                                       return entry.get_event() == key && entry.get_event_type() == event_type::key_up;
                                     }) == 1);
      }
      for (const auto& queue : {intermediate, output}) {
        expect(queue->get_output_modifier_flag_manager().active_modifier_flags_size() == 0_u);
      }
      output->clear_events();
    }
  };

  "needs_virtual_hid_pointing"_test = [] {
    for (const auto& file_name : {
             std::string("json/needs_virtual_hid_pointing_test1.json"),
             std::string("json/needs_virtual_hid_pointing_test2.json"),
             std::string("json/needs_virtual_hid_pointing_test3.json"),
             std::string("json/needs_virtual_hid_pointing_test4.json"),
             std::string("json/needs_virtual_hid_pointing_test5.json"),
             std::string("json/needs_virtual_hid_pointing_test6.json"),
         }) {
      auto json = krbn::unit_testing::json_helper::load_jsonc(file_name);
      auto manager = std::make_shared<krbn::manipulator::manipulator_manager>();
      for (const auto& j : json) {
        auto parameters = std::make_shared<krbn::core_configuration::details::complex_modifications_parameters>();
        auto m = krbn::manipulator::manipulator_factory::make_manipulator(j,
                                                                          parameters);
        manager->push_back_manipulator(m);
      }

      if (file_name == "json/needs_virtual_hid_pointing_test1.json") {
        expect(!manager->needs_virtual_hid_pointing());
      }
      if (file_name == "json/needs_virtual_hid_pointing_test2.json" ||
          file_name == "json/needs_virtual_hid_pointing_test3.json" ||
          file_name == "json/needs_virtual_hid_pointing_test4.json" ||
          file_name == "json/needs_virtual_hid_pointing_test5.json" ||
          file_name == "json/needs_virtual_hid_pointing_test6.json") {
        expect(manager->needs_virtual_hid_pointing());
      }

      manager = nullptr;
    }
  };

  "mouse_motion_and_wheel_to_key.needs_virtual_hid_pointing"_test = [] {
    for (const auto& test : krbn::unit_testing::json_helper::load_jsonc("json/mouse_motion_and_wheel_to_key_needs_virtual_hid_pointing.jsonc")) {
      auto parameters = std::make_shared<krbn::core_configuration::details::complex_modifications_parameters>();
      auto m = krbn::manipulator::manipulator_factory::make_manipulator(test.at("input"), parameters);
      krbn::manipulator::manipulator_manager manager;
      manager.push_back_manipulator(m);
      expect(manager.needs_virtual_hid_pointing() == test.at("expected").get<bool>()) << test;
    }
  };

  "uses_caps_lock_led_override"_test = [] {
    for (const auto& test : krbn::unit_testing::json_helper::load_jsonc("json/uses_caps_lock_led_override.jsonc")) {
      auto parameters = std::make_shared<krbn::core_configuration::details::complex_modifications_parameters>();
      auto m = krbn::manipulator::manipulator_factory::make_manipulator(test.at("input"), parameters);
      krbn::manipulator::manipulator_manager manager;
      manager.push_back_manipulator(m);

      expect(manager.uses_caps_lock_led_override() == test.at("expected").get<bool>()) << test;

      manager.invalidate_manipulators();
      expect(!manager.uses_caps_lock_led_override());
    }
  };
}
