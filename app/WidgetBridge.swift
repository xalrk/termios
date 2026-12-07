// WidgetKit and ActivityKit for app/KeptWidgets.m, which has no Swift
// interface to call: it reaches this class by its name. See docs/WIDGETS.md.

import Foundation
import UIKit
import WidgetKit
#if canImport(ActivityKit)
import ActivityKit
#endif

@objc(TermiosWidgetBridge)
final class TermiosWidgetBridge: NSObject {
    @objc(reloadWidgets)
    static func reloadWidgets() {
        WidgetCenter.shared.reloadAllTimelines()
    }

    // Whether a widget of the app is on a Home Screen or the Lock Screen.
    // When it cannot be told, yes.
    @objc(checkWidgetsInstalled:)
    static func checkWidgetsInstalled(_ completion: @escaping (Bool) -> Void) {
        WidgetCenter.shared.getCurrentConfigurations { result in
            switch result {
            case .success(let widgets):
                completion(!widgets.isEmpty)
            case .failure:
                completion(true)
            }
        }
    }

    // Updates the activity, or starts one when none is showing. iOS starts
    // a Live Activity only for an app in the front, so in the background a
    // missing one is not requested. Returns whether one is showing now.
    // Main thread.
    @objc(updateKeptActivity:)
    static func updateKeptActivity(_ info: NSDictionary) -> Bool {
        #if canImport(ActivityKit)
        guard #available(iOS 16.1, *) else { return true }
        guard let count = info["count"] as? Int, let name = info["name"] as? String,
              let state = info["state"] as? String, let updated = info["updated"] as? Double else { return true }
        let content = KeptSessionsAttributes.ContentState(count: count, name: String(name.prefix(64)),
                                                          state: state == "attached" ? "attached" : "detached",
                                                          updated: Date(timeIntervalSince1970: updated))
        guard ActivityAuthorizationInfo().areActivitiesEnabled else { return true }
        // iOS ends an activity after some hours but keeps showing it: such
        // an activity is replaced.
        var live: [Activity<KeptSessionsAttributes>] = []
        for activity in Activity<KeptSessionsAttributes>.activities {
            if showing(activity) && live.isEmpty {
                live.append(activity)
            } else {
                Task {
                    await activity.end(using: nil, dismissalPolicy: .immediate)
                }
            }
        }
        if let activity = live.first {
            Task {
                await activity.update(using: content)
            }
            return true
        }
        guard UIApplication.shared.applicationState != .background else { return false }
        do {
            _ = try Activity<KeptSessionsAttributes>.request(attributes: KeptSessionsAttributes(),
                                                             contentState: content, pushType: nil)
            return true
        } catch {
            return false
        }
        #else
        return true
        #endif
    }

    #if canImport(ActivityKit)
    @available(iOS 16.1, *)
    private static func showing(_ activity: Activity<KeptSessionsAttributes>) -> Bool {
        if activity.activityState == .active {
            return true
        }
        if #available(iOS 16.2, *) {
            return activity.activityState == .stale
        }
        return false
    }
    #endif

    // With wait, returns once the activities ended or after a second (the
    // app is about to end).
    @objc(endKeptActivityWaiting:)
    static func endKeptActivity(waiting wait: Bool) {
        #if canImport(ActivityKit)
        guard #available(iOS 16.1, *) else { return }
        let running = Activity<KeptSessionsAttributes>.activities
        if running.isEmpty {
            return
        }
        let done = DispatchSemaphore(value: 0)
        Task {
            for activity in running {
                await activity.end(using: nil, dismissalPolicy: .immediate)
            }
            done.signal()
        }
        if wait {
            _ = done.wait(timeout: .now() + 1)
        }
        #endif
    }
}
