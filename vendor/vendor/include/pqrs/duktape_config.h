#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <duktape/duk_config.h>
#include <stdint.h>
#include <time.h>

#ifndef DUK_USE_INTERRUPT_COUNTER
#define DUK_USE_INTERRUPT_COUNTER
#endif

#ifdef DUK_USE_CALLSTACK_LIMIT
#undef DUK_USE_CALLSTACK_LIMIT
#endif
#define DUK_USE_CALLSTACK_LIMIT 1000

typedef struct pqrs_duktape_timeout_state {
  uint64_t deadline_ns;
  int timed_out;
} pqrs_duktape_timeout_state;

typedef struct pqrs_duktape_heap_state {
  pqrs_duktape_timeout_state timeout;
  uint64_t memory_limit_bytes;
  uint64_t memory_used_bytes;
  int memory_exceeded;
} pqrs_duktape_heap_state;

static inline uint64_t pqrs_duktape_get_monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

static inline int pqrs_duktape_exec_timeout_check(pqrs_duktape_timeout_state* state) {
  if (!state || state->deadline_ns == 0) {
    return 0;
  }
  if (pqrs_duktape_get_monotonic_ns() > state->deadline_ns) {
    state->timed_out = 1;
    return 1;
  }
  return 0;
}

#ifdef DUK_USE_EXEC_TIMEOUT_CHECK
#undef DUK_USE_EXEC_TIMEOUT_CHECK
#endif
#define DUK_USE_EXEC_TIMEOUT_CHECK(udata) \
  pqrs_duktape_exec_timeout_check(&((pqrs_duktape_heap_state*)(udata))->timeout)
