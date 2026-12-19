#pragma once

#include "event_queue.hpp"
#include "event_queue/input_press_tracker.hpp"
#include "json_utility.hpp"
#include "manipulator/condition_factory.hpp"
#include "manipulator/manipulator_factory.hpp"
#include "manipulator/manipulator_manager.hpp"
#include "manipulator/manipulator_managers_connector.hpp"
#include "manipulator/manipulators/post_event_to_virtual_devices/post_event_to_virtual_devices.hpp"
#include <algorithm>
#include <boost/ut.hpp>
#include <filesystem>
#include <fstream>
#include <pqrs/json.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/signal.hpp>
#include <pqrs/thread_wait.hpp>
#include <stdexcept>
#include <string_view>

namespace krbn::unit_testing {
using namespace boost::ut;
using namespace boost::ut::literals;

class manipulator_helper final : pqrs::dispatcher::dispatcher_client {

public:
  manipulator_helper(pqrs::not_null_shared_ptr_t<pqrs::dispatcher::pseudo_time_source> pseudo_time_source,
                     std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher),
        pseudo_time_source_(std::move(pseudo_time_source)) {}

  ~manipulator_helper() override {
    detach_from_dispatcher();
  }

  enum class result_type {
    event_queue,
    virtual_device_reports,
  };

  void run_tests(const std::filesystem::path& test_cases_directory,
                 result_type expected_result_type,
                 bool overwrite_expected_results = false) {
    logger::get_logger()->info("krbn::unit_testing::manipulator_helper::run_tests");

    constexpr std::string_view input_suffix = "_input.jsonc";
    std::vector<std::filesystem::path> input_paths;
    for (const auto& entry : std::filesystem::directory_iterator(test_cases_directory)) {
      if (entry.is_regular_file() && entry.path().filename().string().ends_with(input_suffix)) {
        input_paths.push_back(entry.path());
      }
    }
    if (input_paths.empty()) {
      throw std::runtime_error("No test inputs in " + test_cases_directory.string());
    }
    std::sort(input_paths.begin(), input_paths.end());

    for (const auto& input_path : input_paths) {
      logger::get_logger()->info("{}", input_path.string());

      auto result_path = input_path;
      auto filename = input_path.filename().string();
      filename.replace(filename.size() - input_suffix.size(), input_suffix.size(), "_result.json");
      result_path.replace_filename(filename);

      std::ifstream input_stream(input_path);
      if (!input_stream) {
        throw std::runtime_error("Could not read " + input_path.string());
      }
      const auto input = json_utility::parse_jsonc(input_stream);
      const auto& rule_stages = input.at("000-rules").get_ref<const nlohmann::json::array_t&>();
      const auto& input_events = input.at("001-events").get_ref<const nlohmann::json::array_t&>();

      now_ = absolute_time_point(0);
      pseudo_time_source_->set_now(pqrs::dispatcher::time_point(std::chrono::milliseconds(0)));

      auto core_configuration = std::make_shared<krbn::core_configuration::core_configuration>();
      auto notification_message_manager = std::make_shared<krbn::notification_message_manager>(weak_dispatcher_);
      auto caps_lock_led_override_manager = std::make_shared<krbn::caps_lock_led_override_manager>(weak_dispatcher_);
      auto connector = std::make_shared<manipulator::manipulator_managers_connector>();
      auto manipulator_managers = std::make_shared<std::vector<pqrs::not_null_shared_ptr_t<manipulator::manipulator_manager>>>();
      auto event_queues = std::make_shared<std::vector<pqrs::not_null_shared_ptr_t<event_queue::queue>>>();
      std::shared_ptr<krbn::manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices> post_event_to_virtual_devices_manipulator;

      // Build manipulators

      // Each nested array defines one manipulator manager in pipeline order.
      for (const auto& stage : rule_stages) {
        manipulator_managers->push_back(std::make_shared<manipulator::manipulator_manager>());

        for (const auto& j : stage.get_ref<const nlohmann::json::array_t&>()) {
          auto parameters = std::make_shared<core_configuration::details::complex_modifications_parameters>();
          if (auto values = j.find("parameters"); values != j.end()) {
            parameters->update(*values, core_configuration::error_handling::loose);
          }
          auto m = manipulator::manipulator_factory::make_manipulator(j,
                                                                      parameters,
                                                                      weak_dispatcher_);

          if (auto conditions = j.find("conditions"); conditions != j.end() && conditions->is_array()) {
            for (const auto& c : *conditions) {
              m->push_back_condition(krbn::manipulator::condition_factory::make_condition(c));
            }
          }

          manipulator_managers->back()->push_back_manipulator(m);
        }

        if (event_queues->empty()) {
          // input queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          // complex modifications applied event queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          connector->emplace_back_connection(pqrs::make_weak(manipulator_managers->back()),
                                             pqrs::make_weak((*event_queues)[0]),
                                             pqrs::make_weak((*event_queues)[1]));
        } else {
          // complex modifications applied event queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          connector->emplace_back_connection(pqrs::make_weak(manipulator_managers->back()),
                                             pqrs::make_weak(event_queues->back()));
        }
      }

