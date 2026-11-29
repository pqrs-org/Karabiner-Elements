#pragma once

#include "../../types.hpp"
#include "event_sender.hpp"
#include "from_event_definition.hpp"
#include <algorithm>
#include <pqrs/json.hpp>
#include <vector>

namespace krbn::manipulator::manipulators::basic {
class to_if_other_key_pressed final {
public:
  class entry final {
  public:
    explicit entry(const nlohmann::json& json) {
      pqrs::json::requires_object(json, "json");

      for (const auto& [key, value] : json.items()) {
        if (key == "other_keys") {
          pqrs::json::requires_array(value, "`" + key + "`");

          for (const auto& j : value) {
            other_keys_.push_back(std::make_shared<from_event_definition>(j));
          }

        } else if (key == "to") {
          pqrs::json::requires_array(value, "`" + key + "`");

          for (const auto& j : value) {
            to_.push_back(std::make_shared<to_event_definition>(j));
          }

        } else {
          throw pqrs::json::unmarshal_error(fmt::format("unknown key `{0}` in `{1}`",
                                                        key,
                                                        pqrs::json::dump_for_error_message(json)));
        }
      }
    }

    [[nodiscard]] const std::vector<pqrs::not_null_shared_ptr_t<from_event_definition>>& get_other_keys() const {
      return other_keys_;
    }

    [[nodiscard]] const to_event_definitions& get_to() const {
      return to_;
    }

  private:
    friend class to_if_other_key_pressed;
    std::vector<pqrs::not_null_shared_ptr_t<from_event_definition>> other_keys_;
    to_event_definitions to_;
  };

  explicit to_if_other_key_pressed(const nlohmann::json& json) {
    pqrs::json::requires_array(json, "json");

    for (const auto& j : json) {
      entries_.push_back(std::make_shared<entry>(j));
    }
  }

  ~to_if_other_key_pressed() {
  }

  [[nodiscard]] const std::vector<pqrs::not_null_shared_ptr_t<entry>>& get_entries() const {
    return entries_;
  }

  void setup(const std::shared_ptr<pipeline_output_state::match>& owner) {
    owner_ = owner;
  }

  void handle_from_key_up(const event_queue::entry& input,
                          pipeline_output_state::match& owner,
                          absolute_time_duration& delay,
                          event_queue::queue& queue) {
    if (auto replacement = owner.take_replacement()) {
      pipeline_output_state::close_current_output(replacement->get_output(),
                                                  input,
                                                  delay,
                                                  queue);
    }

    if (owner_.lock().get() == &owner) {
      owner_.reset();
    }
  }

  [[nodiscard]] event_sender::to_if_alone_cancellation handle_other_key_pressed(
      const event_queue::entry& input,
      event_queue::queue& queue,
      const std::shared_ptr<const pipeline_output_state::session>& output_session) {
    using event_sender::to_if_alone_cancellation;
    if (input.get_event_type() != event_type::key_down) {
      return to_if_alone_cancellation::not_required;
    }

    auto owner = owner_.lock();
    if (!owner || owner->get_from_events().empty() || owner->get_replacement()) {
      return to_if_alone_cancellation::not_required;
    }

    const auto output_device_id = owner->get_output_device_id();
    if (!output_device_id) {
      return to_if_alone_cancellation::not_required;
    }

    const auto modifier_flags = queue.make_modifier_flags_for_matching(input);
    for (const auto& entry : entries_) {
      auto other_key = std::ranges::find_if(entry->get_other_keys(),
                                            [&](const auto& definition) {
                                              return from_event_definition::test_event(input.get_event(), *definition);
                                            });
      if (other_key == entry->get_other_keys().end()) {
        continue;
      }

      auto mandatory_modifiers = (*other_key)->get_from_modifiers_definition().test_modifiers(modifier_flags);
      if (!mandatory_modifiers) {
        continue;
      }

      auto replacement = std::make_unique<pipeline_output_state::match>(
          std::vector{manipulators::from_event(input)},
          *mandatory_modifiers,
          input.get_event_time_stamp().get_time_stamp(),
          *output_device_id,
          pipeline_output_state::modifier_snapshot{},
          queue.make_output_only_modifier_flags_for_manipulation(input));

      absolute_time_duration delay(0);
      pipeline_output_state::close_current_output(owner->get_output(),
                                                  input,
                                                  delay,
                                                  queue);

      const conditions::condition_context condition_context{
          .device_id = *output_device_id,
          .state = input.get_state(),
      };
      const auto cancellation = event_sender::post_key_down_output(
          entry->get_to(),
          condition_context,
          *replacement,
          output_session,
          input,
          *output_device_id,
          delay,
          queue);
      owner->set_replacement(std::move(replacement));
      return cancellation;
    }
    return to_if_alone_cancellation::not_required;
  }

  [[nodiscard]] bool needs_virtual_hid_pointing() const {
    return any_output_definition_matches([](const auto& definition) {
      return definition.needs_virtual_hid_pointing();
    });
  }

  [[nodiscard]] bool uses_caps_lock_led_override() const {
    return any_output_definition_matches([](const auto& definition) {
      return definition.uses_caps_lock_led_override();
    });
  }

private:
  template <typename Predicate>
  [[nodiscard]] bool any_output_definition_matches(const Predicate& predicate) const {
    for (const auto& entry : entries_) {
      if (manipulator::any_event_definition_matches(predicate,
                                                    entry->get_to())) {
        return true;
      }
    }
    return false;
  }

  std::vector<pqrs::not_null_shared_ptr_t<entry>> entries_;
  std::weak_ptr<pipeline_output_state::match> owner_;
};
} // namespace krbn::manipulator::manipulators::basic
