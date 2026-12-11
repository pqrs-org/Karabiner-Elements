#pragma once

#include <pqrs/osx/xpc/types.hpp>
#include <system_error>
#include <utility>

namespace krbn {
[[nodiscard]] inline std::error_code xpc_submission_error(pqrs::osx::xpc::submission_result result) noexcept {
  switch (result) {
    case pqrs::osx::xpc::submission_result::accepted:
      return {};
    case pqrs::osx::xpc::submission_result::retryable:
      return std::make_error_code(std::errc::resource_unavailable_try_again);
    case pqrs::osx::xpc::submission_result::permanent_failure:
      return std::make_error_code(std::errc::operation_canceled);
    case pqrs::osx::xpc::submission_result::session_mismatch:
      return std::make_error_code(std::errc::not_connected);
  }
  std::unreachable();
}
} // namespace krbn
