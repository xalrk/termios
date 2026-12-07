// WidgetKit and ActivityKit for app/KeptWidgets.m, which has no Swift
// interface to call: it reaches this class by its name. See docs/WIDGETS.md.

import Foundation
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

    @objc(updateKeptActivity:)
    static func updateKeptActivity(_ info: NSDictionary) {
        #if canImport(ActivityKit)
        guard #available(iOS 16.1, *) else { return }
        guard let count = info["count"] as? Int, let name = info["name"] as? String,
              let state = info["state"] as? String, let updated = info["updated"] as? Double else { return }
        let content = KeptSessionsAttributes.ContentState(count: count, name: String(name.prefix(64)),
                                                          state: state == "attached" ? "attached" : "detached",
                                                          updated: Date(timeIntervalSince1970: updated))
        guard ActivityAuthorizationInfo().areActivitiesEnabled else { return }
        let running = Activity<KeptSessionsAttributes>.activities
        if let activity = running.first {
            Task {
                await activity.update(using: content)
            }
            for extra in running.dropFirst() {
                Task {
                    await extra.end(using: nil, dismissalPolicy: .immediate)
                }
            }
        } else {
            _ = try? Activity<KeptSessionsAttributes>.request(attributes: KeptSessionsAttributes(),
                                                               contentState: content, pushType: nil)
        }
        #endif
    }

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
