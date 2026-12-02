#ifndef SHORTCUTS_RUN_H
#define SHORTCUTS_RUN_H
// Linux commands started from the Shortcuts app: the Run Command, Run Script
// File and Open Terminal with Command actions (app/ShortcutsIntents.swift,
// which only declares them) call TermiosShortcutRunner. See docs/SHORTCUTS.md.
//
// A command arrives as data from another app. It is never given to a host
// shell and never becomes part of a host path: it is one argument of the
// guest's /bin/sh, or the text of a file the guest shell runs. Every run
// needs the shortcuts.run capability of the guest permission policy, which
// is off until the user turns it on, and is recorded in the activity list and
// in the session journal's events.log (action, exit status, duration; never
// the command or its output).

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

// iOS gives an app intent running in the background 30 seconds
// (documentation of LongRunningIntent in the App Intents framework) and ends
// the whole app, with every terminal session, when one takes longer. A run
// therefore answers within TERMIOS_RUN_TIME_LIMIT seconds of the moment the
// action started (perform() was entered), a boot or a busy main thread
// before the start included: the timeout counts from then, and
// TERMIOS_RUN_STOP_RESERVE seconds stay for stopping the command and
// collecting its output.
#define TERMIOS_RUN_TIME_LIMIT 20
#define TERMIOS_RUN_STOP_RESERVE 5
#define TERMIOS_RUN_DEFAULT_TIMEOUT 15
#define TERMIOS_RUN_MAX_TIMEOUT 15
// Standard output and standard error are each kept up to this many bytes;
// the rest is read and dropped so the command never blocks on a full pipe.
#define TERMIOS_RUN_OUTPUT_LIMIT ((NSUInteger) 1 << 20)
// Command text, and standard input given as text or a file.
#define TERMIOS_RUN_COMMAND_LIMIT ((NSUInteger) 64 << 10)
#define TERMIOS_RUN_INPUT_LIMIT ((NSUInteger) 16 << 20)
// Arguments of Run Script File.
#define TERMIOS_RUN_ARGUMENTS_LIMIT 256

typedef NS_ENUM(NSInteger, TermiosRunAction) {
    TermiosRunActionCommand,  // Run Command: /bin/sh -c COMMAND
    TermiosRunActionScript,   // Run Script File: the file, or sh FILE when it is not executable
    TermiosRunActionTerminal, // Open Terminal with Command: a new visible session
};

extern NSErrorDomain const TermiosRunErrorDomain;
typedef NS_ERROR_ENUM(TermiosRunErrorDomain, TermiosRunError) {
    TermiosRunErrorNotAllowed = 1, // shortcuts.run is off, safe mode is on, or the phone is locked
    TermiosRunErrorInvalid,        // a parameter cannot be used
    TermiosRunErrorNotRunning,     // Linux is not running
    TermiosRunErrorTimedOut,       // stopped after the timeout
    TermiosRunErrorFailed,         // the command could not be started
    TermiosRunErrorCancelled,      // the shortcut was stopped
};

@interface TermiosRunRequest : NSObject
@property (nonatomic) TermiosRunAction action;
// The command line or script text (Run Command, Open Terminal with Command).
@property (nonatomic, copy, nullable) NSString *command;
// An absolute guest path (Run Script File) and its arguments.
@property (nonatomic, copy, nullable) NSString *scriptPath;
@property (nonatomic, copy) NSArray<NSString *> *arguments;
// An absolute guest path; nil: the home directory.
@property (nonatomic, copy, nullable) NSString *workingDirectory;
// Standard input; nil: empty.
@property (nonatomic, copy, nullable) NSData *standardInput;
// Seconds; 0: TERMIOS_RUN_DEFAULT_TIMEOUT. Counted from startTime.
@property (nonatomic) double timeout;
// When the action started, in NSProcessInfo.systemUptime seconds; 0: when
// the runner received the request.
@property (nonatomic) double startTime;
// After the timeout, leave the command running instead of stopping it.
// Also when the shortcut is stopped.
@property (nonatomic) BOOL keepRunning;
// The shortcut was stopped: the runner stops the command (unless
// keepRunning) and fails the run. Safe from any thread.
- (void)cancel;
@property (readonly) BOOL cancelled;
@end

@interface TermiosRunResult : NSObject
@property (nonatomic, copy) NSString *standardOutput;
@property (nonatomic, copy) NSString *standardError;
// The exit status, 128 + N after signal N, or -1 while it still runs
// (keepRunning after the timeout) or when the status could not be read.
@property (nonatomic) NSInteger exitStatus;
@property (nonatomic) BOOL timedOut;
// Output beyond TERMIOS_RUN_OUTPUT_LIMIT was dropped.
@property (nonatomic) BOOL outputTruncated;
@end

