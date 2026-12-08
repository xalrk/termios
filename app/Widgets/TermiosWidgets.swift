// The kept-session widgets and the Live Activity (docs/WIDGETS.md).
//
// Sessions (small, medium, Lock Screen): every kept program with its state.
// Session (medium, large, Lock Screen; iOS 17 and later): one kept program
// chosen in the widget's settings (the first when none is chosen), its state
// and, with "Show Session Text in Widgets" on, its last lines.
//
// Both only read the snapshot file (KeptSnapshot.swift) and always show its
// age; 15 minutes after the snapshot was taken they are dimmed. Every tap
// only opens Termios (termios://kept, with the program's name): nothing here
// approves, answers or runs anything. Names and text are privacy sensitive:
// hidden where iOS hides such content, on a locked phone.

import AppIntents
import SwiftUI
import UIKit
import WidgetKit

private let staleAfter: TimeInterval = 15 * 60

// MARK: - Entries

struct KeptEntry: TimelineEntry {
    let date: Date
    let status: KeptSnapshotStatus
    // The Session widget's choice; nil: the first program.
    let chosen: String?
    let stale: Bool
    let sample: Bool

    static func timeline(chosen: String?) -> Timeline<KeptEntry> {
        let status = KeptSnapshotStore.load()
        let now = Date()
        guard case .ready(let snapshot) = status else {
            // Locked: the app reloads the widgets after the next unlock
            // (KeptSnapshotStore.lockedMarkURL). An hourly try covers an app
            // that is not running then.
            let entry = KeptEntry(date: now, status: status, chosen: chosen, stale: false, sample: false)
            return Timeline(entries: [entry], policy: status == .unreadable ? .after(now.addingTimeInterval(3600)) : .never)
        }
        let staleAt = snapshot.generated.addingTimeInterval(staleAfter)
        var entries = [KeptEntry(date: now, status: status, chosen: chosen, stale: staleAt <= now, sample: false)]
        if staleAt > now {
            entries.append(KeptEntry(date: staleAt, status: status, chosen: chosen, stale: true, sample: false))
        }
        return Timeline(entries: entries, policy: .never)
    }

    // The widget gallery's picture: made-up programs, never real ones.
    static let sample = KeptEntry(date: Date(), status: .ready(KeptSnapshot(generated: Date(), text: true, sessions: [
        KeptSession(name: "agent", state: "running", attached: false, lastOutput: Date(),
                    lines: ["$ make test", "ok   42 tests", "> waiting for input"],
                    waiting: true, waitingText: "Apply the migration?"),
        KeptSession(name: "build", state: "stopped", attached: false, lastOutput: nil, lines: []),
    ])), chosen: nil, stale: false, sample: true)
}

struct SessionsProvider: TimelineProvider {
    func placeholder(in context: Context) -> KeptEntry {
        KeptEntry.sample
    }

    func getSnapshot(in context: Context, completion: @escaping (KeptEntry) -> Void) {
        completion(context.isPreview ? KeptEntry.sample : KeptEntry.timeline(chosen: nil).entries[0])
    }

    func getTimeline(in context: Context, completion: @escaping (Timeline<KeptEntry>) -> Void) {
        completion(KeptEntry.timeline(chosen: nil))
    }
}

// MARK: - Colours and links

// The app's own colours (app/TerminalColors.h): the Termios Light and
// Termios Dark backgrounds and inks, and fixed ANSI slots for the states.
private func dynamic(light: UInt32, dark: UInt32) -> Color {
    func color(_ rgb: UInt32) -> UIColor {
        UIColor(red: CGFloat((rgb >> 16) & 0xff) / 255, green: CGFloat((rgb >> 8) & 0xff) / 255,
                blue: CGFloat(rgb & 0xff) / 255, alpha: 1)
    }
    return Color(UIColor { traits in traits.userInterfaceStyle == .dark ? color(dark) : color(light) })
}

enum KeptPalette {
    static let background = dynamic(light: 0xf0f0ec, dark: 0x12141a)
    static let foreground = dynamic(light: 0x12141a, dark: 0xebeef0)
    static let secondary = dynamic(light: 0x5b6169, dark: 0xb3b9bf)
    static let running = dynamic(light: 0x255d52, dark: 0x5cbfa9)
    static let stopped = dynamic(light: 0x85610a, dark: 0xe2b44a)
    static let other = dynamic(light: 0x5b6169, dark: 0x6c747e)

