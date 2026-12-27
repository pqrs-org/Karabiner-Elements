#include "../../../../src/apps/CoreService/include/core_service/agent/permission_check_retry.hpp"
#include <boost/ut.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;

  "back_off_while_permissions_remain_unchanged"_test = [] {
    krbn::core_service::agent::permission_check_retry retry;
    krbn::core_service_permission_check_result missing;
    auto start = std::chrono::steady_clock::time_point{};

    expect(retry.next_delay(std::nullopt, missing, start) == 1s);
    expect(retry.next_delay(missing, missing, start + 29s) == 1s);
    expect(retry.next_delay(missing, missing, start + 30s) == 5s);
    expect(retry.next_delay(missing, missing, start + 119s) == 5s);
    expect(retry.next_delay(missing, missing, start + 120s) == 15s);
    expect(retry.next_delay(missing, missing, start + 24h) == 15s);
  };

  "restart_fast_polling_when_either_permission_changes"_test = [] {
    krbn::core_service::agent::permission_check_retry retry;
    krbn::core_service_permission_check_result missing;
    auto accessibility = missing;
    accessibility.set_accessibility_process_trusted(true);
    auto input_monitoring = missing;
    input_monitoring.set_iohid_listen_event_allowed(true);
    auto start = std::chrono::steady_clock::time_point{};

    expect(retry.next_delay(std::nullopt, missing, start) == 1s);
    expect(retry.next_delay(missing, accessibility, start + 5min) == 1s);
    expect(retry.next_delay(accessibility, accessibility, start + 5min + 29s) == 1s);
    expect(retry.next_delay(accessibility, missing, start + 10min) == 1s);
    expect(retry.next_delay(missing, input_monitoring, start + 15min) == 1s);
  };

  "reset_even_if_the_next_result_is_unchanged"_test = [] {
    krbn::core_service::agent::permission_check_retry retry;
    krbn::core_service_permission_check_result missing;
    auto start = std::chrono::steady_clock::time_point{};

    expect(retry.next_delay(std::nullopt, missing, start) == 1s);
    expect(retry.next_delay(missing, missing, start + 5min) == 15s);
    retry.reset();
    expect(retry.next_delay(missing, missing, start + 10min) == 1s);
    expect(retry.next_delay(missing, missing, start + 10min + 30s) == 5s);
  };

  return 0;
}
