#pragma once

// pqrs::signal_slot v1.0.0

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// Keep each signal::connect() result for as long as its callback is needed.
// Use scoped_connection for one subscription or scoped_connections for several.
// Resetting or destroying a scoped connection or group waits for its callbacks
// to finish and destroys their handlers and captures before returning.
// Destroying the signal disconnects its slots. A callback already selected
// for delivery may still run after the signal is destroyed.
//
// Several subscriptions owned by a subscriber
//
//   struct publisher {
//     pqrs::signal_slot::signal<void(int)> value_changed;
//     pqrs::signal_slot::signal<void(int)> limit_changed;
//   };
//
//   class observer {
//   public:
//     explicit observer(publisher& source) {
//       // Different signals can emit concurrently. These callbacks use
//       // separate members. Synchronize any state they share.
//       subscriptions_.add(source.value_changed.connect(
//           [&value = value_](int next) { value = next; }));
//       subscriptions_.add(source.limit_changed.connect(
//           [&limit = limit_](int next) { limit = next; }));
//     }
//
//   private:
//     int value_{0};
//     int limit_{0};
//     // Declare the group last so it is destroyed before callback state.
//     // Tear it down outside its callbacks and any locks they need.
//     pqrs::signal_slot::scoped_connections subscriptions_;
//   };
//
//   publisher source;
//   {
//     observer subscriber(source);
//     source.value_changed(42);
//     source.limit_changed(100);
//   } // Both subscriptions end here.

// Using a dispatcher and debounced_task
//
// This example assumes that changed is emitted only on the same dispatcher.
// Destroy the observer outside its subscribed callback. Detach stops the task,
// then member destruction disconnects the subscriptions.
//
//   #include <chrono>
//   #include <iostream>
//   #include <memory>
//   #include <pqrs/dispatcher.hpp>
//   #include <utility>
//
//   class debounced_observer final : public pqrs::dispatcher::extra::dispatcher_client {
//     pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard guard_{*this};
//
//   public:
//     debounced_observer(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
//                        pqrs::signal_slot::signal<void(int)>& changed)
//         : dispatcher_client(std::move(dispatcher)) {
//       guard_.initialize([&] {
//         subscriptions_.add(changed.connect([&task = task_](int value) {
//           task.debounce_after([value] { std::cout << value << '\n'; },
//                               std::chrono::milliseconds(20));
//         }));
//       });
//     }
//
//     ~debounced_observer() override {
//       detach_from_dispatcher();
//     }
//
//   private:
//     // Construct after potentially throwing members; destruction requires detach.
//     pqrs::dispatcher::extra::debounced_task task_{*this};
//
//     // Destroy the subscriptions before the task they use.
//     pqrs::signal_slot::scoped_connections subscriptions_;
//   };
//
// Choosing when to reset subscriptions
//
// - Call reset() to unsubscribe while the observer is still alive. If the
//   destructor body tears down callback state, reset before that cleanup.
//   With same-dispatcher emissions, a detach_from_dispatcher cleanup can do
//   this on that thread. Run it outside the subscribed callbacks.
//
// - Prefer task_ before subscriptions_ when subscriptions use the task.
//   If task_ needs to come later, for example to follow a potentially throwing
//   member, reset the group before member destruction if callbacks use task_.
//   If registration can throw in that layout, reset in the guarded constructor
//   body before rethrowing. The guard detaches before members unwind.
//
// - If emissions can come from other threads and early reset is needed,
//   reset before detaching from a thread that can wait for the callbacks.
//   Keep the dispatcher available while they finish and release any locks
//   they need before waiting.

#include <pqrs/signal_slot/connection.hpp>
#include <pqrs/signal_slot/scoped_connection.hpp>
#include <pqrs/signal_slot/scoped_connections.hpp>
#include <pqrs/signal_slot/signal.hpp>