    static func color(_ state: String) -> Color {
        switch state {
        case "running": return running
        case "stopped": return stopped
        default: return other
        }
    }
}

enum KeptLink {
    // termios://kept: the sessions screen; with a name, scrolled to it.
    static func url(_ name: String?) -> URL {
        var components = URLComponents()
        components.scheme = "termios"
        components.host = "kept"
        if let name = name, KeptSnapshotStore.validName(name) {
            components.queryItems = [URLQueryItem(name: "name", value: name)]
        }
        return components.url ?? URL(string: "termios://kept")!
    }
}

func keptStateText(_ session: KeptSession) -> String {
    switch session.state {
    case "running":
        // Marked with termios keep waiting: that comes first.
        if session.waiting {
            return session.attached ? "waiting for you, attached" : "waiting for you"
        }
        return session.attached ? "running, attached" : "running"
    case "stopped": return "stopped"
    case "ended": return "ended"
    default: return "unknown"
    }
}

// MARK: - Shared pieces

extension View {
    @ViewBuilder
    func keptBackground() -> some View {
        if #available(iOS 17.0, *) {
            containerBackground(KeptPalette.background, for: .widget)
        } else {
            background(KeptPalette.background)
        }
    }

    @ViewBuilder
    func keptAccentable() -> some View {
        if #available(iOS 16.0, *) {
            widgetAccentable()
        } else {
            self
        }
    }
}

struct KeptAge: View {
    let entry: KeptEntry

    var body: some View {
        Group {
            if case .ready(let snapshot) = entry.status {
                if entry.sample {
                    Text("just now")
                } else {
                    Text(snapshot.generated, style: .relative) + Text(" ago")
                }
            } else {
                Text(" ")
            }
        }
        .font(.caption2)
        .foregroundColor(entry.stale ? KeptPalette.stopped : KeptPalette.secondary)
        .lineLimit(1)
    }
}

struct KeptMessage: View {
    let status: KeptSnapshotStatus

    var body: some View {
        Text(text)
            .font(.caption)
            .foregroundColor(KeptPalette.secondary)
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
    }

    private var text: String {
        switch status {
        case .ready: return "Nothing is kept."
        case .missing: return "No kept programs seen yet. Start one with termios keep, then leave Termios."
        case .unreadable: return "Unlock to see kept programs."
        }
    }
}

struct KeptStateDot: View {
    let state: String

    var body: some View {
        Circle()
            .fill(KeptPalette.color(state))
            .frame(width: 7, height: 7)
            .accessibilityHidden(true)
    }
}

struct KeptRow: View {
    let session: KeptSession

    var body: some View {
        HStack(spacing: 6) {
            KeptStateDot(state: session.state)
            Text(session.name)
                .font(.system(.caption, design: .monospaced).weight(.semibold))
                .foregroundColor(KeptPalette.foreground)
                .lineLimit(1)
                .privacySensitive()
            Spacer(minLength: 4)
            Text(keptStateText(session))
                .font(.caption2)
                .foregroundColor(KeptPalette.secondary)
                .lineLimit(1)
        }
        .accessibilityElement(children: .combine)
    }
}

// MARK: - Sessions widget

struct SessionsView: View {
    let entry: KeptEntry
    @Environment(\.widgetFamily) private var family

    var body: some View {
        content
            .dynamicTypeSize(...DynamicTypeSize.large)
            .opacity(entry.stale ? 0.6 : 1)
            .keptBackground()
            .widgetURL(KeptLink.url(nil))
    }