      //
      // fn function keys
      //

      {
        manipulator_managers->push_back(std::make_shared<manipulator::manipulator_manager>());

        //
        // f10 -> mute
        //

        auto from_json = nlohmann::json::object({
            {"key_code", "f10"},
            {"modifiers", nlohmann::json::object({
                              {"optional", nlohmann::json::array({"any"})},
                          })},
        });

        auto to_json = nlohmann::json::object({
            {"consumer_key_code", "mute"},
        });
        std::vector<pqrs::not_null_shared_ptr_t<manipulator::to_event_definition>> to_event_definitions;
        to_event_definitions.push_back(std::make_shared<manipulator::to_event_definition>(to_json));

        auto m = std::make_shared<manipulator::manipulators::basic::basic>(manipulator::manipulators::basic::from_event_definition(from_json),
                                                                           to_event_definitions,
                                                                           weak_dispatcher_);
        m->push_back_condition(manipulator::condition_factory::make_event_changed_if_condition(false));

        manipulator_managers->back()->push_back_manipulator(m);

        if (event_queues->empty()) {
          // input queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          // fn function keys applied event queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          connector->emplace_back_connection(pqrs::make_weak(manipulator_managers->back()),
                                             pqrs::make_weak((*event_queues)[0]),
                                             pqrs::make_weak((*event_queues)[1]));
        } else {
          // fn function keys applied event queue
          event_queues->push_back(std::make_shared<event_queue::queue>());
          connector->emplace_back_connection(pqrs::make_weak(manipulator_managers->back()),
                                             pqrs::make_weak(event_queues->back()));
        }
      }

      if (expected_result_type == result_type::virtual_device_reports) {
        post_event_to_virtual_devices_manipulator =
            std::make_shared<krbn::manipulator::manipulators::post_event_to_virtual_devices::post_event_to_virtual_devices>(
                std::weak_ptr<krbn::console_user_server_peer>(),
                notification_message_manager,
                caps_lock_led_override_manager,
                weak_dispatcher_);

        manipulator_managers->push_back(std::make_shared<manipulator::manipulator_manager>());
        manipulator_managers->back()->push_back_manipulator(post_event_to_virtual_devices_manipulator);

        // posted_event_queue
        event_queues->push_back(std::make_shared<event_queue::queue>());
        connector->emplace_back_connection(pqrs::make_weak(manipulator_managers->back()),
                                           pqrs::make_weak(event_queues->back()));
      }

      expect(!event_queues->empty());

      // Run manipulators

      pqrs::signal_slot::scoped_connection input_event_arrived_connection = krbn_notification_center::get_instance().input_event_arrived.connect([this, core_configuration, connector] {
        connector->manipulate(now_,
                              core_configuration);
      });

      bool pause_manipulation = false;
      event_queue::input_press_tracker input_presses;

