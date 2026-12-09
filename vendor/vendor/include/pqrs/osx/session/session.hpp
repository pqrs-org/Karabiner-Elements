#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "attributes.hpp"
#include "cg_attributes.hpp"
#include <optional>
#include <pqrs/cf/cf_ptr.hpp>

namespace pqrs::osx::session {
[[nodiscard]] inline std::optional<cg_attributes> find_cg_session_current_attributes() {
  if (auto dictionary = pqrs::cf::adopt_cf_ptr(CGSessionCopyCurrentDictionary())) {
    return std::make_optional<cg_attributes>(*dictionary);
  }

  return std::nullopt;
}
} // namespace pqrs::osx::session
