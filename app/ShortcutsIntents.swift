// The actions Termios offers in the Shortcuts app. This file only declares
// them; TermiosShortcutRunner (app/ShortcutsRun.m) does the work, and
// docs/SHORTCUTS.md describes them.

import AppIntents
import Foundation

@available(iOS 16.0, *)
struct TermiosIntentError: Error, CustomLocalizedStringResourceConvertible {
    let message: String

    var localizedStringResource: LocalizedStringResource {
        "\(message)"
    }
}

// Run Command and Run Script File need the phone unlocked unless the user
// allowed runs while it is locked (the shortcuts.locked capability). The
// default policy, .alwaysAllowed, lets an intent run "without authentication,
// including when the device is locked" (Apple's documentation of
// AppIntent.authenticationPolicy:
// https://developer.apple.com/documentation/appintents/appintent/authenticationpolicy),
// so Siri could start a command from a locked phone. .requiresAuthentication
// makes iOS ask for the phone to be unlocked first. The runner checks again
// (app/ShortcutsRun.m), so a run on a locked phone is refused also where iOS
// did not ask.
@available(iOS 16.0, *)
private func commandAuthenticationPolicy() -> IntentAuthenticationPolicy {
    TermiosShortcutRunner.allowsRunsWhileLocked ? .alwaysAllowed : .requiresAuthentication
}

// The result of Run Command and Run Script File. Passed on as text, it is the
// command's standard output; Get Details of Command Result shows the rest.
@available(iOS 16.0, *)
struct CommandResultEntity: AppEntity {
    static var typeDisplayRepresentation: TypeDisplayRepresentation = "Command Result"
    static var defaultQuery = CommandResultQuery()

    var id: String

    @Property(title: "Standard Output")
    var standardOutput: String

    @Property(title: "Exit Status")
    var exitStatus: Int

    @Property(title: "Standard Error")
    var standardError: String

    @Property(title: "Timed Out")
    var timedOut: Bool

    @Property(title: "Output Truncated")
    var outputTruncated: Bool

    var displayRepresentation: DisplayRepresentation {
        DisplayRepresentation(title: "\(standardOutput)")
    }

    init(_ result: TermiosRunResult) {
        id = UUID().uuidString
        standardOutput = result.standardOutput
        exitStatus = result.exitStatus
        standardError = result.standardError
        timedOut = result.timedOut
        outputTruncated = result.outputTruncated
    }
}

// Results exist only for the run of a shortcut; the latest few are kept so
// that a later action in the same shortcut can look one up again.
@available(iOS 16.0, *)
final class CommandResultStore {
    static let shared = CommandResultStore()
    private let lock = NSLock()
    private var results: [CommandResultEntity] = []

    func add(_ result: CommandResultEntity) {
        lock.lock()
        results.append(result)
        if results.count > 8 {
            results.removeFirst(results.count - 8)
        }
        lock.unlock()
    }

    func find(_ identifiers: [String]) -> [CommandResultEntity] {
        lock.lock()
        defer { lock.unlock() }
        return results.filter { identifiers.contains($0.id) }
    }
}

@available(iOS 16.0, *)
struct CommandResultQuery: EntityQuery {
    func entities(for identifiers: [String]) async throws -> [CommandResultEntity] {
        CommandResultStore.shared.find(identifiers)
    }
}

@available(iOS 16.0, *)
private func checkInputSize(_ bytes: Int64) throws {
    if let error = termios_run_input_size_error(bytes) {
        throw TermiosIntentError(message: error.localizedDescription)
    }
}

// Input File is checked by its size first and read with a bound, so a large
// file (a screen recording from the share sheet) never comes into memory
// only to be refused.
@available(iOS 16.0, *)
private func standardInput(_ text: String?, _ file: IntentFile?) throws -> Data? {
    if let text = text, !text.isEmpty, file != nil {
        throw TermiosIntentError(message: "Give either Input or Input File, not both.")
    }
    guard let file = file else {
        return text.flatMap { $0.isEmpty ? nil : $0.data(using: .utf8) }
    }
    if let url = file.fileURL {
        let accessing = url.startAccessingSecurityScopedResource()
        defer {
            if accessing {
                url.stopAccessingSecurityScopedResource()
            }
        }
        if let size = try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize {
            try checkInputSize(Int64(size))
        }
        let handle = try FileHandle(forReadingFrom: url)
        defer { try? handle.close() }
        let data = try handle.read(upToCount: Int(termios_run_input_limit()) + 1) ?? Data()
        try checkInputSize(Int64(data.count))
        return data
    }
    // Without a URL the file's data is already in memory.
    try checkInputSize(Int64(file.data.count))
    return file.data
}

