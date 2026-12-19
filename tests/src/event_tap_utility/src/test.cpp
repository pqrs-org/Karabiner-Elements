#include "dispatcher_utility.hpp"
#include "event_tap_utility.hpp"
#include "keyboard_suppression.hpp"
#include "monitor/event_tap_monitor.hpp"
#include "pressed_keys_manager.hpp"
#include <boost/ut.hpp>
#include <future>

namespace {
class dispatcher_test_client final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard guard_{*this};

public:
  explicit dispatcher_test_client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
    guard_.initialize();
  }

  ~dispatcher_test_client() override {
    detach_from_dispatcher();
  }

  void enqueue(std::function<void()> function) {
    enqueue_to_dispatcher(std::move(function));
  }
};
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;

  "recreated event taps deliver pending notifications before destruction returns"_test = [] {
    auto dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
    krbn::shared_event_tap_run_loop_thread::scoped_manager event_tap_run_loop(
        pqrs::cf::run_loop_thread::failure_policy::abort);
    int delivered = 0;
    for (int i = 1; i <= 2; ++i) {
      auto monitor = std::make_unique<krbn::event_tap_monitor>(
          true,
          std::make_shared<krbn::pressed_keys_manager>(),
          std::make_shared<krbn::keyboard_suppression>());
      auto connection = monitor->keyboard_capture_interrupted.connect([&delivered] {
        ++delivered;
      });
      monitor->async_reset_keyboard_capture();
      monitor.reset();
      expect(delivered == i);
    }
  };

  "event tap can be destroyed on the dispatcher thread"_test = [] {
    auto dispatcher_manager = krbn::dispatcher_utility::initialize_dispatchers();
    krbn::shared_event_tap_run_loop_thread::scoped_manager event_tap_run_loop(
        pqrs::cf::run_loop_thread::failure_policy::abort);
    auto dispatcher = pqrs::dispatcher::extra::get_shared_dispatcher();
    auto client = std::make_unique<dispatcher_test_client>(dispatcher);
    auto completed = std::make_shared<std::promise<bool>>();
    auto result = completed->get_future();
    client->enqueue([completed] {
      auto pressed_keys_released = std::make_shared<bool>(false);
      auto pressed_keys = std::shared_ptr<krbn::pressed_keys_manager>(
          new krbn::pressed_keys_manager,
          [pressed_keys_released](auto* manager) {
            delete manager;
            *pressed_keys_released = true;
          });
      auto monitor = std::make_unique<krbn::event_tap_monitor>(
          false,
          std::move(pressed_keys),
          std::make_shared<krbn::keyboard_suppression>());
      auto delivered = std::make_shared<bool>(false);
      auto connection = monitor->keyboard_capture_interrupted.connect([delivered] {
        *delivered = true;
      });
      monitor->async_reset_keyboard_capture();
      monitor.reset();
      completed->set_value(*delivered && *pressed_keys_released);
    });

    if (expect(result.wait_for(5s) == std::future_status::ready)) {
      expect(result.get());
    }
    client.reset();
  };

  "a new event tap passes through repeats and releases from a native press"_test = [] {
    using krbn::event_tap_utility;
    using krbn::event_type;
    using krbn::momentary_switch_event;

    const auto key = krbn::event_queue::event(
        momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                               pqrs::hid::usage::keyboard_or_keypad::keyboard_a));
    std::unordered_set<momentary_switch_event> captured_keys;
    const auto capture = [] {
      return true;
    };
    const auto pass_through = [] {
      return false;
    };
    int capture_checks = 0;
    const auto count_capture_check = [&] {
      ++capture_checks;
      return true;
    };
    expect(!event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_down, true, count_capture_check));
    expect(!event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_up, false, count_capture_check));
    expect(capture_checks == 0);
    expect(captured_keys.empty());

    expect(event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_down, false, capture));
    expect(event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_down, true, capture));
    expect(event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_up, false, capture));
    expect(captured_keys.empty());

    expect(event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_down, false, capture));
    expect(event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_up, false, pass_through));
    expect(captured_keys.empty());
    expect(!event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_down, false, pass_through));
    expect(!event_tap_utility::track_keyboard_capture(captured_keys, key, event_type::key_up, false, capture));
  };

  "virtual HID matching reverses ISO conversion without changing fallback input"_test = [] {
    namespace hid = pqrs::hid;
    using krbn::event_type;
    using krbn::momentary_switch_event;
    struct key final {
      hid::usage::value_t usage;
      CGKeyCode normal_code;
      CGKeyCode iso_code;
    };
    for (const auto* type : {"ansi", "iso", "jis"}) {
      for (const auto& key : {
               key{hid::usage::keyboard_or_keypad::keyboard_grave_accent_and_tilde, 0x32, 0x0a},
               key{hid::usage::keyboard_or_keypad::keyboard_non_us_backslash, 0x0a, 0x32},
               key{hid::usage::keyboard_or_keypad::keyboard_a, 0x00, 0x00},
           }) {
        bool iso = std::string_view(type) == "iso";
        momentary_switch_event posted(hid::usage_page::keyboard_or_keypad, key.usage);
        krbn::pressed_keys_manager pressed_keys;
        krbn::keyboard_suppression suppression;
        for (auto down : {true, false}) {
          // Use the same fixed key-code table as make_momentary_switch_event.
          auto usage_pair = pqrs::osx::cg_event::make_usage_pair(
              pqrs::osx::cg_event::key_code::value_t(iso ? key.iso_code : key.normal_code));
          expect(usage_pair.has_value()) << fatal;
          momentary_switch_event tapped(*usage_pair);
          auto original = tapped;
          auto et = down ? event_type::key_down : event_type::key_up;
          auto lookup = krbn::event_tap_utility::make_event_for_virtual_hid_matching(tapped, iso);
          expect(lookup == posted);
          expect(tapped == original);

          auto now = pqrs::osx::chrono::mach_absolute_time_point();
          // An unmatched lookup leaves the original fallback event intact.
          expect(!suppression.consume(lookup, et, now));
          suppression.enqueue(posted, et, now);
          expect(suppression.consume(lookup, et, now));
          expect(!suppression.consume(lookup, et, now));

          if (down) {
            pressed_keys.insert(posted);
          } else {
            pressed_keys.erase(posted);
          }
          expect(pressed_keys.contains(lookup) == down);
        }
      }
    }
    // The same numeric usage on another usage page must not be exchanged.
    momentary_switch_event other(hid::usage_page::consumer, hid::usage::value_t(0x35));
    expect(krbn::event_tap_utility::make_event_for_virtual_hid_matching(other, true) == other);
  };

  "make_event"_test = [] {
    {
      auto actual = krbn::event_tap_utility::make_event(kCGEventLeftMouseDown, nullptr);
      expect(actual.has_value()) << fatal;
      expect(actual->first == krbn::event_type::key_down);
      expect(actual->second == krbn::event_queue::event::make_pointing_device_event_from_event_tap_event(
                                   krbn::momentary_switch_event(pqrs::hid::usage_page::button,
                                                                pqrs::hid::usage::button::button_1)));
    }
    {
      auto actual = krbn::event_tap_utility::make_event(kCGEventOtherMouseUp, nullptr);
      expect(actual.has_value()) << fatal;
      expect(actual->first == krbn::event_type::key_up);
      expect(actual->second == krbn::event_queue::event::make_pointing_device_event_from_event_tap_event(
                                   krbn::momentary_switch_event(pqrs::hid::usage_page::button,
                                                                pqrs::hid::usage::button::button_3)));
    }
  };

  "make flags changed event for side-specific modifiers"_test = [] {
    struct modifier final {
      pqrs::hid::usage::value_t usage;
      CGEventFlags aggregate_mask;
      CGEventFlags own_mask;
      CGEventFlags opposite_mask;
    };

    for (const auto& modifier : {
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_left_shift, kCGEventFlagMaskShift, NX_DEVICELSHIFTKEYMASK, NX_DEVICERSHIFTKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_right_shift, kCGEventFlagMaskShift, NX_DEVICERSHIFTKEYMASK, NX_DEVICELSHIFTKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_left_control, kCGEventFlagMaskControl, NX_DEVICELCTLKEYMASK, NX_DEVICERCTLKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_right_control, kCGEventFlagMaskControl, NX_DEVICERCTLKEYMASK, NX_DEVICELCTLKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_left_alt, kCGEventFlagMaskAlternate, NX_DEVICELALTKEYMASK, NX_DEVICERALTKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_right_alt, kCGEventFlagMaskAlternate, NX_DEVICERALTKEYMASK, NX_DEVICELALTKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_left_gui, kCGEventFlagMaskCommand, NX_DEVICELCMDKEYMASK, NX_DEVICERCMDKEYMASK},
             modifier{pqrs::hid::usage::keyboard_or_keypad::keyboard_right_gui, kCGEventFlagMaskCommand, NX_DEVICERCMDKEYMASK, NX_DEVICELCMDKEYMASK},
         }) {
      auto event = krbn::event_queue::event(
          krbn::momentary_switch_event(pqrs::hid::usage_page::keyboard_or_keypad,
                                       modifier.usage));

      auto down = krbn::event_tap_utility_details::get_modifier_event_type(
          event,
          modifier.aggregate_mask | modifier.own_mask | modifier.opposite_mask);
      expect(down == krbn::event_type::key_down);

      // The aggregate modifier remains set while the opposite-side key is held.
      // The released key must be classified using its side-specific flag.
      auto up = krbn::event_tap_utility_details::get_modifier_event_type(
          event,
          modifier.aggregate_mask | modifier.opposite_mask);
      expect(up == krbn::event_type::key_up);
    }
  };

  return 0;
}
