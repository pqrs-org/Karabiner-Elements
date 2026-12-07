#pragma once

// (C) Copyright Takayama Fumihiko 2024.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace pqrs::json::pqrs_formatter {

// The custom JSON formatter follows these rules:
//
// - Arrays are kept on a single line. However, they are spread across multiple lines in the following cases:
//   - If the size is 2 or more and they contain arrays or objects as values.
//   - If they contain multi-line values.
// - Objects with only one key and a single-line value are kept on a single line.
//
// ```json
// {
//     "bool": true,
//     "double": 123.456,
//     "int": 42,
//     "force_multi_line_array": [
//         "Lorem ipsum dolor sit amet, consectetur adipiscing elit, sed do eiusmod tempor incididunt ut labore et dolore magna aliqua.",
//         "Ut enim ad minim veniam, quis nostrud exercitation ullamco laboris nisi ut aliquip ex ea commodo consequat.",
//         "Duis aute irure dolor in reprehenderit in voluptate velit esse cillum dolore eu fugiat nulla pariatur.",
//         "Excepteur sint occaecat cupidatat non proident, sunt in culpa qui officia deserunt mollit anim id est laborum."
//     ],
//     "multi_line_array1": [
//         [1, 2, 3, 4],
//         [5, 6, 7, 8]
//     ],
//     "multi_line_array2": [
//         { "key": 1 },
//         { "key": 2 }
//     ],
//     "multi_line_object1": {
//         "key1": 1,
//         "key2": 2
//     },
//     "multi_line_object2": {
//         "key": {
//             "key1": 1,
//             "key2": 2
//         }
//     },
//     "null": null,
//     "single_line_array1": [],
//     "single_line_array2": [1, 2, 3, 4],
//     "single_line_array3": [[1, 2, 3, 4]],
//     "single_line_array4": [{ "key": "value" }],
//     "single_line_object1": {},
//     "single_line_object2": { "key": "value" },
//     "single_line_object3": { "key": [1, 2, 3, 4] },
//     "single_line_object4": { "key1": { "key2": { "key3": "value3" } } }
// }
// ```

struct options {
  std::optional<int> indent_size;
  // Only string values may be repaired. Object keys must be valid UTF-8
  // because repairing them can cause distinct keys to serialize identically.
  std::optional<nlohmann::json::error_handler_t> string_value_error_handler;
  std::unordered_set<std::string> force_multi_line_array_object_keys;
};

namespace impl {

// Bound the width of each indentation so large documents can still be formatted.
inline constexpr int max_indentation_width = 1024;

template <typename T>
inline void check_depth(const T& json, size_t remaining) {
  if (remaining == 0) {
    throw std::length_error("JSON formatting depth exceeded");
  }
  if (json.is_structured()) {
    for (const auto& child : json) {
      check_depth(child, remaining - 1);
    }
  }
}

template <typename T>
[[nodiscard]] inline bool multi_line(const T& json,
                                     const options& options,
                                     const typename T::string_t* parent_object_key) {
  if (json.is_object()) {
    if (json.empty()) {
      return false;
    }

    if (json.size() == 1) {
      return multi_line(json.begin().value(),
                        options,
                        &json.begin().key());
    }

    if (json.size() > 1) {
      return true;
    }

  } else if (json.is_array()) {
    if (parent_object_key && options.force_multi_line_array_object_keys.contains(*parent_object_key)) {
      return true;
    }

    if (json.empty()) {
      return false;
    }

    if (json.size() == 1) {
      return multi_line(json[0],
                        options,
                        nullptr);
    }

    for (const auto& j : json) {
      if (j.is_object() || j.is_array()) {
        return true;
      }
    }
  }

  return false;
}

inline void indent(std::ostringstream& ss,
                   const options& options,
                   int indent_level) {
  const auto indent_size = options.indent_size.value_or(4);
  if (indent_size <= 0 || indent_level <= 0) {
    return;
  }
  if (indent_size > max_indentation_width / indent_level) {
    throw std::length_error("JSON formatting indentation width exceeded");
  }

  const auto width = indent_size * indent_level;
  for (int i = 0; i < width; ++i) {
    ss << ' ';
  }
}

template <typename T>
inline void format(std::ostringstream& ss,
                   const T& json,
                   const options& options,
                   const typename T::string_t* parent_object_key,
                   int indent_level) {
  if (json.is_object()) {
    if (!multi_line(json, options, parent_object_key)) {
      //
      // Single-line object
      //

      if (json.empty()) {
        ss << "{}";

      } else {

        ss << "{ ";

        // Write the object key in strict mode to avoid collisions after UTF-8 repair.
        ss << T(json.begin().key()).dump() << ": ";

        format(ss,
               json.begin().value(),
               options,
               &json.begin().key(),
               indent_level + 1);

        ss << " }";
      }

    } else {
      //
      // Multi-line object
      //

      ss << "{\n";

      bool first = true;
      for (const auto& [k, v] : json.items()) {
        if (!first) {
          ss << ",\n";
        }
        first = false;

        indent(ss,
               options,
               indent_level + 1);

        // Write the object key in strict mode to avoid collisions after UTF-8 repair.
        ss << T(k).dump() << ": ";

        format(ss,
               v,
               options,
               &k,
               indent_level + 1);
      }

      ss << '\n';

      indent(ss,
             options,
             indent_level);

      ss << '}';
    }
  } else if (json.is_array()) {
    if (!multi_line(json, options, parent_object_key)) {
      //
      // Single-line array
      //

      ss << '[';

      bool first = true;
      for (const auto& v : json) {
        if (!first) {
          ss << ", ";
        }
        first = false;

        format(ss,
               v,
               options,
               nullptr,
               indent_level + 1);
      }

      ss << ']';

    } else {
      //
      // Multi-line array
      //

      ss << "[\n";

      bool first = true;
      for (const auto& v : json) {
        if (!first) {
          ss << ",\n";
        }
        first = false;

        indent(ss,
               options,
               indent_level + 1);

        format(ss,
               v,
               options,
               nullptr,
               indent_level + 1);
      }

      ss << '\n';

      indent(ss,
             options,
             indent_level);

      ss << ']';
    }
  } else {
    ss << json.dump(0,
                    ' ',
                    false,
                    options.string_value_error_handler.value_or(nlohmann::json::error_handler_t::strict));
  }
}

} // namespace impl

template <typename T>
[[nodiscard]] inline std::string format(const T& json,
                                        const options& options) {
  impl::check_depth(json, 128);
  std::ostringstream ss;
  // A write failure must not return partial JSON to the caller.
  ss.exceptions(std::ios_base::badbit | std::ios_base::failbit);
  impl::format(ss, json, options, nullptr, 0);
  return std::move(ss).str();
}

} // namespace pqrs::json::pqrs_formatter
