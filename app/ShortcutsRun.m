// Runs guest commands for the Shortcuts actions (app/ShortcutsIntents.swift).
// A command runs as a new child of init, in a session and process group of
// its own, as the user the terminal logs in as, with its standard streams on
// host pipes that the app reads. The same steps start a terminal session
// (TerminalViewController -startSession:), minus the terminal.

#import <UIKit/UIKit.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#import "ShortcutsRun.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import "AppDelegate.h"
#import "GuestPolicy.h"
#import "InboundFiles.h"
#import "KeepAliveInternal.h"
#import "SceneDelegate.h"
#import "TerminalViewController.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/real.h"

// After the command exits, how long programs it started in the background may
// keep its output open before the app stops reading.
#define RUN_OUTPUT_GRACE 1.0
// After SIGKILL at the timeout, how long to wait for the exit. This, the
// output grace and the notification wait below fit in
// TERMIOS_RUN_STOP_RESERVE.
#define RUN_KILL_WAIT 1.0
// Open Terminal with Command: how long to wait for the terminal window after
// the app was launched for the action.
#define TERMINAL_WAIT 10.0
// While waiting for the exit, how often to look whether the process is gone
// without a notification, and how long a notification may then still take.
#define RUN_POLL 0.1
#define RUN_NOTIFICATION_WAIT 0.5

@interface TermiosRunExit : NSObject
@property dispatch_semaphore_t done;
@property int status;
// The status could not be read: the process ended without the exit hook
// (the forced end of a group with stuck threads) and was reaped at once.
@property BOOL statusUnknown;
@end

@implementation TermiosRunExit
@end

// Commands that are running, by pid; main thread only.
static NSMutableDictionary<NSNumber *, TermiosRunExit *> *running;

static void watch_exits(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        running = [NSMutableDictionary dictionary];
        [NSNotificationCenter.defaultCenter addObserverForName:ProcessExitedNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *notification) {
            NSNumber *pid = notification.userInfo[@"pid"];
            TermiosRunExit *ended = pid != nil ? running[pid] : nil;
            if (ended == nil)
                return;
            [running removeObjectForKey:pid];
            ended.status = [notification.userInfo[@"code"] intValue];
            dispatch_semaphore_signal(ended.done);
        }];
    });
}

static void on_main(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

// Whether the process has ended: no longer in the pid table, or a zombie
// that init has not reaped yet, whose wait status then goes to *status.
static bool process_ended(int pid, int *status, bool *known) {
    lock(&pids_lock);
    struct task *task = pid_get_task_zombie((dword_t) pid);
    bool ended = task == NULL || task->zombie;
    *known = false;
    if (task != NULL && task->zombie) {
        *status = (int) (task->group != NULL && task->group->doing_group_exit ?
                task->group->group_exit_code : task->exit_code);
        *known = true;
    }
    unlock(&pids_lock);
    return ended;
}

static void forget_run(int pid) {
    dispatch_async(dispatch_get_main_queue(), ^{
        [running removeObjectForKey:@(pid)];
    });
}

enum run_wait { RUN_EXITED, RUN_TIMED_OUT, RUN_CANCELLED };

// Waits up to seconds for the process to end, or until the request is
// cancelled (request may be nil). The exit hook reports the end of a process
// (ProcessExitedNotification, with its status); a process that ends without
// it is noticed by looking at the pid table.
static enum run_wait wait_for_exit(TermiosRunExit *ended, int pid, double seconds, TermiosRunRequest *request) {
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:seconds];
    for (;;) {
        if (request.cancelled)
            return RUN_CANCELLED;
        double left = deadline.timeIntervalSinceNow;
        if (left <= 0)
            return RUN_TIMED_OUT;
        double slice = left < RUN_POLL ? left : RUN_POLL;
        if (dispatch_semaphore_wait(ended.done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (slice * NSEC_PER_SEC))) == 0)
            return RUN_EXITED;
        int status = 0;
        bool known = false;
        if (!process_ended(pid, &status, &known))
            continue;
        // The notification goes through the main queue and may be on its way.
        if (dispatch_semaphore_wait(ended.done,
                dispatch_time(DISPATCH_TIME_NOW, (int64_t) (RUN_NOTIFICATION_WAIT * NSEC_PER_SEC))) == 0)
            return RUN_EXITED;
        forget_run(pid);
        ended.status = status;
        ended.statusUnknown = !known;
        return RUN_EXITED;
    }
}

