#pragma once

#include <utility>

namespace krbn {
// Use for a subscription whose publisher is owned by the subscriber. The
// signal removes the handler when destroyed or explicitly disconnected.
template <typename Signal, typename Handler>
void connect_with_signal_lifetime(Signal& signal, Handler&& handler) {
  static_cast<void>(signal.connect(std::forward<Handler>(handler)).release());
}
} // namespace krbn
