#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include "../options.hpp"
#include <algorithm>
#include <chrono>
#include <functional>
#include <pqrs/dispatcher.hpp>
#include <utility>

namespace pqrs::unix_domain_stream::impl {

inline void schedule_at(dispatcher::extra::dispatcher_client& owner,
                        dispatcher::extra::debounced_task& task,
                        dispatcher::time_point deadline,
                        std::function<void()> function) {
  // The dispatcher waits using a clock with finer ticks. Keep each wait short
  // enough for that conversion, while retaining the original deadline.
  constexpr auto max_wait = std::chrono::hours(24);
  const auto now = std::max(owner.when_now(), dispatcher::dispatcher::when_immediately());
  if (now < deadline && deadline - now > max_wait) {
    task.debounce_at(
        [&owner, &task, deadline, function = std::move(function)] mutable {
          schedule_at(owner, task, deadline, std::move(function));
        },
        now + max_wait);
  } else {
    task.debounce_at(std::move(function), deadline);
  }
}

inline void schedule_after(dispatcher::extra::dispatcher_client& owner,
                           dispatcher::extra::debounced_task& task,
                           std::chrono::milliseconds delay,
                           std::function<void()> function) {
  const auto now = std::max(owner.when_now(), dispatcher::dispatcher::when_immediately());
  const auto latest = dispatcher::time_point::max();
  if (now == latest) {
    return;
  }

  const auto interval = normalize_scheduling_interval(delay);
  schedule_at(owner, task, now > latest - interval ? latest : now + interval, std::move(function));
}

} // namespace pqrs::unix_domain_stream::impl
