// Reading the snapshot the app writes (app/KeptWidgets.m) for the widgets.
// The file sits in the app group's container, found the way the app finds it
// (app/AppGroup.m reads the group from this extension's own signature, so a
// group renamed by a sideloading tool works). Every field is checked again
// here: names as termios keep accepts them, states from a fixed set, text
// without control or bidirectional characters, within the same bounds as the
// writer. Nothing in it can choose a URL, an image or a colour.

import Foundation

struct KeptSession: Hashable {
    let name: String
    // "running", "stopped", "ended" or "unknown".
    let state: String
    let attached: Bool
    let lastOutput: Date?
    // Empty unless "Show Session Text in Widgets" is on.
    let lines: [String]
    // A running program marked with termios keep waiting, and its question
    // (empty unless "Show Session Text in Widgets" is on).
    var waiting: Bool = false
    var waitingText: String = ""
}

struct KeptSnapshot: Hashable {
    let generated: Date
    let text: Bool
    let sessions: [KeptSession]
}

enum KeptSnapshotStatus: Hashable {
    case ready(KeptSnapshot)
    // No file: the app has not written one (no kept program seen yet).
    case missing
    // A file that cannot be read now: the phone is locked (complete file
    // protection), or the file is not one the app writes.
    case unreadable
}

enum KeptSnapshotStore {
    static let format = "termios-widgets/1"
    static let maxBytes = 16 * 1024
    static let maxSessions = 12
    static let maxLines = 12
    static let maxLineCharacters = 60
    static let maxMarks = 4
    static let states: Set<String> = ["running", "stopped", "ended", "unknown"]

    static var url: URL? {
        guard let container = ContainerURL() else { return nil }
        return container.appendingPathComponent("widgets", isDirectory: true)
            .appendingPathComponent("snapshot.json", isDirectory: false)
    }

    // An empty file that asks the app for a reload after the next unlock:
    // left when a widget was drawn while the phone was locked. It holds
    // nothing and is readable after the first unlock since starting.
    static var lockedMarkURL: URL? {
        ContainerURL()?.appendingPathComponent("widgets-locked", isDirectory: false)
    }

    static func load() -> KeptSnapshotStatus {
        guard let url = url else { return .missing }
        if !FileManager.default.fileExists(atPath: url.path) {
            return .missing
        }
        guard let handle = try? FileHandle(forReadingFrom: url) else {
            markLocked()
            return .unreadable
        }
        defer { try? handle.close() }
        let data = handle.readData(ofLength: maxBytes + 1)
        guard data.count <= maxBytes, let snapshot = parse(data) else { return .unreadable }
        return .ready(snapshot)
    }

    private static func markLocked() {
        guard let mark = lockedMarkURL, !FileManager.default.fileExists(atPath: mark.path) else { return }
        FileManager.default.createFile(atPath: mark.path, contents: Data(),
                                       attributes: [.protectionKey: FileProtectionType.completeUntilFirstUserAuthentication])
    }

    static func parse(_ data: Data) -> KeptSnapshot? {
        guard let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              object["format"] as? String == format,
              let generated = date(object["generated"]),
              let list = object["sessions"] as? [Any] else { return nil }
        let text = object["text"] as? Bool ?? false
        var sessions: [KeptSession] = []
        var names = Set<String>()
        for item in list.prefix(maxSessions) {
            // The first entry of a name counts.
            guard let entry = item as? [String: Any], let name = entry["name"] as? String, validName(name),
                  names.insert(name).inserted else {
                continue
            }
            var state = entry["state"] as? String ?? "unknown"
            if !states.contains(state) {
                state = "unknown"
            }
            var lines: [String] = []
            if text, state == "running", let raw = entry["lines"] as? [Any] {
                lines = raw.suffix(maxLines).compactMap { $0 as? String }.map(clean)
            }
            let waiting = state == "running" && (entry["waiting"] as? Bool ?? false)
            let waitingText = waiting && text ? clean(entry["waiting_text"] as? String ?? "") : ""
            sessions.append(KeptSession(name: name, state: state,
                                        attached: state == "running" && (entry["attached"] as? Bool ?? false),
                                        lastOutput: date(entry["last_output"]), lines: lines,
                                        waiting: waiting, waitingText: waitingText))
        }
        return KeptSnapshot(generated: generated, text: text, sessions: sessions)
    }

    // A name termios keep accepts: letters, digits, '_' and '-', 1 to 64
    // characters, not starting with '-' or '_'.
    static func validName(_ name: String) -> Bool {
        guard (1...64).contains(name.utf8.count), let first = name.unicodeScalars.first,
              first != "-", first != "_" else { return false }
        return name.unicodeScalars.allSatisfy { scalar in
            scalar.isASCII && (CharacterSet.alphanumerics.contains(scalar) || scalar == "-" || scalar == "_")
        }
    }

    // Control, format (bidirectional controls among them) and separator
    // characters removed; at most maxLineCharacters characters, each with at
    // most maxMarks combining marks (a pile of them would draw over the
    // labels around the line).
    static func clean(_ line: String) -> String {
        var scalars = String.UnicodeScalarView()
        for scalar in line.unicodeScalars {
            switch scalar.properties.generalCategory {
            case .control, .format, .lineSeparator, .paragraphSeparator, .surrogate, .privateUse, .unassigned:
                continue
            default:
                scalars.append(scalar)
            }
        }
        var result = ""
        for character in String(scalars).prefix(maxLineCharacters) {
            var marks = 0
            var kept = String.UnicodeScalarView()
            for scalar in character.unicodeScalars {
                switch scalar.properties.generalCategory {
                case .nonspacingMark, .spacingMark, .enclosingMark:
                    marks += 1
                    if marks > maxMarks {
                        continue
                    }
                default:
                    break
                }
                kept.append(scalar)
            }
            result.unicodeScalars.append(contentsOf: kept)
        }
        return result
    }

    private static func date(_ value: Any?) -> Date? {
        guard let number = value as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID() else { return nil }
        let seconds = number.doubleValue
        guard seconds.isFinite, seconds > 0, seconds < 1e11 else { return nil }
        return Date(timeIntervalSince1970: seconds)
    }
}
