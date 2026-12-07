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

// For the app's own screens (the sessions screen, SessionsDashboard.m): runs
// a command as Run Command does, on the owner's tap, so without the
// shortcuts.run and lock checks and without a journal line. completion runs
// on another queue.
void termios_run_for_app(TermiosRunRequest *request,
        void (^completion)(TermiosRunResult *_Nullable result, NSError *_Nullable error));

// For the Inbox hook (app/InboxHook.m): runs argv[0], an absolute guest
// path, directly (no shell; argv is the argument vector as given) without a
// terminal, as the user the terminal logs in as, in that user's home
// directory, with the environment environment_for gives for the user's home
// and name. Standard input is /dev/null; standard output and error share one
// pipe, of which the first output_limit bytes are kept. After seconds the
// process group is stopped with SIGKILL (timedOut). Blocks the calling
// thread, which must not be the main thread. The result's standardOutput
// holds both streams.
TermiosRunResult *_Nullable termios_run_program(NSArray<NSString *> *argv,
        NSArray<NSString *> *(^environment_for)(NSString *home, NSString *user), double seconds,
        NSUInteger output_limit, NSError *_Nullable *_Nullable error);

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

// --- Queue Job (docs/JOB_SPOOL.md, section "App-side contract") ---
//
// The action writes a job file into the spool of termios jobd and returns
// its ID without waiting for the job. The job names a template the guest user
// defined (~/.termios/jobs.d/NAME.json); the action never carries a command.
// It needs the shortcuts.jobs capability, off until the user turns it on.

// The job file's limit (MAX_JOB_BYTES in tools/guest/termios-jobd), and the
// input text's limit within it.
#define TERMIOS_JOB_FILE_LIMIT ((NSUInteger) 64 << 10)
#define TERMIOS_JOB_INPUT_LIMIT ((NSUInteger) 60 << 10)
// How long the action waits for Linux after a launch in the background.
#define TERMIOS_JOB_BOOT_WAIT 15.0

typedef NS_ENUM(NSInteger, TermiosJobNotify) {
    TermiosJobNotifyNever,
    TermiosJobNotifyFailure,
    TermiosJobNotifyAlways,
};

@interface TermiosJobRequest : NSObject
// A template name: up to 40 letters, digits, - and _, starting with a letter or digit.
@property (nonatomic, copy, nullable) NSString *templateName;
// Text given to the job (TERMIOS_JOB_INPUT, and standard input unless the
// template sets one).
@property (nonatomic, copy, nullable) NSString *input;
@property (nonatomic, copy, nullable) NSString *idempotencyKey;
@property (nonatomic) TermiosJobNotify notify;
// KIND:NAME as the contract describes; nil: intent:Queue Job.
@property (nonatomic, copy, nullable) NSString *origin;
// When the action started, in NSProcessInfo.systemUptime seconds.
@property (nonatomic) double startTime;
@end

@interface TermiosJobQueued : NSObject
@property (nonatomic, copy) NSString *jobID;
// A daemon was running on the spool when the job was written; otherwise the
// job waits until termios jobd starts.
@property (nonatomic) BOOL daemonRunning;
// One sentence for the user: queued, and whether it waits for the daemon.
@property (nonatomic, copy) NSString *message;
@end

@interface TermiosShortcutRunner (QueueJob)
// Writes the job and calls the handler on another queue.
+ (void)queueJob:(TermiosJobRequest *)request
        completionHandler:(void (^)(TermiosJobQueued *_Nullable queued, NSError *_Nullable error))completionHandler
        NS_SWIFT_NAME(queueJob(_:completionHandler:));
@end

#if TARGET_OS_SIMULATOR || defined(TERMIOS_DEVICE_SELF_TEST)
// The app's self-test mode (app/SelfTest.m) queues jobs the way the action
// does. With checked NO it skips the shortcuts.jobs and locked-phone checks,
// which no unattended run can raise, and exercises only the writing of the
// job; self-test builds only.
void termios_self_test_queue_job(TermiosJobRequest *request, BOOL checked,
        void (^handler)(TermiosJobQueued *_Nullable queued, NSError *_Nullable error));
#endif

// Pure helpers for Queue Job (app/ShortcutsRunPure.m).
BOOL termios_job_check(TermiosJobRequest *request, NSError *_Nullable *_Nullable error);
// app-YYYYMMDDTHHMMSSZ-XXXXXXXX: UTC time and eight hexadecimal digits.
NSString *termios_job_id(NSDate *date, uint32_t random);
NSString *termios_job_notify_name(TermiosJobNotify notify);
// The job file's content for a checked request, or nil when it would exceed
// TERMIOS_JOB_FILE_LIMIT.
NSData *_Nullable termios_job_content(TermiosJobRequest *request, NSString *jobID, NSDate *date);
// What the daemon's status file (~/.termios/jobd.json) says, when it is a
// termios-jobd-status/1 record with an absolute spool and wake path: keys
// pid, uid (NSNumber), spool and wake (NSString). nil otherwise.
NSDictionary *_Nullable termios_job_pointer(NSData *_Nullable data);
// Whether a /proc/PID/cmdline (NUL-separated arguments) is a termios-jobd's:
// the contract's check, a command line containing "termios-jobd", as the
// daemon's python3 -I /usr/local/bin/termios-jobd ... has.
BOOL termios_jobd_cmdline(NSData *_Nullable cmdline);
// The message of a queued job.
NSString *termios_job_queued_message(NSString *jobID, BOOL daemon_running);
// The error for a refused Queue Job: off, or safe mode.
NSError *termios_job_denied_error(BOOL safe_mode);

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
