#pragma once

#include "exprtk_utility.hpp"
#include <exception>
#include <nlohmann/json.hpp>
#include <optional>
#include <pqrs/gsl.hpp>
#include <pqrs/json.hpp>
#include <spdlog/fmt/fmt.h>
#include <string_view>

namespace krbn::json_utility {

template <typename T>
[[nodiscard]] inline std::optional<T> find_optional(const nlohmann::json& json,
                                                    std::string_view key) {
  if (auto it = json.find(key); it != json.end()) {
    try {
      return it->get<T>();
    } catch (const std::exception&) {
    }
  }
  return std::nullopt;
}

template <typename T>
inline nlohmann::json parse_jsonc(T&& input) {
  bool allow_exceptions = true;
  bool ignore_comments = true;
  return nlohmann::json::parse(input,
                               nullptr,
                               allow_exceptions,
                               ignore_comments);
}

template <typename T>
inline nlohmann::ordered_json parse_ordered_jsonc(T&& input) {
  bool allow_exceptions = true;
  bool ignore_comments = true;
  return nlohmann::ordered_json::parse(input,
                                       nullptr,
                                       allow_exceptions,
                                       ignore_comments);
}

template <typename T>
inline nlohmann::json parse_jsonc(T first, T last) {
  bool allow_exceptions = true;
  bool ignore_comments = true;
  return nlohmann::json::parse(first,
                               last,
                               nullptr,
                               allow_exceptions,
                               ignore_comments);
}

template <typename T>
inline std::string dump(const T& json) {
  return pqrs::json::pqrs_formatter::format(
      json,
      {.indent_size = 4,
       .string_value_error_handler = nlohmann::json::error_handler_t::ignore,
       .force_multi_line_array_object_keys = {
           "bundle_identifiers",
           "description_notes",
           "game_pad_stick_horizontal_wheel_formula",
           "game_pad_stick_vertical_wheel_formula",
           "game_pad_stick_x_formula",
           "game_pad_stick_y_formula",
       }});
}

// The string is saved as an array of strings if it is multi-line; otherwise, it is saved as a single string.
inline std::string unmarshal_string(const std::string& key,
                                    const nlohmann::json& value) {
  if (value.is_string()) {
    return value.get<std::string>();

  } else if (value.is_array()) {
    std::stringstream ss;

    for (const auto& j : value) {
      if (!j.is_string()) {
        goto error;
      }

      ss << j.get<std::string>() << '\n';
    }

    auto s = ss.str();
    // Remove the last newline.
    if (!s.empty()) {
      s.pop_back();
    }

    return s;
  }

error:
  throw pqrs::json::unmarshal_error(fmt::format("`{0}` must be array of string, or string, but is `{1}`",
                                                key,
                                                pqrs::json::dump_for_error_message(value)));
}

// The string is saved as an array of strings if it is multi-line; otherwise, it is saved as a single string.
inline nlohmann::json marshal_string(const std::string value) {
  if (value.find('\n') == value.npos) {
    return value;
  }

  std::stringstream ss(value);
  std::string line;
  std::vector<std::string> lines;
  while (std::getline(ss, line, '\n')) {
    lines.push_back(line);
  }
  return lines;
}

inline exprtk_utility::compiled_expression unmarshal_expression_string(const std::string& key,
                                                                       const nlohmann::json& value) {
  auto s = unmarshal_string(key, value);
  auto e = exprtk_utility::compile(s);
  if (std::isnan(e.get_expression_wrapper().value())) {
    throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: invalid expression `{1}`",
                                                  key,
                                                  pqrs::json::dump_for_error_message(value)));
  }
  return e;
}

} // namespace krbn::json_utility
