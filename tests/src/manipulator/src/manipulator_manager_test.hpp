#include "../../share/json_helper.hpp"
#include "../../share/manipulator_helper.hpp"
#include <algorithm>
#include <boost/ut.hpp>
#include <numeric>
#include <pqrs/gsl.hpp>

namespace {
class deferred_modifier_key_up_events_test_manipulator final : public krbn::manipulator::manipulators::base {
public:
  deferred_modifier_key_up_events_test_manipulator(std::shared_ptr<std::size_t> post_count,
                                                   std::shared_ptr<std::size_t> cancellation_count)
      : post_count_(post_count),
        cancellation_count_(cancellation_count) {
  }

  bool already_manipulated(const krbn::event_queue::entry&) override {
    return false;
  }

  void post_deferred_modifier_key_up_events(const krbn::event_queue::entry&,
                                            krbn::event_queue::queue&,
                                            const krbn::manipulator::manipulators::deferred_modifier_key_up_event_filter&) override {
    ++*post_count_;
  }

  void cancel_to_if_alone(const krbn::event_queue::entry&) override {
    ++*cancellation_count_;
  }

  krbn::manipulator::manipulate_result manipulate(krbn::event_queue::entry&,
                                                  const krbn::event_queue::queue&,
                                                  std::shared_ptr<krbn::event_queue::queue>,
                                                  krbn::absolute_time_point,
                                                  std::shared_ptr<const krbn::manipulator::manipulators::deferred_output_session>) override {
    return krbn::manipulator::manipulate_result::passed;
  }

  bool active() const override {
    return false;
  }

  bool needs_virtual_hid_pointing() const override {
    return false;
  }

  bool uses_caps_lock_led_override() const override {
    return false;
  }

  void handle_device_keys_and_pointing_buttons_are_released_event(const krbn::event_queue::entry&,
                                                                  krbn::event_queue::queue&) override {
  }

  void handle_device_ungrabbed_event(krbn::device_id,
                                     const krbn::event_queue::queue&,
                                     krbn::absolute_time_point) override {
  }

  void handle_pointing_device_event_from_event_tap(const krbn::event_queue::entry&,
                                                   krbn::event_queue::queue&) override {
  }

private:
  std::shared_ptr<std::size_t> post_count_;
  std::shared_ptr<std::size_t> cancellation_count_;
};
} // namespace

void run_manipulator_manager_test() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "manipulator.manipulator_manager"_test = [] {
    auto helper = std::make_unique<krbn::unit_testing::manipulator_helper>();
    helper->run_tests(krbn::unit_testing::json_helper::load_jsonc("json/manipulator_manager/tests.json"));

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
        .original_event = event,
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
        .original_event = event,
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
        .original_event = event,
        .state = krbn::event_queue::state::original,
    });
    event_queues[0]->emplace_back_entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(2000)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .event_integer_value = krbn::event_integer_value::value_t(1),
        .original_event = event,
        .state = krbn::event_queue::state::original,
    });

    expect(connector.min_input_event_time_stamp() == krbn::absolute_time_point(3000));

    // ----------------------------------------
    manipulator_managers.clear();
  };

  "deferred output session callback uses the current manipulators"_test = [] {
    auto manager = std::make_shared<krbn::manipulator::manipulator_manager>();
    auto callbacks = manager->make_deferred_output_session_callbacks();
    auto post_count = std::make_shared<std::size_t>(0);
    auto cancellation_count = std::make_shared<std::size_t>(0);

    auto event = krbn::event_queue::event(krbn::momentary_switch_event(
        pqrs::hid::usage_page::keyboard_or_keypad,
        pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    krbn::event_queue::entry entry({
        .device_id = krbn::device_id(1),
        .event_time_stamp = krbn::event_queue::event_time_stamp(krbn::absolute_time_point(0)),
        .event = event,
        .event_type = krbn::event_type::key_down,
        .original_event = event,
        .state = krbn::event_queue::state::original,
    });
    krbn::event_queue::queue queue;

    callbacks.post_deferred_modifier_key_up_events(entry, queue, {});
    callbacks.cancel_to_if_alone(entry);
    expect(*post_count == 0_i);
    expect(*cancellation_count == 0_i);

    manager->push_back_manipulator(
        std::make_shared<deferred_modifier_key_up_events_test_manipulator>(post_count,
                                                                           cancellation_count));

    callbacks.post_deferred_modifier_key_up_events(entry, queue, {});
    callbacks.cancel_to_if_alone(entry);
    expect(*post_count == 1_i);
    expect(*cancellation_count == 1_i);

    manager->invalidate_manipulators();
    callbacks.post_deferred_modifier_key_up_events(entry, queue, {});
    callbacks.cancel_to_if_alone(entry);
    expect(*post_count == 1_i);
    expect(*cancellation_count == 1_i);

    manager = nullptr;
    callbacks.post_deferred_modifier_key_up_events(entry, queue, {});
    callbacks.cancel_to_if_alone(entry);
    expect(*post_count == 1_i);
    expect(*cancellation_count == 1_i);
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
    auto original = event(momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                                 pqrs::hid::usage::keyboard_or_keypad::keyboard_1));
    auto control = event(momentary_switch_event(modifier_flag::left_control));
    entry::parameters key{
        .device_id = device_id(1),
        .event = control,
        .original_event = original,
        .state = state::manipulated,
        .output_only_modifier = true,
    };
    auto post = [&](event_type type, const deferred_modifier_release_id& release_id) {
      key.event_type = type;
      key.deferred_modifier_release_id = release_id;
      input->emplace_back_entry(key);
      manager->manipulate(input, output, absolute_time_point(0), configuration);
      key.deferred_modifier_release_id.reset();
    };

    auto first = std::make_shared<const deferred_modifier_release>();
    auto second = std::make_shared<const deferred_modifier_release>();
    std::weak_ptr<const deferred_modifier_release> first_lifetime = first;
    std::weak_ptr<const deferred_modifier_release> second_lifetime = second;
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
        std::vector<deferred_modifier_release_id> release_ids;
        std::vector<std::weak_ptr<const deferred_modifier_release>> lifetimes;
        for (std::size_t i = 0; i < count; ++i) {
          release_ids.push_back(std::make_shared<const deferred_modifier_release>());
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
    auto time_stamp = absolute_time_point(0);
    auto post = [&](const event& key, event_type type) {
      time_stamp += absolute_time_duration(10);
      queues.front()->emplace_back_entry({
          .device_id = device,
          .event_time_stamp = event_time_stamp(time_stamp),
          .event = key,
          .event_type = type,
          .original_event = key,
      });
      connector.manipulate(time_stamp, configuration);
      queues.back()->clear_events();
    };

    // Keep a physical key held on the same device throughout the trials.
    post(f12, event_type::key_down);
    for (int trial = 0; trial < 3; ++trial) {
      post(one, event_type::key_down);
      const entry source({.device_id = device, .event = one, .original_event = one});
      std::vector<std::weak_ptr<const deferred_modifier_release>> lifetimes;
      {
        deferred_modifier_release_ids release_ids;
        const std::unordered_set<modifier_flag> modifiers{
            modifier_flag::left_control, modifier_flag::left_shift,
            modifier_flag::left_command, modifier_flag::left_option};
        for (const auto& queue : queues) {
          release_ids.merge(queue->find_deferred_modifier_releases(source, modifiers));
        }
        expect(release_ids.size() == 6_u);
        for (const auto& release_id : release_ids) {
          lifetimes.emplace_back(release_id);
        }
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