// The request is handed to the runner's queue and cancelled from any thread;
// its cancel flag is atomic and the rest is not changed after the start.
extension TermiosRunRequest: @unchecked Sendable {}

// Stopping the shortcut stops the command too (unless Keep Running After
// Timeout is on).
@available(iOS 16.0, *)
private func runInLinux(_ request: TermiosRunRequest) async throws -> CommandResultEntity {
    let result: TermiosRunResult = try await withTaskCancellationHandler {
        try await withCheckedThrowingContinuation { continuation in
            TermiosShortcutRunner.run(request) { result, error in
                if let result = result {
                    continuation.resume(returning: result)
                } else {
                    continuation.resume(throwing: TermiosIntentError(
                        message: error?.localizedDescription ?? "The command could not be run."))
                }
            }
        }
    } onCancel: {
        request.cancel()
    }
    let entity = CommandResultEntity(result)
    CommandResultStore.shared.add(entity)
    return entity
}

@available(iOS 16.0, *)
struct RunCommandIntent: AppIntent {
    static var title: LocalizedStringResource = "Run Command"
    static var description = IntentDescription(
        """
        Runs a Linux command or a short shell script in Termios without opening it, and passes on its \
        standard output. Get Details of Command Result gives the exit status and standard error. The \
        command runs with /bin/sh as the user the terminal logs in as, and is stopped after the timeout, \
        at most 15 seconds; use Open Terminal with Command for anything longer or interactive. Needs \
        \"Allow Shortcuts to run commands\" in Termios: Settings > Permissions.
        """,
        categoryName: "Linux")
    static var openAppWhenRun: Bool = false
    static var authenticationPolicy: IntentAuthenticationPolicy { commandAuthenticationPolicy() }

    @Parameter(title: "Command", description: "A command line or a shell script, run with /bin/sh -c.",
               inputOptions: String.IntentInputOptions(capitalizationType: .none, multiline: true,
                                                       autocorrect: false, smartQuotes: false, smartDashes: false))
    var command: String

    @Parameter(title: "Working Directory",
               description: "An absolute Linux path, such as /root/src. Empty: the home directory.")
    var workingDirectory: String?

    @Parameter(title: "Input", description: "Text given to the command as its standard input.",
               inputOptions: String.IntentInputOptions(capitalizationType: .none, multiline: true,
                                                       autocorrect: false, smartQuotes: false, smartDashes: false))
    var input: String?

    @Parameter(title: "Input File", description: "A file given to the command as its standard input.")
    var inputFile: IntentFile?

    @Parameter(title: "Timeout",
               description: "Seconds from the start of the action until the command is stopped, from 1 to 15.",
               default: 15, inclusiveRange: (1, 15))
    var timeout: Int

    @Parameter(title: "Keep Running After Timeout",
               description: "Leave the command running after the timeout, or when the shortcut is stopped, instead of stopping it.",
               default: false)
    var keepRunning: Bool

    static var parameterSummary: some ParameterSummary {
        Summary("Run \(\.$command) in Linux") {
            \.$workingDirectory
            \.$input
            \.$inputFile
            \.$timeout
            \.$keepRunning
        }
    }

    func perform() async throws -> some IntentResult & ReturnsValue<CommandResultEntity> {
        let request = TermiosRunRequest()
        request.startTime = ProcessInfo.processInfo.systemUptime
        request.action = .command
        request.command = command
        request.workingDirectory = workingDirectory
        request.standardInput = try standardInput(input, inputFile)
        request.timeout = Double(timeout)
        request.keepRunning = keepRunning
        return .result(value: try await runInLinux(request))
    }
}

