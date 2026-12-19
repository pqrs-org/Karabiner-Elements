#pragma once

#include "../../../keyboard_suppression.hpp"
#include "../../../pressed_keys_manager.hpp"
#include "console_user_server_peer.hpp"
#include "keyboard_repeat_detector.hpp"
#include "types.hpp"
#include "virtual_hid_device_utility.hpp"
#include <algorithm>
#include <chrono>
#include <pqrs/dispatcher.hpp>
#include <pqrs/karabiner/driverkit/virtual_hid_device_service.hpp>
#include <pqrs/osx/input_source_selector.hpp>
#include <variant>

namespace krbn::manipulator::manipulators::post_event_to_virtual_devices {
class queue final : pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_guard_{*this};

public:
  class event final {
  public:
    enum class type {
      keyboard_input,
      consumer_input,
      apple_vendor_top_case_input,
      apple_vendor_keyboard_input,
      generic_desktop_input,
      pointing_input,
      shell_command,
      send_user_command,
      select_input_source,
      software_function,
    };

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::keyboard_input& value,
          absolute_time_point time_stamp,
          const std::pair<momentary_switch_event, event_type>& posted_momentary_switch_event)
        : type_(type::keyboard_input),
          value_(value),
          time_stamp_(time_stamp),
          posted_momentary_switch_event_(posted_momentary_switch_event) {
    }

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::consumer_input& value,
          absolute_time_point time_stamp,
          const std::pair<momentary_switch_event, event_type>& posted_momentary_switch_event)
        : type_(type::consumer_input),
          value_(value),
          time_stamp_(time_stamp),
          posted_momentary_switch_event_(posted_momentary_switch_event) {
    }

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_top_case_input& value,
          absolute_time_point time_stamp,
          const std::pair<momentary_switch_event, event_type>& posted_momentary_switch_event)
        : type_(type::apple_vendor_top_case_input),
          value_(value),
          time_stamp_(time_stamp),
          posted_momentary_switch_event_(posted_momentary_switch_event) {
    }

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_keyboard_input& value,
          absolute_time_point time_stamp,
          const std::pair<momentary_switch_event, event_type>& posted_momentary_switch_event)
        : type_(type::apple_vendor_keyboard_input),
          value_(value),
          time_stamp_(time_stamp),
          posted_momentary_switch_event_(posted_momentary_switch_event) {
    }

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::generic_desktop_input& value,
          absolute_time_point time_stamp,
          const std::pair<momentary_switch_event, event_type>& posted_momentary_switch_event)
        : type_(type::generic_desktop_input),
          value_(value),
          time_stamp_(time_stamp),
          posted_momentary_switch_event_(posted_momentary_switch_event) {
    }

    event(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input& value,
          absolute_time_point time_stamp)
        : type_(type::pointing_input),
          value_(value),
          time_stamp_(time_stamp) {
    }

    static event make_shell_command_event(const std::string& shell_command,
                                          absolute_time_point time_stamp) {
      event e;
      e.type_ = type::shell_command;
      e.value_ = shell_command;
      e.time_stamp_ = time_stamp;
      return e;
    }

    static event make_send_user_command_event(const nlohmann::json& user_command,
                                              absolute_time_point time_stamp) {
      event e;
      e.type_ = type::send_user_command;
      e.value_ = user_command;
      e.time_stamp_ = time_stamp;
      return e;
    }

    static event make_select_input_source_event(const std::vector<pqrs::osx::input_source_selector::specifier>& input_source_specifiers,
                                                absolute_time_point time_stamp) {
      event e;
      e.type_ = type::select_input_source;
      e.value_ = input_source_specifiers;
      e.time_stamp_ = time_stamp;
      return e;
    }

    static event make_software_function_event(const software_function& software_function,
                                              absolute_time_point time_stamp) {
      event e;
      e.type_ = type::software_function;
      e.value_ = software_function;
      e.time_stamp_ = time_stamp;
      return e;
    }

    nlohmann::json to_json() const {
      nlohmann::json json;
      json["type"] = to_c_string(type_);

      // Use round instead of pqrs::osx::chrono::make_milliseconds, which uses duration_cast
      // and truncates fractional milliseconds. Conversion from Mach absolute time can produce
      // a value slightly below an exact millisecond boundary (e.g., 524.999... ms for 525 ms).
      json["time_stamp"] = std::chrono::round<std::chrono::milliseconds>(
                               pqrs::osx::chrono::make_nanoseconds(time_stamp_ - absolute_time_point(0)))
                               .count();

      switch (type_) {
        case type::keyboard_input:
          if (auto v = get_keyboard_input()) {
            json["keyboard_input"]["modifiers"] = v->modifiers;
            json["keyboard_input"]["keys"] = virtual_hid_device_utility::to_json(v->keys,
                                                                                 pqrs::hid::usage_page::keyboard_or_keypad);
          }
          break;

        case type::consumer_input:
          if (auto v = get_consumer_input()) {
            json["consumer_input"]["keys"] = virtual_hid_device_utility::to_json(v->keys,
                                                                                 pqrs::hid::usage_page::consumer);
          }
          break;

        case type::apple_vendor_top_case_input:
          if (auto v = get_apple_vendor_top_case_input()) {
            json["apple_vendor_top_case_input"]["keys"] = virtual_hid_device_utility::to_json(v->keys,
                                                                                              pqrs::hid::usage_page::apple_vendor_top_case);
          }
          break;

        case type::apple_vendor_keyboard_input:
          if (auto v = get_apple_vendor_keyboard_input()) {
            json["apple_vendor_keyboard_input"]["keys"] = virtual_hid_device_utility::to_json(v->keys,
                                                                                              pqrs::hid::usage_page::apple_vendor_keyboard);
          }
          break;

        case type::generic_desktop_input:
          if (auto v = get_generic_desktop_input()) {
            json["generic_desktop_input"]["keys"] = virtual_hid_device_utility::to_json(v->keys,
                                                                                        pqrs::hid::usage_page::generic_desktop);
          }
          break;

        case type::pointing_input:
          if (auto v = get_pointing_input()) {
            json["pointing_input"]["buttons"] = v->buttons;
            json["pointing_input"]["x"] = static_cast<int>(v->x);
            json["pointing_input"]["y"] = static_cast<int>(v->y);
            json["pointing_input"]["vertical_wheel"] = static_cast<int>(v->vertical_wheel);
            json["pointing_input"]["horizontal_wheel"] = static_cast<int>(v->horizontal_wheel);
          }
          break;

        case type::shell_command:
          if (auto v = get_shell_command()) {
            json["shell_command"] = *v;
          }
          break;

        case type::send_user_command:
          if (auto v = get_user_command()) {
            json["user_command"] = *v;
          }
          break;

        case type::select_input_source:
          if (auto v = get_input_source_specifiers()) {
            json["input_source_specifiers"] = *v;
          }
          break;

        case type::software_function:
          if (auto v = get_software_function()) {
            json["software_function"] = *v;
          }
          break;
      }

      return json;
    }

    [[nodiscard]] type get_type() const {
      return type_;
    }

    [[nodiscard]] bool is_hid_report() const {
      return posted_momentary_switch_event_.has_value() || type_ == type::pointing_input;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::keyboard_input> get_keyboard_input() const {
      if (type_ == type::keyboard_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::keyboard_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::consumer_input> get_consumer_input() const {
      if (type_ == type::consumer_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::consumer_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_top_case_input> get_apple_vendor_top_case_input() const {
      if (type_ == type::apple_vendor_top_case_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_top_case_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_keyboard_input> get_apple_vendor_keyboard_input() const {
      if (type_ == type::apple_vendor_keyboard_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_keyboard_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::generic_desktop_input> get_generic_desktop_input() const {
      if (type_ == type::generic_desktop_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::generic_desktop_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input> get_pointing_input() const {
      if (type_ == type::pointing_input) {
        return std::get<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string> get_shell_command() const {
      if (type_ == type::shell_command) {
        return std::get<std::string>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<nlohmann::json> get_user_command() const {
      if (type_ == type::send_user_command) {
        return std::get<nlohmann::json>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<std::vector<pqrs::osx::input_source_selector::specifier>> get_input_source_specifiers() const {
      if (type_ == type::select_input_source) {
        return std::get<std::vector<pqrs::osx::input_source_selector::specifier>>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] std::optional<software_function> get_software_function() const {
      if (type_ == type::software_function) {
        return std::get<software_function>(value_);
      }
      return std::nullopt;
    }

    [[nodiscard]] absolute_time_point get_time_stamp() const {
      return time_stamp_;
    }

    [[nodiscard]] std::optional<std::pair<momentary_switch_event, event_type>> get_posted_momentary_switch_event() const {
      return posted_momentary_switch_event_;
    }

    bool operator==(const event& other) const {
      return type_ == other.type_ &&
             value_ == other.value_ &&
             time_stamp_ == other.time_stamp_ &&
             posted_momentary_switch_event_ == other.posted_momentary_switch_event_;
    }

  private:
    event() = default;

    static const char* to_c_string(type t) {
#define TO_C_STRING(TYPE) \
  case type::TYPE:        \
    return #TYPE;

      switch (t) {
        TO_C_STRING(keyboard_input);
        TO_C_STRING(consumer_input);
        TO_C_STRING(apple_vendor_top_case_input);
        TO_C_STRING(apple_vendor_keyboard_input);
        TO_C_STRING(generic_desktop_input);
        TO_C_STRING(pointing_input);
        TO_C_STRING(shell_command);
        TO_C_STRING(send_user_command);
        TO_C_STRING(select_input_source);
        TO_C_STRING(software_function);
      }

      return nullptr;
    }

    type type_;
    std::variant<pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::keyboard_input,
                 pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::consumer_input,
                 pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_top_case_input,
                 pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_keyboard_input,
                 pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::generic_desktop_input,
                 pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input,
                 std::string,                                              // For shell_command
                 nlohmann::json,                                           // For send_user_command
                 std::vector<pqrs::osx::input_source_selector::specifier>, // For select_input_source
                 software_function                                         // For software_function
                 >
        value_;
    absolute_time_point time_stamp_;
    std::optional<std::pair<momentary_switch_event, event_type>> posted_momentary_switch_event_;
  };

  queue(pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager,
        pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression,
        std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher)
      : dispatcher_client(weak_dispatcher),
        virtual_hid_keyboard_pressed_keys_manager_(virtual_hid_keyboard_pressed_keys_manager),
        keyboard_suppression_(keyboard_suppression) {
    dispatcher_client_constructor_guard_.initialize();
  }

  queue(pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager,
        pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression)
      : queue(std::move(virtual_hid_keyboard_pressed_keys_manager),
              std::move(keyboard_suppression),
              pqrs::dispatcher::extra::get_shared_dispatcher()) {}

  ~queue() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] const std::vector<event>& get_events() const {
    return events_;
  }

  [[nodiscard]] const keyboard_repeat_detector& get_keyboard_repeat_detector() const {
    return keyboard_repeat_detector_;
  }

  void set_cgeventtap_fallback_enabled(bool value) {
    cgeventtap_fallback_enabled_ = value;
  }

  void set_keyboard_reports_enabled(bool enabled) {
    if (keyboard_reports_enabled_ == enabled) {
      return;
    }

    keyboard_reports_enabled_ = enabled;
    if (!enabled) {
      // Each keyboard report has a key transition, including consumer and vendor reports.
      std::erase_if(events_, [](const auto& event) {
        return event.get_posted_momentary_switch_event().has_value();
      });
      keyboard_repeat_detector_.clear();
      update_last_report_time_stamp_after_discard();
    }
  }

  void set_pointing_reports_enabled(bool enabled) {
    if (pointing_reports_enabled_ == enabled) {
      return;
    }

    pointing_reports_enabled_ = enabled;
    if (!enabled) {
      std::erase_if(events_, [](const auto& queued_event) {
        return queued_event.get_type() == event::type::pointing_input;
      });
      update_last_report_time_stamp_after_discard();
    }
  }

  void emplace_back_key_event(const pqrs::hid::usage_pair& usage_pair,
                              event_type event_type,
                              absolute_time_point time_stamp) {
    momentary_switch_event mse(usage_pair);

    if (keyboard_reports_enabled_) {
      adjust_time_stamp(time_stamp,
                        event_type,
                        mse.modifier_flag());
    }

    // Track logical key state during recreation so paired releases and modifier
    // changes still update the report contents used after the keyboard returns.
    const auto enqueue_report = [&](const auto& report) {
      if (keyboard_reports_enabled_) {
        events_.emplace_back(report, time_stamp, std::make_pair(mse, event_type));
      }
    };

    auto usage_page = usage_pair.get_usage_page();
    auto usage = usage_pair.get_usage();

    if (usage_page == pqrs::hid::usage_page::keyboard_or_keypad) {
      bool modify_keys = true;

      if (auto m = mse.make_modifier_flag()) {
        if (auto modifier = make_hid_report_modifier(*m)) {
          switch (event_type) {
            case event_type::key_down:
              keyboard_input_.modifiers.insert(*modifier);
              modify_keys = false;
              break;

            case event_type::key_up:
              keyboard_input_.modifiers.erase(*modifier);
              modify_keys = false;
              break;

            case event_type::single:
              // Do nothing
              break;
          }
        }
      }

      if (modify_keys) {
        switch (event_type) {
          case event_type::key_down:
            keyboard_input_.keys.insert(type_safe::get(usage));
            break;

          case event_type::key_up:
            keyboard_input_.keys.erase(type_safe::get(usage));
            break;

          case event_type::single:
            // Do nothing
            break;
        }
      }

      enqueue_report(keyboard_input_);

    } else if (usage_page == pqrs::hid::usage_page::consumer) {
      switch (event_type) {
        case event_type::key_down:
          consumer_input_.keys.insert(type_safe::get(usage));
          break;

        case event_type::key_up:
          consumer_input_.keys.erase(type_safe::get(usage));
          break;

        case event_type::single:
          // Do nothing
          break;
      }

      enqueue_report(consumer_input_);

    } else if (usage_page == pqrs::hid::usage_page::apple_vendor_top_case) {
      switch (event_type) {
        case event_type::key_down:
          apple_vendor_top_case_input_.keys.insert(type_safe::get(usage));
          break;

        case event_type::key_up:
          apple_vendor_top_case_input_.keys.erase(type_safe::get(usage));
          break;

        case event_type::single:
          // Do nothing
          break;
      }

      enqueue_report(apple_vendor_top_case_input_);

    } else if (usage_page == pqrs::hid::usage_page::apple_vendor_keyboard) {
      switch (event_type) {
        case event_type::key_down:
          apple_vendor_keyboard_input_.keys.insert(type_safe::get(usage));
          break;

        case event_type::key_up:
          apple_vendor_keyboard_input_.keys.erase(type_safe::get(usage));
          break;

        case event_type::single:
          // Do nothing
          break;
      }

      enqueue_report(apple_vendor_keyboard_input_);

    } else if (usage_page == pqrs::hid::usage_page::generic_desktop) {
      switch (event_type) {
        case event_type::key_down:
          generic_desktop_input_.keys.insert(type_safe::get(usage));
          break;

        case event_type::key_up:
          generic_desktop_input_.keys.erase(type_safe::get(usage));
          break;

        case event_type::single:
          // Do nothing
          break;
      }

      enqueue_report(generic_desktop_input_);
    }

    if (keyboard_reports_enabled_) {
      keyboard_repeat_detector_.set(mse, event_type);
    }
  }

  void emplace_back_pointing_input(const pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::pointing_input& pointing_input,
                                   event_type event_type,
                                   absolute_time_point time_stamp) {
    if (!pointing_reports_enabled_) {
      return;
    }

    adjust_time_stamp(time_stamp, event_type);

    events_.emplace_back(pointing_input,
                         time_stamp);
  }

  void push_back_shell_command_event(const std::string& shell_command,
                                     absolute_time_point time_stamp) {
    // Do not call adjust_time_stamp.
    auto e = event::make_shell_command_event(shell_command,
                                             time_stamp);

    events_.push_back(e);
  }

  void push_back_send_user_command_event(const nlohmann::json& user_command,
                                         absolute_time_point time_stamp) {
    // Do not call adjust_time_stamp.
    auto e = event::make_send_user_command_event(user_command,
                                                 time_stamp);

    events_.push_back(e);
  }

  void push_back_select_input_source_event(const std::vector<pqrs::osx::input_source_selector::specifier>& input_source_specifiers,
                                           absolute_time_point time_stamp) {
    // Do not call adjust_time_stamp.
    auto e = event::make_select_input_source_event(input_source_specifiers,
                                                   time_stamp);

    events_.push_back(e);
  }

  void push_back_software_function_event(const software_function& software_function,
                                         absolute_time_point time_stamp) {
    // Do not call adjust_time_stamp.
    auto e = event::make_software_function_event(software_function,
                                                 time_stamp);

    events_.push_back(e);
  }

  [[nodiscard]] bool empty() const {
    return events_.empty();
  }

  [[nodiscard]] bool has_pending_hid_reports() const {
    return std::ranges::any_of(events_, &event::is_hid_report);
  }

  void async_post_events(std::weak_ptr<pqrs::karabiner::driverkit::virtual_hid_device_service::client> weak_virtual_hid_device_service_client,
                         std::weak_ptr<console_user_server_peer> weak_console_user_server_peer) {
    enqueue_to_dispatcher(
        [this, weak_virtual_hid_device_service_client, weak_console_user_server_peer] {
          auto now = pqrs::osx::chrono::mach_absolute_time_point();

          while (!events_.empty()) {
            auto& e = events_.front();
            if (e.get_time_stamp() > now) {
              // If e.get_time_stamp() is too large, we reduce the delay to 3 seconds.

              absolute_time_duration duration(0);
              if (now < e.get_time_stamp()) {
                duration = std::min(e.get_time_stamp() - now,
                                    pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(3000)));
              }

              enqueue_to_dispatcher(
                  [this, weak_virtual_hid_device_service_client, weak_console_user_server_peer] {
                    async_post_events(weak_virtual_hid_device_service_client,
                                      weak_console_user_server_peer);
                  },
                  when_now() + pqrs::osx::chrono::make_milliseconds(duration));

              return;
            }

            if (auto input = e.get_keyboard_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                handle_posted_momentary_switch_event(e);
                client->async_post_report(*input);
              }
            }
            if (auto input = e.get_consumer_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                handle_posted_momentary_switch_event(e);
                client->async_post_report(*input);
              }
            }
            if (auto input = e.get_apple_vendor_top_case_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                handle_posted_momentary_switch_event(e);
                client->async_post_report(*input);
              }
            }
            if (auto input = e.get_apple_vendor_keyboard_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                handle_posted_momentary_switch_event(e);
                client->async_post_report(*input);
              }
            }
            if (auto input = e.get_generic_desktop_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                handle_posted_momentary_switch_event(e);
                client->async_post_report(*input);
              }
            }
            if (auto pointing_input = e.get_pointing_input()) {
              if (auto client = weak_virtual_hid_device_service_client.lock()) {
                // `handle_posted_momentary_switch_event` only targets keyboard events, so there is no need to call it.
                client->async_post_report(*pointing_input);
              }
            }
            if (auto shell_command = e.get_shell_command()) {
              if (auto console_user_server_peer = weak_console_user_server_peer.lock()) {
                console_user_server_peer->async_shell_command_execution(*shell_command);
              }
            }
            if (auto user_command = e.get_user_command()) {
              if (auto console_user_server_peer = weak_console_user_server_peer.lock()) {
                console_user_server_peer->async_send_user_command(*user_command);
              }
            }
            if (auto input_source_specifiers = e.get_input_source_specifiers()) {
              if (auto console_user_server_peer = weak_console_user_server_peer.lock()) {
                std::vector<pqrs::osx::input_source_selector::specifier> specifiers;
                for (const auto& s : *input_source_specifiers) {
                  pqrs::osx::input_source_selector::specifier specifier;

                  if (auto& v = s.get_language_string()) {
                    specifier.set_language(*v);
                  }

                  if (auto& v = s.get_input_source_id_string()) {
                    specifier.set_input_source_id(*v);
                  }

                  if (auto& v = s.get_input_mode_id_string()) {
                    specifier.set_input_mode_id(*v);
                  }

                  specifiers.push_back(specifier);
                }
                console_user_server_peer->async_select_input_source(specifiers);
              }
            }
            if (auto software_function = e.get_software_function()) {
              if (auto console_user_server_peer = weak_console_user_server_peer.lock()) {
                console_user_server_peer->async_software_function(*software_function);
              }
            }

            events_.erase(std::begin(events_));
          }
        });
  }

  void clear() {
    events_.clear();
    keyboard_repeat_detector_.clear();
  }

private:
  void update_last_report_time_stamp_after_discard() {
    // Removed reports can carry a future timestamp (for example, sleep shortcuts).
    last_event_time_stamp_ = std::min(last_event_time_stamp_, pqrs::osx::chrono::mach_absolute_time_point());
    for (const auto& queued_event : events_) {
      if (queued_event.is_hid_report()) {
        last_event_time_stamp_ = std::max(last_event_time_stamp_, queued_event.get_time_stamp());
      }
    }
  }

  void adjust_time_stamp(absolute_time_point& time_stamp,
                         event_type et,
                         bool is_modifier_key_event = false) {
    // Wait is 5 milliseconds
    //
    // Note:
    // * If wait is 1 millisecond, Google Chrome issue below is sometimes happen.
    //

    auto wait = pqrs::osx::chrono::make_absolute_time_duration(std::chrono::milliseconds(5));

    bool skip = false;
    switch (et) {
      case event_type::key_down:
        break;

      case event_type::key_up:
        if (last_event_type_ == event_type::key_up && !is_modifier_key_event) {
          skip = true;
        }
        break;

      case event_type::single:
        skip = true;
        break;
    }

    if (!skip) {
      if (time_stamp < last_event_time_stamp_ + wait) {
        time_stamp = last_event_time_stamp_ + wait;
      }
      last_event_type_ = et;
    }

    if (last_event_time_stamp_ < time_stamp) {
      last_event_time_stamp_ = time_stamp;
    }
  }

  // Registers posted key events.
  //
  // Why we need `virtual_hid_keyboard_pressed_keys_manager_`:
  // Event tap receives physical auto-repeat key_down events repeatedly.
  // We should pass through only the repeats for keys that are actually held in virtual HID;
  // otherwise, remapped keys can leak unmatched physical repeats.
  //
  // Why we also enqueue to `keyboard_suppression_`:
  // Posted virtual HID events come back to event tap. They must be consumed there so they do not
  // re-enter Karabiner's manipulation pipeline.
  void handle_posted_momentary_switch_event(const event& event) {
    if (auto pair = event.get_posted_momentary_switch_event()) {
      const auto& event = pair->first;
      auto et = pair->second;

      if (event.valid()) {
        switch (et) {
          case event_type::key_down:
            virtual_hid_keyboard_pressed_keys_manager_->insert(event);
            break;
          case event_type::key_up:
            virtual_hid_keyboard_pressed_keys_manager_->erase(event);
            break;
          case event_type::single:
            break;
        }
      }

      keyboard_suppression_->enqueue(event,
                                     et,
                                     pqrs::osx::chrono::mach_absolute_time_point());
    }
  }

  std::vector<event> events_;
  pqrs::not_null_shared_ptr_t<pressed_keys_manager> virtual_hid_keyboard_pressed_keys_manager_;
  pqrs::not_null_shared_ptr_t<keyboard_suppression> keyboard_suppression_;
  bool cgeventtap_fallback_enabled_{false};
  bool keyboard_reports_enabled_{true};
  bool pointing_reports_enabled_{true};

  keyboard_repeat_detector keyboard_repeat_detector_;

  // We should add a wait before `key_down` and `key_up just after key_down` in order to
  // ensure window system handles events by properly order.
  //
  // Example:
  //
  //   01. left_shift key_down
  //   02. [wait]
  //       left_control key_down
  //   03. [wait]
  //       a key_down
  //   04. [wait]
  //       a key_up
  //   05. [wait]
  //       b key_down
  //   06. [wait]
  //       b key_up
  //   07. left_shift key_up
  //   08. left_control key_up
  //   09. [wait]
  //       button1 down
  //   10. [wait]
  //       button1 up
  //
  // Without wait, window system sometimes reorder modifier flag event.
  // it causes improperly event order such as `a,shift,control,b,button1`.
  //
  // You can confirm the actual problem in Google Chrome.
  // When sending return_or_enter when right_control is pressed alone by the following manipulator,
  // Google Chrome treats return_or_enter as right_control-return_or_enter in omnibox unless we put a wait around a modifier event.
  // (open www.<entered url>.com)
  //
  //   "from": <%= from("right_control", [], ["any"]) %>,
  //   "to": <%= to([["right_control"]]) %>,
  //   "to_if_alone": <%= to([["return_or_enter"]]) %>
  //
  //
  // We also should add a wait before `key_up of modifier key`.
  // Without wait, control-space (Select the previous input source) does not work properly.

  event_type last_event_type_{event_type::single};
  absolute_time_point last_event_time_stamp_{0};

  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::keyboard_input keyboard_input_;
  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::consumer_input consumer_input_;
  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_top_case_input apple_vendor_top_case_input_;
  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::apple_vendor_keyboard_input apple_vendor_keyboard_input_;
  pqrs::karabiner::driverkit::virtual_hid_device_driver::hid_report::generic_desktop_input generic_desktop_input_;
};

inline std::ostream& operator<<(std::ostream& stream, const queue::event& event) {
  stream << event.to_json();
  return stream;
}

inline void to_json(nlohmann::json& json, const queue::event& value) {
  json = value.to_json();
}
} // namespace krbn::manipulator::manipulators::post_event_to_virtual_devices
