// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

import Foundation

@inline(__always)
private func syncMainActorCall(_ operation: @MainActor () -> Void) {
  if Thread.isMainThread {
    MainActor.assumeIsolated {
      operation()
    }
  } else {
    DispatchQueue.main.sync {
      MainActor.assumeIsolated {
        operation()
      }
    }
  }
}

@_cdecl("pqrs_osx_accessibility_monitor_set_callback")
func PQRSOSXAccessibilityMonitorSetCallback(
  _ callback: @escaping PQRSOSXAccessibility.MonitorCallback,
  _ monitoring: UnsafePointer<pqrs_osx_accessibility_monitoring>,
  _ generation: UInt64
) {
  syncMainActorCall {
    PQRSOSXAccessibility.Monitor.shared.setCallback(
      callback,
      monitoringOptions: AccessibilityMonitoringOptions(monitoring.pointee),
      generation: generation
    )
  }
}

@_cdecl("pqrs_osx_accessibility_monitor_set_monitoring")
func PQRSOSXAccessibilityMonitorSetMonitoring(
  _ monitoring: UnsafePointer<pqrs_osx_accessibility_monitoring>,
  _ generation: UInt64
) {
  syncMainActorCall {
    PQRSOSXAccessibility.Monitor.shared.setMonitoringOptions(
      AccessibilityMonitoringOptions(monitoring.pointee),
      generation: generation
    )
  }
}

@_cdecl("pqrs_osx_accessibility_monitor_unset_callback")
func PQRSOSXAccessibilityMonitorUnsetCallback(_ generation: UInt64) {
  syncMainActorCall {
    PQRSOSXAccessibility.Monitor.shared.unsetCallback(generation: generation)
  }
}

@_cdecl("pqrs_osx_accessibility_monitor_trigger")
func PQRSOSXAccessibilityMonitorTrigger(_ generation: UInt64) {
  // Shutdown on the main thread can wait for the dispatcher to drain.
  DispatchQueue.main.async {
    PQRSOSXAccessibility.Monitor.shared.trigger(generation: generation)
  }
}