@available(iOS 16.0, *)
struct RunScriptFileIntent: AppIntent {
    static var title: LocalizedStringResource = "Run Script File"
    static var description = IntentDescription(
        """
        Runs a script or program that is in Linux in Termios, without opening it, and passes on its \
        standard output. An executable file runs by itself, so its #! line counts; any other file runs \
        with /bin/sh. Get Details of Command Result gives the exit status and standard error. Needs \
        \"Allow Shortcuts to run commands\" in Termios: Settings > Permissions.
        """,
        categoryName: "Linux")
    static var openAppWhenRun: Bool = false
    static var authenticationPolicy: IntentAuthenticationPolicy { commandAuthenticationPolicy() }

    @Parameter(title: "Script", description: "The absolute Linux path of the script, such as /root/bin/backup.sh.",
               inputOptions: String.IntentInputOptions(capitalizationType: .none, autocorrect: false,
                                                       smartQuotes: false, smartDashes: false))
    var path: String

    @Parameter(title: "Arguments", description: "Passed to the script as they are, one per item.")
    var arguments: [String]?

    @Parameter(title: "Working Directory",
               description: "An absolute Linux path, such as /root/src. Empty: the home directory.")
    var workingDirectory: String?

    @Parameter(title: "Input", description: "Text given to the script as its standard input.",
               inputOptions: String.IntentInputOptions(capitalizationType: .none, multiline: true,
                                                       autocorrect: false, smartQuotes: false, smartDashes: false))
    var input: String?

    @Parameter(title: "Input File", description: "A file given to the script as its standard input.")
    var inputFile: IntentFile?

    @Parameter(title: "Timeout",
               description: "Seconds from the start of the action until the script is stopped, from 1 to 15.",
               default: 15, inclusiveRange: (1, 15))
    var timeout: Int

    @Parameter(title: "Keep Running After Timeout",
               description: "Leave the script running after the timeout, or when the shortcut is stopped, instead of stopping it.",
               default: false)
    var keepRunning: Bool

    static var parameterSummary: some ParameterSummary {
        Summary("Run the script \(\.$path) in Linux") {
            \.$arguments
            \.$workingDirectory
            \.$input
            \.$inputFile
            \.$timeout
            \.$keepRunning
        }
    }

    func perform() async throws -> some IntentResult & ReturnsValue<CommandResultEntity> {
        let request = TermiosRunRequest()
        request.startTime = ProcessInfo.processInfo.systemUptime
        request.action = .script
        request.scriptPath = path
        request.arguments = arguments ?? []
        request.workingDirectory = workingDirectory
        request.standardInput = try standardInput(input, inputFile)
        request.timeout = Double(timeout)
        request.keepRunning = keepRunning
        return .result(value: try await runInLinux(request))
    }
}

@available(iOS 16.0, *)
struct OpenTerminalIntent: AppIntent {
    static var title: LocalizedStringResource = "Open Terminal with Command"
    static var description = IntentDescription(
        """
        Brings Termios to the front and runs the command in a new terminal session, where it can ask for \
        input and run for as long as it needs. The session stays open when the command ends. Needs \
        \"Allow Shortcuts to run commands\" in Termios: Settings > Permissions.
        """,
        categoryName: "Linux")
    static var openAppWhenRun: Bool = true

    @Parameter(title: "Command", description: "A command line or a shell script, run with sh before the prompt.",
               inputOptions: String.IntentInputOptions(capitalizationType: .none, multiline: true,
                                                       autocorrect: false, smartQuotes: false, smartDashes: false))
    var command: String

    @Parameter(title: "Working Directory",
               description: "An absolute Linux path, such as /root/src. Empty: the home directory.")
    var workingDirectory: String?

    static var parameterSummary: some ParameterSummary {
        Summary("Open a terminal running \(\.$command)") {
            \.$workingDirectory
        }
    }

    func perform() async throws -> some IntentResult {
        let request = TermiosRunRequest()
        request.command = command
        request.workingDirectory = workingDirectory
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            TermiosShortcutRunner.openTerminal(request) { error in
                if let error = error {
                    continuation.resume(throwing: TermiosIntentError(message: error.localizedDescription))
                } else {
                    continuation.resume()
                }
            }
        }
        return .result()
    }
}
