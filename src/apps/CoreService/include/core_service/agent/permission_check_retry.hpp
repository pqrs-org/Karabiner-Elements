#pragma once

#include "types/core_service_permission_check_result.hpp"
#include <chrono>
#include <optional>

namespace krbn::core_service::agent {
class permission_check_retry final {
public:
  void reset() {
    unchanged_since_.reset();
  }

  // Each retry launches a new Core Service application instance. Poll quickly
  // during setup and after either permission changes, then limit idle launches.
  [[nodiscard]] std::chrono::seconds next_delay(const std::optional<core_service_permission_check_result>& previous,
                                                const core_service_permission_check_result& current,
                                                std::chrono::steady_clock::time_point now) {
    if (!unchanged_since_ || previous != current) {
      unchanged_since_ = now;
    }

    auto elapsed = now - *unchanged_since_;
    if (elapsed < std::chrono::seconds(30)) {
      return std::chrono::seconds(1);
    }
    if (elapsed < std::chrono::minutes(2)) {
      return std::chrono::seconds(5);
    }
    return std::chrono::seconds(15);
  }

private:
  std::optional<std::chrono::steady_clock::time_point> unchanged_since_;
};
} // namespace krbn::core_service::agent
