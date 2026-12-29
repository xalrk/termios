// The Live Activity for kept programs ("Live Activity for Kept Sessions" in
// Settings > Terminal, off by default): how many run, and the name and state
// of the most recent one. Started, updated and ended by the app
// (app/WidgetBridge.swift); never terminal text, no push updates.

#if canImport(ActivityKit)
import ActivityKit
import SwiftUI
import WidgetKit

@available(iOS 16.1, *)
struct KeptSessionsLiveActivity: Widget {
    var body: some WidgetConfiguration {
        ActivityConfiguration(for: KeptSessionsAttributes.self) { context in
            KeptActivityView(state: context.state)
                .padding(14)
                .activityBackgroundTint(KeptPalette.background)
                .activitySystemActionForegroundColor(KeptPalette.foreground)
                .widgetURL(KeptLink.url(context.state.name))
        } dynamicIsland: { context in
            DynamicIsland {
                DynamicIslandExpandedRegion(.leading) {
                    Label("\(context.state.count)", systemImage: "terminal")
                }
                DynamicIslandExpandedRegion(.trailing) {
                    Text(context.state.state)
                        .font(.caption)
                }
                DynamicIslandExpandedRegion(.bottom) {
                    Text(context.state.name)
                        .font(.system(.body, design: .monospaced))
                        .lineLimit(1)
                        .privacySensitive()
                }
            } compactLeading: {
                Image(systemName: "terminal")
            } compactTrailing: {
                Text("\(context.state.count)")
            } minimal: {
                Text("\(context.state.count)")
            }
            .widgetURL(KeptLink.url(context.state.name))
        }
    }
}

@available(iOS 16.1, *)
struct KeptActivityView: View {
    let state: KeptSessionsAttributes.ContentState

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: "terminal")
                .font(.title2)
                .foregroundColor(KeptPalette.running)
            VStack(alignment: .leading, spacing: 2) {
                Text(state.count == 1 ? "1 kept program running" : "\(state.count) kept programs running")
                    .font(.headline)
                    .foregroundColor(KeptPalette.foreground)
                HStack(spacing: 4) {
                    Text(KeptSnapshotStore.validName(state.name) ? state.name : "?")
                        .font(.system(.subheadline, design: .monospaced))
                        .lineLimit(1)
                        .privacySensitive()
                    Text(state.state == "attached" ? "attached" : "detached")
                        .font(.subheadline)
                }
                .foregroundColor(KeptPalette.secondary)
            }
            Spacer(minLength: 0)
            (Text(state.updated, style: .relative) + Text(" ago"))
                .font(.caption2)
                .foregroundColor(KeptPalette.secondary)
                .multilineTextAlignment(.trailing)
        }
        .dynamicTypeSize(...DynamicTypeSize.large)
    }
}
#endif
