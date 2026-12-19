#pragma once

#include "core_configuration/core_configuration.hpp"
#include "manipulator/manipulators/base.hpp"
#include "manipulator/manipulators/basic/basic.hpp"
#include "manipulator/manipulators/mouse_basic/mouse_basic.hpp"
#include "manipulator/manipulators/mouse_motion_and_wheel_to_key/mouse_motion_and_wheel_to_key.hpp"
#include "manipulator/manipulators/mouse_motion_to_scroll/mouse_motion_to_scroll.hpp"
#include "manipulator/manipulators/nop.hpp"
#include "manipulator/types.hpp"
#include <memory>

namespace krbn::manipulator::manipulator_factory {
inline pqrs::not_null_shared_ptr_t<manipulators::base> make_manipulator(const nlohmann::json& json,
                                                                        pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters,
                                                                        std::weak_ptr<pqrs::dispatcher::dispatcher> weak_dispatcher) {
  auto it = json.find("type");
  if (it == std::end(json)) {
    throw pqrs::json::unmarshal_error(fmt::format("`type` must be specified: {0}", pqrs::json::dump_for_error_message(json)));
  }

  auto type = it->get<std::string>();

  if (type == "basic") {
    return std::make_shared<manipulators::basic::basic>(json,
                                                        parameters,
                                                        weak_dispatcher);
  } else if (type == "mouse_basic") {
    return std::make_shared<manipulators::mouse_basic::mouse_basic>(json,
                                                                    parameters);

  } else if (type == "mouse_motion_and_wheel_to_key") {
    return std::make_shared<manipulators::mouse_motion_and_wheel_to_key::mouse_motion_and_wheel_to_key>(json, parameters, weak_dispatcher);

  } else if (type == "mouse_motion_to_scroll") {
    return std::make_shared<manipulators::mouse_motion_to_scroll::mouse_motion_to_scroll>(json,
                                                                                          parameters,
                                                                                          weak_dispatcher);
  } else {
    throw pqrs::json::unmarshal_error(fmt::format("unknown type `{0}`", type));
  }
}

inline pqrs::not_null_shared_ptr_t<manipulators::base> make_manipulator(const nlohmann::json& json,
                                                                        pqrs::not_null_shared_ptr_t<const core_configuration::details::complex_modifications_parameters> parameters) {
  return make_manipulator(json, std::move(parameters), pqrs::dispatcher::extra::get_shared_dispatcher());
}
} // namespace krbn::manipulator::manipulator_factory