    @ViewBuilder
    private var content: some View {
        if #available(iOS 16.0, *) {
            withAccessories
        } else {
            home
        }
    }

    @available(iOS 16.0, *)
    @ViewBuilder
    private var withAccessories: some View {
        switch family {
        case .accessoryInline:
            inline
        case .accessoryCircular:
            ZStack {
                AccessoryWidgetBackground()
                VStack(spacing: 0) {
                    Image(systemName: "terminal")
                    Text("\(running)").font(.headline)
                }
            }
        case .accessoryRectangular:
            VStack(alignment: .leading, spacing: 1) {
                ForEach(sessions.prefix(2), id: \.self) { session in
                    Text("\(session.name) \(keptStateText(session))").lineLimit(1).privacySensitive()
                }
                if sessions.isEmpty {
                    KeptMessage(status: entry.status)
                } else {
                    // The state as of the snapshot, never taken for live.
                    KeptAge(entry: entry)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        default:
            home
        }
    }

    private var home: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text("Kept")
                    .font(.caption.weight(.bold))
                    .foregroundColor(KeptPalette.foreground)
                    .keptAccentable()
                Spacer()
                KeptAge(entry: entry)
            }
            if sessions.isEmpty {
                KeptMessage(status: entry.status)
            } else {
                ForEach(sessions.prefix(family == .systemSmall ? 4 : 5), id: \.self) { session in
                    if family == .systemSmall {
                        KeptRow(session: session)
                    } else {
                        Link(destination: KeptLink.url(session.name)) {
                            KeptRow(session: session)
                        }
                    }
                }
                Spacer(minLength: 0)
            }
        }
    }

    private var sessions: [KeptSession] {
        if case .ready(let snapshot) = entry.status {
            return snapshot.sessions
        }
        return []
    }

    private var running: Int {
        sessions.filter { $0.state == "running" }.count
    }

    // The summary with the snapshot's age.
    private var inline: Text {
        if case .ready(let snapshot) = entry.status, !entry.sample {
            return Text(summary + ", ") + Text(snapshot.generated, style: .relative) + Text(" ago")
        }
        return Text(summary)
    }

    private var summary: String {
        switch entry.status {
        case .ready: return "\(running) of \(sessions.count) kept running"
        case .missing: return "Nothing kept"
        case .unreadable: return "Kept: unlock to see"
        }
    }
}

struct SessionsWidget: Widget {
    var body: some WidgetConfiguration {
        StaticConfiguration(kind: "dev.termios.widgets.sessions", provider: SessionsProvider()) { entry in
            SessionsView(entry: entry)
        }
        .configurationDisplayName("Kept Sessions")
        .description("Every kept program (termios keep) and its state.")
        .supportedFamilies(families)
    }

    private var families: [WidgetFamily] {
        if #available(iOS 16.0, *) {
            return [.systemSmall, .systemMedium, .accessoryRectangular, .accessoryInline, .accessoryCircular]
        }
        return [.systemSmall, .systemMedium]
    }
}

// MARK: - Session widget

@available(iOS 17.0, *)
struct SessionView: View {
    let entry: KeptEntry
    @Environment(\.widgetFamily) private var family

    var body: some View {
        content
            .dynamicTypeSize(...DynamicTypeSize.large)
            .opacity(entry.stale ? 0.6 : 1)
            .keptBackground()
            .widgetURL(KeptLink.url(session?.name))
    }

    private var snapshot: KeptSnapshot? {
        if case .ready(let snapshot) = entry.status {
            return snapshot
        }
        return nil
    }

    private var session: KeptSession? {
        guard let sessions = snapshot?.sessions else { return nil }
        if let chosen = entry.chosen {
            return sessions.first { $0.name == chosen }
        }
        return sessions.first
    }