@interface TermiosShortcutRunner : NSObject
// Whether Run Command and Run Script File may run while the phone is locked:
// the shortcuts.locked capability, off by default. Asks nothing.
@property (class, readonly) BOOL allowsRunsWhileLocked;
// Runs the command without a terminal and calls the handler on another
// queue once it exits, or after the timeout.
+ (void)runRequest:(TermiosRunRequest *)request
        completionHandler:(void (^)(TermiosRunResult *_Nullable result, NSError *_Nullable error))completionHandler
        NS_SWIFT_NAME(run(_:completionHandler:));
// Opens a terminal session that runs the command first (main thread work;
// the app must be in the foreground).
+ (void)openTerminalWithRequest:(TermiosRunRequest *)request
        completionHandler:(void (^)(NSError *_Nullable error))completionHandler
        NS_SWIFT_NAME(openTerminal(_:completionHandler:));
@end

// --- Pure helpers (app/ShortcutsRunPure.m), tested off device by
// tests/guest-commands/unit.m ---

NSError *termios_run_error(TermiosRunError code, NSString *message);
// Checks the request and sets *timeout to the timeout to use; NO and *error
// when it cannot run.
BOOL termios_run_check(TermiosRunRequest *request, double *_Nullable timeout, NSError *_Nullable *_Nullable error);
// Input File is checked by its size before it is read, so that a large file
// never comes into memory: nil when bytes is within TERMIOS_RUN_INPUT_LIMIT,
// else the error. A negative size (unknown) passes; the caller then reads at
// most termios_run_input_limit() + 1 bytes and checks what it got.
NSError *_Nullable termios_run_input_size_error(long long bytes);
NSUInteger termios_run_input_limit(void);
// The guest argv of a checked Run Command or Run Script File request.
NSArray<NSString *> *termios_run_argv(TermiosRunRequest *request);
// The environment: the user's home and name, PATH, LANG, TERM=dumb, TZ when
// zone is a usable name, and TERMIOS_SHORTCUT_ACTION.
NSArray<NSString *> *termios_run_environment(TermiosRunRequest *request, NSString *home, NSString *user,
        NSString *_Nullable zone);
// NUL-terminated strings followed by one more NUL, the layout do_execve takes.
NSData *termios_run_pack(NSArray<NSString *> *strings);
// How long to wait for the command to exit, elapsed seconds after the action
// started: what is left of the timeout, and never so long that stopping the
// command afterwards could pass TERMIOS_RUN_TIME_LIMIT. 0: stop it now (or
// do not start it).
double termios_run_wait_seconds(double timeout, double elapsed);
// A wait status as a shell reports it: the exit code, or 128 + the signal.
NSInteger termios_run_exit_status(int wait_status);
// UTF-8 text from bytes; invalid sequences become U+FFFD.
NSString *termios_run_text(NSData *data);
// The error for a denied run: off, or safe mode.
NSError *termios_run_denied_error(BOOL safe_mode);
// The error for a run refused because the phone is locked.
NSError *termios_run_locked_error(void);
// The error after the timeout, ending with the last lines of what the
// command wrote before it was stopped (at most TERMIOS_RUN_TIMEOUT_TAIL
// characters of each stream).
#define TERMIOS_RUN_TIMEOUT_TAIL 2000
NSError *termios_run_timeout_error(double seconds, NSString *_Nullable output, NSString *_Nullable errors);
// Which exits ProcessExitedNotification reports (app/AppDelegate.m): the end
// of a whole process, that is of its last thread, named by the pid of the
// process (its thread group's leader), when the process is init or a child
// of init. The last thread need not be the leader: Go, Java and other
// threaded programs often end the process on another thread. parent_pid and
// grandparent_pid are the pids of the leader's parent and of that parent's
// parent, 0 when there is none. Returns the pid to report, or 0. Inline, so
// that every target with app/AppDelegate.m has it.
static inline int termios_exit_report_pid(int leader_pid, int parent_pid, int grandparent_pid) {
    if (leader_pid <= 0)
        return 0;
    return parent_pid == 0 || grandparent_pid == 0 ? leader_pid : 0;
}
// A line for events.log: action, status and duration only.
NSString *termios_run_event(TermiosRunAction action, NSInteger status, BOOL timed_out, double seconds);
NSString *termios_run_action_name(TermiosRunAction action);

// Reads a host file descriptor on its own thread until end of file or stop,
// keeping the first limit bytes. Owns the descriptor and closes it.
@interface TermiosOutputCollector : NSObject
- (instancetype)initWithFileDescriptor:(int)fd limit:(NSUInteger)limit;
- (void)start;
// Waits for end of file; NO when it did not come within seconds.
- (BOOL)waitForEndOfFile:(double)seconds;
// Stops reading (also before end of file) and waits for the reader.
- (void)stop;
@property (readonly) NSData *data;
@property (readonly) BOOL truncated;
@end

NS_ASSUME_NONNULL_END

#endif