static bool linux_running(void) {
    lock(&pids_lock);
    bool running_now = pid_get_task(1) != NULL;
    unlock(&pids_lock);
    return running_now;
}

// A guest descriptor for a host one; the guest owns it from then on.
static struct fd *guest_fd_for_host(int host_fd) {
    struct fd *fd = adhoc_fd_create(&realfs_fdops);
    if (fd == NULL)
        return NULL;
    fd->real_fd = host_fd;
    fd->dir = NULL;
    struct stat st;
    if (fstat(host_fd, &st) == 0) {
        fd->stat.mode = st.st_mode;
        fd->stat.rdev = dev_fake_from_real(st.st_rdev);
        fd->stat.inode = st.st_ino;
        fd->stat.size = st.st_size;
    }
    return fd;
}

// Standard input: the data in an unlinked temporary file, or /dev/null.
static int input_descriptor(NSData *data) {
    if (data.length == 0)
        return open("/dev/null", O_RDONLY | O_CLOEXEC);
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [@"shortcut-input-" stringByAppendingString:NSUUID.UUID.UUIDString]];
    int fd = open(path.fileSystemRepresentation, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    unlink(path.fileSystemRepresentation);
    const char *bytes = data.bytes;
    for (NSUInteger done = 0; done < data.length;) {
        ssize_t n = write(fd, bytes + done, data.length - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            return -1;
        }
        done += (NSUInteger) n;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

// Starts the command on the main thread, as terminal sessions are started.
// Takes ownership of the three host descriptors. Returns the pid, or 0 and
// sets *failure.
static int spawn_command(TermiosRunRequest *request, int host_fds[3], TermiosRunExit *ended, NSString **failure) {
    __block int pid = 0;
    __block NSString *message = nil;
    on_main(^{
        watch_exits();
        struct task *saved = current;
        // Linux may have stopped since the run was checked (a poweroff),
        // and a new task needs init. This narrows the window; it does not
        // close it, which needs become_new_init_child to fail instead of
        // asserting when init is gone.
        int err = linux_running() ? become_new_init_child() : _ESRCH;
        if (err < 0) {
            current = saved;
            for (int i = 0; i < 3; i++)
                close(host_fds[i]);
            message = [NSString stringWithFormat:@"Linux could not start a process (error %d).", err];
            return;
        }
        struct task *task = current;
        int uid, gid;
        NSString *home, *user;
        inbound_default_user(&uid, &gid, &home, &user);
        task->uid = task->euid = task->suid = (uid_t_) uid;
        task->gid = task->egid = task->sgid = (uid_t_) gid;
        task->ngroups = 0;

        bool ok = true;
        for (int i = 0; i < 3; i++) {
            struct fd *fd = ok ? guest_fd_for_host(host_fds[i]) : NULL;
            if (fd == NULL) {
                close(host_fds[i]);
                ok = false;
            } else if (f_install(fd, 0) != i) {
                ok = false; // f_install closed it
            }
        }
        NSString *directory = request.workingDirectory.length > 0 ? request.workingDirectory : home;
        struct statbuf info;
        if (ok && generic_statat(AT_PWD, directory.fileSystemRepresentation, &info, true) == 0 &&
                (info.mode & S_IFMT) == S_IFDIR) {
            // A directory that cannot be entered is an error, never a
            // silent change to /, where the command would act on the wrong
            // files.
            struct fd *dir = generic_open(directory.fileSystemRepresentation, O_RDONLY_, 0);
            if (!IS_ERR(dir)) {
                fs_chdir(task->fs, dir);
            } else if (request.workingDirectory.length > 0) {
                message = [NSString stringWithFormat:@"The working directory %@ cannot be opened in Linux (error %ld).",
                        directory, (long) PTR_ERR(dir)];
                ok = false;
            }
        } else if (ok && request.workingDirectory.length > 0) {
            message = [NSString stringWithFormat:@"The working directory %@ does not exist in Linux.", directory];
            ok = false;
        }
        if (!ok) {
            message = message ?: @"The standard streams could not be set up.";
            task_discard_unstarted(task);
            current = saved;
            return;
        }

        NSArray<NSString *> *argv = termios_run_argv(request);
        NSData *args = termios_run_pack(argv);
        NSData *environment = termios_run_pack(termios_run_environment(request, home, user,
                NSTimeZone.localTimeZone.name));
        err = do_execve(argv[0].fileSystemRepresentation, argv.count, args.bytes, environment.bytes);
        if (err < 0) {
            message = [NSString stringWithFormat:@"/bin/sh could not be started (error %d).", err];
            task_discard_unstarted(task);
            current = saved;
            return;
        }
        int started = task->pid;
        running[@(started)] = ended;
        err = task_start(task);
        if (err < 0) {
            [running removeObjectForKey:@(started)];
            task_discard_unstarted(task);
            message = [NSString stringWithFormat:@"Linux could not start the command (error %d).", err];
        } else {
            pid = started;
        }
        current = saved;
    });
    if (pid == 0)
        *failure = message ?: @"The command could not be started.";
    return pid;
}

static void log_run(TermiosRunAction action, NSInteger status, BOOL timed_out, double seconds) {
    journal_event(@"shortcuts", termios_run_event(action, status, timed_out, seconds));
}

// The shortcuts.run capability, asked from a thread that is not a guest
// thread: it is off or always, so there is never a prompt.
static NSError *check_allowed(TermiosRunAction action) {
    NSString *detail = [termios_run_action_name(action) stringByAppendingString:@" from Shortcuts"];
    if (guest_policy_request(GUEST_CAP_SHORTCUTS_RUN, "", detail.UTF8String) == 0)
        return nil;
    return termios_run_denied_error(guest_policy_safe_mode());
}

// A run while the phone is locked also needs shortcuts.locked (see the
// note on authenticationPolicy in app/ShortcutsIntents.swift). Locked means
// that the app's protected data is unavailable, which iOS makes so a few
// seconds after the phone locks.
static NSError *check_unlocked(TermiosRunAction action) {
    __block BOOL unlocked = YES;
    on_main(^{
        unlocked = UIApplication.sharedApplication.protectedDataAvailable;
    });
    if (unlocked)
        return nil;
    NSString *detail = [termios_run_action_name(action) stringByAppendingString:@" from Shortcuts, phone locked"];
    if (guest_policy_request(GUEST_CAP_SHORTCUTS_LOCKED, "", detail.UTF8String) == 0)
        return nil;
    return guest_policy_safe_mode() ? termios_run_denied_error(YES) : termios_run_locked_error();
}

static TermiosRunResult *run(TermiosRunRequest *request, NSError **error) {
    double timeout = 0;
    if (!termios_run_check(request, &timeout, error))
        return nil;
    if ((*error = check_allowed(request.action)) != nil || (*error = check_unlocked(request.action)) != nil)
        return nil;
    if (!linux_running()) {
        *error = termios_run_error(TermiosRunErrorNotRunning, @"Linux is not running in Termios.");
        return nil;
    }

    int input = input_descriptor(request.standardInput);
    int out[2] = {-1, -1}, err[2] = {-1, -1};
    if (input < 0 || pipe(out) < 0 || pipe(err) < 0) {
        int fds[] = {input, out[0], out[1], err[0], err[1]};
        for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
            if (fds[i] >= 0)
                close(fds[i]);
        }
        *error = termios_run_error(TermiosRunErrorFailed, @"The command's input and output could not be set up.");
        return nil;
    }
    fcntl(out[0], F_SETFD, FD_CLOEXEC);
    fcntl(err[0], F_SETFD, FD_CLOEXEC);
    TermiosOutputCollector *stdout_reader = [[TermiosOutputCollector alloc] initWithFileDescriptor:out[0]
            limit:TERMIOS_RUN_OUTPUT_LIMIT];
    TermiosOutputCollector *stderr_reader = [[TermiosOutputCollector alloc] initWithFileDescriptor:err[0]
            limit:TERMIOS_RUN_OUTPUT_LIMIT];
    [stdout_reader start];
    [stderr_reader start];

    // iOS may suspend the app as soon as the intent's own time is up; the
    // run ends before that, so this only covers the last moments. Never
    // waits for the main thread, whose delays count against the time limit.
    __block UIBackgroundTaskIdentifier background = UIBackgroundTaskInvalid;
    dispatch_async(dispatch_get_main_queue(), ^{
        background = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Shortcuts command"
                expirationHandler:^{
            [UIApplication.sharedApplication endBackgroundTask:background];
            background = UIBackgroundTaskInvalid;
        }];
    });

    TermiosRunExit *ended = [TermiosRunExit new];
    ended.done = dispatch_semaphore_create(0);
    NSString *failure = nil;
    int host_fds[3] = {input, out[1], err[1]};
    NSDate *start = NSDate.date;
    int pid = 0;
    if (request.cancelled) {
        for (int i = 0; i < 3; i++)
            close(host_fds[i]);
        failure = @"The shortcut was stopped before the command started.";
    } else if (termios_run_wait_seconds(timeout, NSProcessInfo.processInfo.systemUptime - request.startTime) <= 0) {
        for (int i = 0; i < 3; i++)
            close(host_fds[i]);
        failure = @"Termios could not start the command within the time iOS gives an action. Run the shortcut again.";
    } else {
        pid = spawn_command(request, host_fds, ended, &failure);
    }
    TermiosRunResult *result = nil;
    if (pid == 0) {
        [stdout_reader stop];
        [stderr_reader stop];
        *error = termios_run_error(TermiosRunErrorFailed, failure);
        log_run(request.action, -1, NO, 0);
    } else {
        enum run_wait waited = wait_for_exit(ended, pid,
                termios_run_wait_seconds(timeout, NSProcessInfo.processInfo.systemUptime - request.startTime), request);
        bool exited = waited == RUN_EXITED;
        bool cancelled = waited == RUN_CANCELLED;
        if (!exited && !request.keepRunning) {
            // The whole process group: the command and what it started,
            // unless a program moved itself into a group of its own.
            send_group_signal((dword_t) pid, SIGKILL_, SIGINFO_NIL);
            wait_for_exit(ended, pid, RUN_KILL_WAIT, nil);
        }
        double seconds = -start.timeIntervalSinceNow;
        if (exited || !request.keepRunning) {
            [stdout_reader waitForEndOfFile:RUN_OUTPUT_GRACE];
            [stderr_reader waitForEndOfFile:0.1];
        }
        // With keepRunning the result holds what came so far. The readers
        // stop here in every case, so no run leaves threads behind; a
        // command left running gets EPIPE (or SIGPIPE) when it writes to
        // its standard output or error afterwards.
        [stdout_reader stop];
        [stderr_reader stop];
        if (cancelled) {
            *error = termios_run_error(TermiosRunErrorCancelled, request.keepRunning ?
                    @"The shortcut was stopped; the command was left running." :
                    @"The shortcut was stopped, and so was the command.");
            journal_event(@"shortcuts", [NSString stringWithFormat:@"%@ cancelled, %@ after %.1f s",
                    termios_run_action_name(request.action), request.keepRunning ? @"left running" : @"stopped",
                    seconds]);
        } else if (!exited && !request.keepRunning) {
            *error = termios_run_timeout_error(timeout, termios_run_text(stdout_reader.data),
                    termios_run_text(stderr_reader.data));
            log_run(request.action, 0, YES, seconds);
        } else {
            result = [TermiosRunResult new];
            result.standardOutput = termios_run_text(stdout_reader.data);
            result.standardError = termios_run_text(stderr_reader.data);
            result.exitStatus = exited && !ended.statusUnknown ? termios_run_exit_status(ended.status) : -1;
            result.timedOut = !exited;
            result.outputTruncated = stdout_reader.truncated || stderr_reader.truncated;
            log_run(request.action, result.exitStatus, !exited, seconds);
        }
        if (!exited)
            forget_run(pid);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (background != UIBackgroundTaskInvalid)
            [UIApplication.sharedApplication endBackgroundTask:background];
        background = UIBackgroundTaskInvalid;
    });
    return result;
}