    @ViewBuilder
    private var content: some View {
        if family == .accessoryRectangular {
            VStack(alignment: .leading, spacing: 1) {
                if let session = session {
                    Text(session.name).font(.headline).lineLimit(1).privacySensitive()
                    Text(keptStateText(session)).lineLimit(1)
                } else {
                    Text(entry.chosen ?? "Kept").font(.headline).lineLimit(1).privacySensitive()
                    Text(missing).lineLimit(2).privacySensitive()
                }
                KeptAge(entry: entry)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        } else {
            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 6) {
                    if let session = session {
                        KeptStateDot(state: session.state)
                        Text(session.name)
                            .font(.system(.caption, design: .monospaced).weight(.bold))
                            .foregroundColor(KeptPalette.foreground)
                            .lineLimit(1)
                            .keptAccentable()
                            .privacySensitive()
                        Text(keptStateText(session))
                            .font(.caption2)
                            .foregroundColor(KeptPalette.secondary)
                            .lineLimit(1)
                    } else {
                        Text(entry.chosen ?? "Kept")
                            .font(.system(.caption, design: .monospaced).weight(.bold))
                            .foregroundColor(KeptPalette.foreground)
                            .lineLimit(1)
                            .privacySensitive()
                    }
                    Spacer(minLength: 4)
                    KeptAge(entry: entry)
                }
                if let session = session {
                    lines(of: session)
                } else if snapshot == nil {
                    KeptMessage(status: entry.status)
                } else {
                    Text(missing)
                        .font(.caption)
                        .foregroundColor(KeptPalette.secondary)
                        .privacySensitive()
                }
                Spacer(minLength: 0)
            }
        }
    }

    @ViewBuilder
    private func lines(of session: KeptSession) -> some View {
        if !session.waitingText.isEmpty {
            // The question of a program marked with termios keep waiting.
            Text(session.waitingText)
                .font(.caption2.weight(.semibold))
                .foregroundColor(KeptPalette.foreground)
                .lineLimit(2)
                .privacySensitive()
        }
        if session.lines.isEmpty {
            Text(session.state != "running" ? "Not running." : snapshot?.text == true ? "No text on its screen." :
                    "Session text is off (Settings › Terminal › Show Session Text in Widgets).")
                .font(.caption2)
                .foregroundColor(KeptPalette.secondary)
        } else {
            VStack(alignment: .leading, spacing: 0) {
                ForEach(Array(session.lines.suffix(family == .systemLarge ? 12 : 5).enumerated()), id: \.offset) { item in
                    Text(item.element.isEmpty ? " " : item.element)
                        .font(.system(size: 11, design: .monospaced))
                        .foregroundColor(KeptPalette.foreground)
                        .lineLimit(1)
                        .truncationMode(.tail)
                        .clipped()
                }
            }
            .clipped()
            .privacySensitive()
        }
    }

    private var missing: String {
        if let chosen = entry.chosen {
            return "No kept program named \(chosen)."
        }
        return "Nothing is kept."
    }
}

@available(iOS 17.0, *)
struct KeptSessionEntity: AppEntity {
    static var typeDisplayRepresentation: TypeDisplayRepresentation = "Kept Program"
    static var defaultQuery = KeptSessionQuery()

    var id: String

    var displayRepresentation: DisplayRepresentation {
        DisplayRepresentation(title: "\(id)")
    }
}

@available(iOS 17.0, *)
struct KeptSessionQuery: EntityQuery {
    func entities(for identifiers: [String]) async throws -> [KeptSessionEntity] {
        identifiers.filter(KeptSnapshotStore.validName).map { KeptSessionEntity(id: $0) }
    }

    func suggestedEntities() async throws -> [KeptSessionEntity] {
        guard case .ready(let snapshot) = KeptSnapshotStore.load() else { return [] }
        return snapshot.sessions.map { KeptSessionEntity(id: $0.name) }
    }
}

@available(iOS 17.0, *)
struct SelectKeptSessionIntent: WidgetConfigurationIntent {
    static var title: LocalizedStringResource = "Kept Program"
    static var description = IntentDescription("The kept program the widget shows.")

    @Parameter(title: "Program")
    var session: KeptSessionEntity?
}

@available(iOS 17.0, *)
struct SessionProvider: AppIntentTimelineProvider {
    func placeholder(in context: Context) -> KeptEntry {
        KeptEntry.sample
    }

    func snapshot(for configuration: SelectKeptSessionIntent, in context: Context) async -> KeptEntry {
        context.isPreview ? KeptEntry.sample : KeptEntry.timeline(chosen: configuration.session?.id).entries[0]
    }

    func timeline(for configuration: SelectKeptSessionIntent, in context: Context) async -> Timeline<KeptEntry> {
        KeptEntry.timeline(chosen: configuration.session?.id)
    }
}

@available(iOS 17.0, *)
struct SessionWidget: Widget {
    var body: some WidgetConfiguration {
        AppIntentConfiguration(kind: "dev.termios.widgets.session", intent: SelectKeptSessionIntent.self,
                               provider: SessionProvider()) { entry in
            SessionView(entry: entry)
        }
        .configurationDisplayName("Kept Session")
        .description("One kept program: its state and, when allowed in Settings, its last lines.")
        .supportedFamilies([.systemMedium, .systemLarge, .accessoryRectangular])
    }
}

// MARK: - Bundle

@main
struct TermiosWidgets: WidgetBundle {
    var body: some Widget {
        SessionsWidget()
        if #available(iOS 16.1, *) {
            KeptSessionsLiveActivity()
        }
        if #available(iOS 17.0, *) {
            SessionWidget()
        }
    }
}
