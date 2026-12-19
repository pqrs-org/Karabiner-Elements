#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::dispatcher::dispatcher_client` can be used safely in a multi-threaded environment.

#include "dispatcher.hpp"
#include <memory>
#include <utility>

namespace pqrs::dispatcher {
class dispatcher_client {
  friend class dispatcher_client_constructor_exception_guard;

public:
  virtual ~dispatcher_client() {
    if (auto d = weak_dispatcher_.lock()) {
      if (d->attached(object_id_)) {
        // The derived class must detach before its members are destroyed.
        abort();
      }
    }
  }

  // Returns false if `function` is empty, the dispatcher is unavailable,
  // terminating or terminated, or this client is no longer attached.
  bool enqueue_to_dispatcher(std::function<void()> function,
                             time_point when = dispatcher::when_immediately()) const {
    if (auto d = weak_dispatcher_.lock()) {
      return d->enqueue(object_id_, std::move(function), when);
    }

    return false;
  }

  time_point when_now() const {
    if (auto d = weak_dispatcher_.lock()) {
      if (auto s = d->lock_weak_time_source()) {
        return s->now();
      }
    }

    return dispatcher::when_immediately();
  }

  [[nodiscard]] bool attached() const {
    if (auto d = weak_dispatcher_.lock()) {
      return d->attached(object_id_);
    }
    return false;
  }

  [[nodiscard]] bool dispatcher_thread() const {
    if (auto d = weak_dispatcher_.lock()) {
      return d->dispatcher_thread();
    }
    return false;
  }

protected:
  explicit dispatcher_client(std::weak_ptr<dispatcher> weak_dispatcher)
      : weak_dispatcher_(std::move(weak_dispatcher)) {
    if (auto d = weak_dispatcher_.lock()) {
      // A dispatcher that is stopping or stopped does not register new clients.
      d->attach(object_id_);
    }
  }

  // Call one of the detach_from_dispatcher overloads in the derived
  // destructor, before member destruction begins. If the derived class
  // exposes an earlier shutdown path, it must keep the client alive and
  // coordinate destruction with completion of that detach. A repeated
  // call may return while the first detach is still in progress.
  void detach_from_dispatcher() const {
    if (auto d = weak_dispatcher_.lock()) {
      d->detach(object_id_);
    }
  }

  // A registered client's first detach runs cleanup on the worker before
  // returning. An empty function detaches without cleanup. No cleanup runs
  // if the client was never registered or was already detached.
  void detach_from_dispatcher(std::function<void()> function) const {
    if (auto d = weak_dispatcher_.lock()) {
      d->detach(object_id_, std::move(function));
    }
  }

  // Registration stays with the dispatcher selected at construction.
  const std::weak_ptr<dispatcher> weak_dispatcher_;

private:
  pqrs::dispatcher::detail::object_id object_id_{pqrs::dispatcher::detail::make_new_object_id()};
};
} // namespace pqrs::dispatcher
