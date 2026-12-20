#pragma once

// pqrs::duktape v1.0.0

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// Load the custom configuration before any Duktape API header.
#include <pqrs/duktape_config.h>

#include <cstdlib>
#include <duktape/duk_console.h>
#include <duktape/duk_module_node.h>
#include <duktape/duktape.h>
#include <expected>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <pqrs/string.hpp>
#include <stdexcept>
#include <string>
#include <string_view>

namespace pqrs::duktape {
class eval_error : public std::runtime_error {
public:
  eval_error(const std::string& message) : std::runtime_error(message) {}
};

constexpr size_t max_input_bytes = 1ULL * 1024ULL * 1024ULL; // 1MB

struct eval_heap_state {
  pqrs_duktape_heap_state base;
};

namespace impl {
enum class read_file_error {
  unreadable,
  input_too_large,
};

inline std::expected<std::string, read_file_error>
read_file(const std::filesystem::path& path) {
  std::error_code error;
  auto size = std::filesystem::file_size(path, error);
  if (error) {
    return std::unexpected(read_file_error::unreadable);
  }
  if (size > max_input_bytes) {
    return std::unexpected(read_file_error::input_too_large);
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::unexpected(read_file_error::unreadable);
  }
  std::string result(static_cast<std::size_t>(size), '\0');
  if (!stream.read(result.data(), result.size())) {
    return std::unexpected(read_file_error::unreadable);
  }
  return result;
}

inline void* alloc(void* udata, duk_size_t size) {
  if (size == 0) {
    return nullptr;
  }
  auto state = static_cast<eval_heap_state*>(udata);
  if (!state) {
    return nullptr;
  }
  if (state->base.memory_used_bytes > state->base.memory_limit_bytes ||
      size > state->base.memory_limit_bytes - state->base.memory_used_bytes ||
      size > std::numeric_limits<size_t>::max() - sizeof(size_t)) {
    state->base.memory_exceeded = 1;
    return nullptr;
  }

  auto total = size + sizeof(size_t);
  void* raw = std::malloc(total);
  if (!raw) {
    return nullptr;
  }
  *static_cast<size_t*>(raw) = size;
  state->base.memory_used_bytes += size;
  return static_cast<unsigned char*>(raw) + sizeof(size_t);
}

inline void* realloc(void* udata, void* ptr, duk_size_t size) {
  auto state = static_cast<eval_heap_state*>(udata);
  if (!state) {
    return nullptr;
  }

  if (!ptr) {
    return alloc(udata, size);
  }

  if (size == 0) {
    auto raw = static_cast<unsigned char*>(ptr) - sizeof(size_t);
    auto old_size = *reinterpret_cast<size_t*>(raw);
    state->base.memory_used_bytes -= old_size;
    std::free(raw);
    return nullptr;
  }

  auto raw = static_cast<unsigned char*>(ptr) - sizeof(size_t);
  auto old_size = *reinterpret_cast<size_t*>(raw);

  auto retained_bytes = state->base.memory_used_bytes - old_size;
  if (retained_bytes > state->base.memory_limit_bytes ||
      size > state->base.memory_limit_bytes - retained_bytes ||
      size > std::numeric_limits<size_t>::max() - sizeof(size_t)) {
    state->base.memory_exceeded = 1;
    return nullptr;
  }

  auto total = size + sizeof(size_t);
  void* new_raw = std::realloc(raw, total);
  if (!new_raw) {
    return nullptr;
  }
  *static_cast<size_t*>(new_raw) = size;
  state->base.memory_used_bytes = retained_bytes + size;
  return static_cast<unsigned char*>(new_raw) + sizeof(size_t);
}

inline void free(void* udata, void* ptr) {
  if (!ptr) {
    return;
  }
  auto state = static_cast<eval_heap_state*>(udata);
  auto raw = static_cast<unsigned char*>(ptr) - sizeof(size_t);
  auto old_size = *reinterpret_cast<size_t*>(raw);
  if (state) {
    state->base.memory_used_bytes -= old_size;
  }
  std::free(raw);
}

// This quota covers host-side console output, which is outside the Duktape
// heap.
constexpr size_t max_console_output_bytes = 1024 * 1024;

inline bool append_console_message(duk_context* ctx, std::string& output) {
  std::string message;
  if (!output.empty()) {
    message += '\n';
  }
  auto remaining = max_console_output_bytes - output.size();
  for (duk_idx_t i = 0; i < duk_get_top(ctx); ++i) {
    if (i > 0) {
      message += ' ';
    }
    duk_size_t size = 0;
    auto value = duk_safe_to_lstring(ctx, i, &size);
    if (message.size() > remaining || size > remaining - message.size()) {
      return false;
    }
    auto converted = pqrs::string::cesu8_to_utf8(std::string_view(value, size));
    if (converted.size() > remaining - message.size()) {
      return false;
    }
    message += converted;
  }
  // String conversion can invoke JavaScript which logs recursively. Recheck
  // against the current output size before committing this message.
  if (message.size() > max_console_output_bytes - output.size()) {
    return false;
  }
  output += message;
  return true;
}

inline void setup_console(duk_context* ctx, eval_heap_state& heap_state,
                          std::shared_ptr<std::string> log_messages,
                          bool enable_console_log = true) {
  auto setup = [](duk_context* ctx, void* udata) -> duk_ret_t {
    auto log_messages = static_cast<std::string*>(udata);

    duk_console_init(ctx, DUK_CONSOLE_FLUSH);

    {
      duk_push_heap_stash(ctx);
      duk_push_pointer(ctx, log_messages);
      duk_put_prop_string(ctx, -2, "pqrs_duktape_console_log_messages");
      duk_pop(ctx);
    }

    duk_push_object(ctx);
    duk_push_c_function(
        ctx,
        [](duk_context* ctx) -> duk_ret_t {
          std::string* log_messages = nullptr;
          duk_push_heap_stash(ctx);
          duk_get_prop_string(ctx, -1, "pqrs_duktape_console_log_messages");
          log_messages = static_cast<std::string*>(duk_get_pointer(ctx, -1));
          duk_pop_2(ctx);

          if (!log_messages) {
            return 0;
          }

          // Keep C++ exceptions inside the callback, and raise Duktape errors
          // only after C++ temporaries have been destroyed.
          bool appended = false;
          try {
            appended = append_console_message(ctx, *log_messages);
          } catch (const std::exception&) {
            return DUK_RET_ERROR;
          }
          if (!appended) {
            return duk_error(ctx, DUK_ERR_RANGE_ERROR,
                             "console.log output limit exceeded");
          }
          return 0;
        },
        DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "log");
    duk_put_global_string(ctx, "console");

    return 0;
  };

  // duk_console_init evaluates its helper JavaScript with an unprotected
  // Duktape API. Run the entire setup in a protected call so that an
  // initialization failure is reported instead of invoking Duktape's fatal
  // handler and aborting the process.
  if (duk_safe_call(ctx, setup,
                    enable_console_log ? log_messages.get() : nullptr,
                    0, // nargs
                    1  // nrets
                    ) != DUK_EXEC_SUCCESS) {
    auto message = heap_state.base.memory_exceeded
                       ? "javascript error: max memory exceeded"
                       : std::string("javascript initialization error: ") +
                             duk_safe_to_string(ctx, -1);
    duk_pop(ctx);
    throw eval_error(message);
  }
  duk_pop(ctx);
}

inline std::string build_eval_error_message(const eval_heap_state& heap_state,
                                            duk_context* ctx) {
  if (heap_state.base.memory_exceeded) {
    return "javascript error: max memory exceeded";
  }
  if (heap_state.base.timeout.timed_out) {
    return "javascript error: execution timed out";
  }
  return std::string("javascript error: ") + duk_safe_to_string(ctx, -1);
}

struct duk_context_deleter {
  void operator()(duk_context* ctx) const {
    if (ctx) {
      duk_destroy_heap(ctx);
    }
  }
};

struct eval_context {
  // Duktape retains this address as its allocator and timeout callback data,
  // so it must remain stable when eval_context is returned or moved.
  std::unique_ptr<eval_heap_state> heap_state;
  std::shared_ptr<std::string> log_messages;
  // Keep this member last so that the Duktape heap is destroyed before the
  // callback data owned by the preceding members.
  std::unique_ptr<duk_context, duk_context_deleter> ctx;
};

inline eval_context create_context_with_limits(bool enable_console_log = true) {
  eval_context result{
      .heap_state = std::make_unique<eval_heap_state>(eval_heap_state{
          .base =
              {
                  // Execution timeout is armed immediately before evaluating
                  // user
                  // JavaScript, after the Duktape context has been initialized.
                  .timeout =
                      {
                          .deadline_ns = 0,
                          .timed_out = 0,
                      },
                  // 32MB soft cap; actual allocations add sizeof(size_t) per
                  // block,
                  // so worst-case overhead can be ~8MB with many small
                  // allocations.
                  .memory_limit_bytes = 32ULL * 1024ULL * 1024ULL,
                  .memory_used_bytes = 0,
                  .memory_exceeded = 0,
              },
      }),
      .log_messages = std::make_shared<std::string>(),
      .ctx = nullptr,
  };

  result.ctx.reset(
      duk_create_heap(alloc, realloc, free, result.heap_state.get(), nullptr));
  if (!result.ctx) {
    auto message =
        result.heap_state->base.memory_exceeded
            ? "javascript error: max memory exceeded"
            : "javascript initialization error: failed to create heap";
    throw eval_error(message);
  }

  setup_console(result.ctx.get(), *result.heap_state, result.log_messages,
                enable_console_log);
  return result;
}

inline void start_execution_timeout(eval_heap_state& heap_state) {
  heap_state.base.timeout.timed_out = 0;
  heap_state.base.timeout.deadline_ns =
      pqrs_duktape_get_monotonic_ns() + 1000000000ULL;
}

inline void setup_module_node(duk_context* ctx,
                              const std::filesystem::path& canonical_path,
                              eval_heap_state& heap_state) {
  struct setup_data {
    const char* filename;
  };
  auto setup = [](duk_context* ctx, void* udata) -> duk_ret_t {
    const char* filename = static_cast<const setup_data*>(udata)->filename;
    duk_push_string(ctx, filename);
    duk_put_global_string(ctx, "__filename");

    // A custom extension in order to determine whether a script was executed
    // directly from the command line or loaded with `require()`. Although
    // setting `require.main` is a more nodejs-compatible method, we take this
    // method, which does not require any changes to `duk_module_node.c`.
    duk_push_string(ctx, filename);
    duk_put_global_string(ctx, "__main");

    duk_push_object(ctx);

    // resolve
    duk_push_c_function(
        ctx,
        [](duk_context* ctx) -> duk_ret_t {
          const char* module_id = duk_require_string(ctx, 0);
          const char* parent_id = duk_require_string(ctx, 1);
          const char* filename = parent_id;

          if (parent_id[0] == '\0') {
            duk_get_global_string(ctx, "__main");
            filename = duk_to_string(ctx, -1);
            duk_pop(ctx);
          }

          // Avoid owning a C++ path across a Duktape call that may longjmp.
          std::string_view path(filename);
          auto separator = path.find_last_of('/');
          auto parent_length = separator == std::string_view::npos ? 0 : separator;
          duk_push_sprintf(ctx, "%.*s/%s.js", static_cast<int>(parent_length),
                           filename, module_id);
          return 1;
        },
        DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "resolve");

    // load
    duk_push_c_function(
        ctx,
        [](duk_context* ctx) -> duk_ret_t {
          const char* module_id = duk_require_string(ctx, 0);
          duk_get_prop_string(ctx, 2, "filename");
          const char* filename = duk_require_string(ctx, -1);

          bool push_failed = false;
          try {
            // Keep the file contents alive outside the protected Duktape call.
            // Any Duktape error is caught before the C++ result is destroyed.
            auto result = impl::read_file(filename);
            if (result) {
              auto push_source = [](duk_context* ctx, void* udata) -> duk_ret_t {
                auto code = static_cast<const std::string*>(udata);
                duk_push_lstring(ctx, code->data(), code->size());
                return 1;
              };
              if (duk_safe_call(ctx, push_source, &*result, 0, 1) ==
                  DUK_EXEC_SUCCESS) {
                return 1;
              }
              push_failed = true;
            }
          } catch (...) {
            return DUK_RET_ERROR;
          }

          if (push_failed) {
            return duk_throw(ctx);
          }
          return duk_type_error(ctx, "cannot find module: %s", module_id);
        },
        DUK_VARARGS);
    duk_put_prop_string(ctx, -2, "load");

    duk_module_node_init(ctx);
    return 0;
  };

  setup_data data{canonical_path.c_str()};
  if (duk_safe_call(ctx, setup, &data, 0, 1) != DUK_EXEC_SUCCESS) {
    auto message = heap_state.base.memory_exceeded
                       ? "javascript error: max memory exceeded"
                       : std::string("javascript initialization error: ") +
                             duk_safe_to_string(ctx, -1);
    duk_pop(ctx);
    throw eval_error(message);
  }
  duk_pop(ctx);
}

inline void check_input_size(const std::string& code) {
  if (code.size() > max_input_bytes) {
    throw eval_error("javascript error: input too large");
  }
}
} // namespace impl

struct eval_string_to_json_result {
  nlohmann::json json;
  std::string log_messages;
};

inline std::string
eval_file_with_fs_access(const std::filesystem::path& path) noexcept(false) {
  auto result = impl::read_file(path);
  if (!result) {
    if (result.error() == impl::read_file_error::input_too_large) {
      throw eval_error("javascript error: input too large");
    }
    throw eval_error("javascript error: failed to read file: " + path.string());
  }

  std::string code = std::move(*result);

  auto context = impl::create_context_with_limits();
  duk_context* ctx = context.ctx.get();

  // The entry file has no __filename yet. Canonicalize it before setting up
  // module-node so require() can resolve relative modules.
  std::error_code canonical_error;
  auto canonical_path = std::filesystem::canonical(path, canonical_error);
  if (canonical_error) {
    throw eval_error(std::string("failed to get canonical path: ") +
                     path.string());
  }
  impl::setup_module_node(ctx, canonical_path, *context.heap_state);

  //
  // eval
  //

  impl::start_execution_timeout(*context.heap_state);
  if (duk_peval_lstring(ctx, code.data(), code.size()) != 0) {
    auto message = impl::build_eval_error_message(*context.heap_state, ctx);
    throw eval_error(message);
  }

  return std::move(*context.log_messages);
}

inline eval_string_to_json_result
eval_string_to_json(const std::string& code,
                    bool enable_console_log = true) noexcept(false) {
  impl::check_input_size(code);

  auto context = impl::create_context_with_limits(enable_console_log);
  duk_context* ctx = context.ctx.get();

  //
  // eval
  //

  impl::start_execution_timeout(*context.heap_state);
  if (duk_peval_lstring(ctx, code.data(), code.size()) != 0) {
    auto message = impl::build_eval_error_message(*context.heap_state, ctx);
    throw eval_error(message);
  }

  auto json_encode = [](duk_context* ctx, void*) -> duk_ret_t {
    duk_json_encode(ctx, -1);
    return 1;
  };

  if (duk_safe_call(ctx, json_encode, nullptr,
                    1, // nargs
                    1  // nrets
                    ) != DUK_EXEC_SUCCESS) {
    throw eval_error(impl::build_eval_error_message(*context.heap_state, ctx));
  }

  nlohmann::json json;
  duk_size_t len = 0;
  auto encoded = duk_get_lstring(ctx, -1, &len);
  if (encoded) {
    try {
      json = nlohmann::json::parse(
          pqrs::string::cesu8_to_utf8(std::string_view(encoded, len)), nullptr,
          true, true);
    } catch (const nlohmann::json::exception& error) {
      throw eval_error(std::string("javascript error: JSON conversion failed: ") +
                       error.what());
    }
  }

  return {
      .json = json,
      .log_messages = std::move(*context.log_messages),
  };
}
} // namespace pqrs::duktape
