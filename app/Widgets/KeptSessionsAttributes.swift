// The Live Activity's data, shared by the app (app/WidgetBridge.swift, which
// starts and updates it) and the widget extension (which draws it). Names
// and states only, never terminal text; no push updates.

#if canImport(ActivityKit)
import ActivityKit
import Foundation

@available(iOS 16.1, *)
struct KeptSessionsAttributes: ActivityAttributes {
    struct ContentState: Codable, Hashable {
        // How many kept programs run.
        var count: Int
        // The most recent one: a name termios keep accepts, and "attached"
        // or "detached".
        var name: String
        var state: String
        // When the app last read the state.
        var updated: Date
    }
}
#endif