// Waits on the main queue, without blocking it, for the terminal window,
// which a launch for the action connects shortly after the app starts.
static void with_terminal(NSDate *deadline, void (^handler)(TerminalViewController *controller)) {
    TerminalViewController *controller = currentTerminalViewController;
    if (controller != nil && controller.viewIfLoaded.window != nil) {
        handler(controller);
        return;
    }
    if (deadline.timeIntervalSinceNow <= 0) {
        handler(nil);
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (NSEC_PER_SEC / 5)), dispatch_get_main_queue(), ^{
        with_terminal(deadline, handler);
    });
}

@implementation TermiosShortcutRunner

+ (void)runRequest:(TermiosRunRequest *)request
        completionHandler:(void (^)(TermiosRunResult *result, NSError *error))completionHandler {
    if (request.startTime <= 0)
        request.startTime = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        TermiosRunResult *result = run(request, &error);
        completionHandler(result, result != nil ? nil : error);
    });
}

+ (void)openTerminalWithRequest:(TermiosRunRequest *)request completionHandler:(void (^)(NSError *error))completionHandler {
    request.action = TermiosRunActionTerminal;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        if (!termios_run_check(request, NULL, &error) || (error = check_allowed(request.action)) != nil) {
            completionHandler(error);
            return;
        }
        if (!linux_running()) {
            completionHandler(termios_run_error(TermiosRunErrorNotRunning, @"Linux is not running in Termios."));
            return;
        }
        NSString *command = request.command, *directory = request.workingDirectory;
        dispatch_async(dispatch_get_main_queue(), ^{
            with_terminal([NSDate dateWithTimeIntervalSinceNow:TERMINAL_WAIT], ^(TerminalViewController *controller) {
                BOOL opened = [controller openSessionRunningCommand:command
                        inDirectory:directory.length > 0 ? directory : nil];
                log_run(TermiosRunActionTerminal, opened ? 0 : 1, NO, 0);
                completionHandler(opened ? nil : termios_run_error(TermiosRunErrorFailed, controller == nil ?
                        @"The Termios window did not appear." :
                        @"Termios could not open a new session; a window holds up to nine, so close one first."));
            });
        });
    });
}

@end

#else

@implementation TermiosShortcutRunner

+ (void)runRequest:(TermiosRunRequest *)request
        completionHandler:(void (^)(TermiosRunResult *result, NSError *error))completionHandler {
    completionHandler(nil, termios_run_error(TermiosRunErrorFailed, @"This build of Termios cannot run commands."));
}

+ (void)openTerminalWithRequest:(TermiosRunRequest *)request completionHandler:(void (^)(NSError *error))completionHandler {
    completionHandler(termios_run_error(TermiosRunErrorFailed, @"This build of Termios cannot run commands."));
}

@end

#endif