      for (const auto& j : input_events) {
        enqueue_to_dispatcher([this, core_configuration, connector, event_queues, post_event_to_virtual_devices_manipulator, j, &pause_manipulation, &input_presses] {
          if (auto s = krbn::json_utility::find_optional<std::string>(j, "action")) {
            if (*s == "invalidate_manipulators") {
              connector->invalidate_manipulators();
            } else if (*s == "invoke_dispatcher") {
              if (auto t = krbn::json_utility::find_optional<uint64_t>(j, "time_stamp")) {
                advance_now(std::chrono::milliseconds(*t));
              }
            } else if (*s == "manipulate") {
              absolute_time_point time_stamp(0);
              if (auto t = krbn::json_utility::find_optional<uint64_t>(j, "time_stamp")) {
                auto ms = std::chrono::milliseconds(*t);
                time_stamp = absolute_time_point(0) +
                             pqrs::osx::chrono::make_absolute_time_duration(ms);
                advance_now(ms);
              }

              connector->manipulate(time_stamp,
                                    core_configuration);
            }

          } else if (auto v = krbn::json_utility::find_optional<bool>(j, "pause_manipulation")) {
            pause_manipulation = *v;
            if (!pause_manipulation) {
              if (core_configuration->get_global_configuration().get_reorder_same_timestamp_input_events_to_prioritize_modifiers()) {
                event_queues->front()->sort_events();
              }
              connector->manipulate(now_,
                                    core_configuration);
            }

          } else if (auto v = krbn::json_utility::find_optional<bool>(j, "reorder_same_timestamp_input_events_to_prioritize_modifiers")) {
            core_configuration->get_global_configuration().set_reorder_same_timestamp_input_events_to_prioritize_modifiers(*v);

          } else if (auto v = krbn::json_utility::find_optional<int>(j, "delay_milliseconds_before_sleep_shortcut")) {
            core_configuration->get_global_configuration().set_delay_milliseconds_before_sleep_shortcut(*v);
            if (post_event_to_virtual_devices_manipulator) {
              post_event_to_virtual_devices_manipulator->set_sleep_shortcut_delay(
                  std::chrono::milliseconds(core_configuration->get_global_configuration().get_delay_milliseconds_before_sleep_shortcut()));
            }

          } else {
            auto parameters = event_queue::entry::make_parameters_from_json(j);
            if (parameters.event.get_type() == event_queue::event::type::device_ungrabbed) {
              input_presses.erase_device(parameters.device_id);
              parameters.event = connector->prepare_device_ungrabbed(parameters.device_id);
            }
            if (auto press = input_presses.track(parameters.device_id,
                                                 parameters.event,
                                                 parameters.event_type)) {
              if (parameters.press_tracking.is_output_only_modifier()) {
                parameters.press_tracking = event_queue::press_tracking_data::make_output_only_modifier_adjustment(*press);
              } else {
                parameters.press_tracking = *press;
              }
            }

            if (parameters.event.get_type() == event_queue::event::type::cgeventtap_fallback_secure_input_started) {
              parameters.event = connector->prepare_cgeventtap_fallback_secure_input_started(parameters.device_id);
              input_presses.push_cgeventtap_fallback_secure_input_started(*event_queues->front(), parameters);
            } else {
              // Some fixtures deliberately inject an unmatched release.
              event_queues->front()->emplace_back_entry(parameters);
            }

            advance_now(pqrs::osx::chrono::make_milliseconds(parameters.event_time_stamp.get_time_stamp() - absolute_time_point(0)));

            if (!pause_manipulation) {
              if (core_configuration->get_global_configuration().get_reorder_same_timestamp_input_events_to_prioritize_modifiers()) {
                event_queues->front()->sort_events();
              }
              connector->manipulate(now_,
                                    core_configuration);
            }
          }
        });

        // Wait immediate queues

        flush_immediate_dispatcher_jobs();

        if (auto s = krbn::json_utility::find_optional<std::string>(j, "action")) {
          if (*s == "invoke_dispatcher") {
            if (auto t = krbn::json_utility::find_optional<uint64_t>(j, "time_stamp")) {
              auto ms = std::chrono::milliseconds(*t);

              enqueue_to_dispatcher([this, ms] {
                advance_now(ms);
              });

              auto wait = pqrs::make_thread_wait();
              enqueue_to_dispatcher(
                  [wait] {
                    wait->notify();
                  },
                  pqrs::dispatcher::time_point(std::chrono::milliseconds(0)) + ms);
              wait->wait_notice();
            }
          }
        }
      }

      // Test the result

      nlohmann::json actual;
      if (post_event_to_virtual_devices_manipulator) {
        actual = post_event_to_virtual_devices_manipulator->get_queue().get_events();
      } else {
        expect(event_queues->front()->get_entries().empty()) << input_path.string();
        actual = event_queues->back()->get_entries();
      }

      if (overwrite_expected_results) {
        std::ofstream ofs(result_path);
        ofs << actual.dump(4) << '\n';
        ofs.close();
        if (!ofs) {
          throw std::runtime_error("Could not write " + result_path.string());
        }
      }

      std::ifstream ifs(result_path);
      if (!ifs) {
        throw std::runtime_error("Could not read " + result_path.string());
      }
      const auto expected = json_utility::parse_jsonc(ifs);
      expect(actual.dump() == expected.dump()) << result_path.string();

      input_event_arrived_connection.reset();

      manipulator_managers->clear();
      post_event_to_virtual_devices_manipulator = nullptr;
    }

    logger::get_logger()->info("krbn::unit_testing::manipulator_helper::run_tests finished");
  }

private:
  void flush_immediate_dispatcher_jobs(std::size_t rounds = 4) {
    // Flush immediate dispatcher jobs, including a few levels of follow-up
    // immediate jobs enqueued by those jobs. This does not wait for future
    // scheduled jobs.
    for (std::size_t i = 0; i < rounds; ++i) {
      auto wait = pqrs::make_thread_wait();

      enqueue_to_dispatcher([wait] {
        wait->notify();
      });

      wait->wait_notice();
    }
  }

  void advance_now(std::chrono::milliseconds ms) {
    if (pqrs::dispatcher::time_point(ms) > pseudo_time_source_->now()) {
      pseudo_time_source_->set_now(pqrs::dispatcher::time_point(ms));
      now_ = absolute_time_point(0) + pqrs::osx::chrono::make_absolute_time_duration(ms);
    }
  }

  pqrs::not_null_shared_ptr_t<pqrs::dispatcher::pseudo_time_source> pseudo_time_source_;
  absolute_time_point now_;
};
} // namespace krbn::unit_testing
