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

// A guest path as the guest names it: UTF-8 as written, not the host file
// system's representation, which may decompose accented letters. A string
// that has no UTF-8 form gives "", which no lookup finds.
static const char *guest_path(NSString *path) {
    const char *text = path.UTF8String;
    return text != NULL ? text : "";
}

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

// Starts argv (argv[0] an absolute guest path, run directly) on the main
// thread, as terminal sessions are started, as the login user, in directory
// (nil: the home directory) with the environment the block gives for the
// user's home and name. Takes ownership of the three host descriptors.
// Returns the pid, or 0 and sets *failure.
static int spawn_command(NSArray<NSString *> *argv, NSString *working_directory,
        NSArray<NSString *> *(^environment_for)(NSString *home, NSString *user), int host_fds[3],
        TermiosRunExit *ended, NSString **failure) {
    __block int pid = 0;
    __block NSString *message = nil;
    on_main(^{
        watch_exits();
        struct task *saved = current;
        // Linux may have stopped since the run was checked (a poweroff),
        // and a new task needs init: become_new_init_child refuses with
        // ESRCH once init is gone or exiting.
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
        NSString *directory = working_directory.length > 0 ? working_directory : home;
        struct statbuf info;
        if (ok && generic_statat(AT_PWD, guest_path(directory), &info, true) == 0 &&
                (info.mode & S_IFMT) == S_IFDIR) {
            // A directory that cannot be entered is an error, never a
            // silent change to /, where the command would act on the wrong
            // files.
            // O_DIRECTORY_: should a FIFO take the folder's place since the
            // check, the open fails instead of waiting for a writer.
            struct fd *dir = generic_open(guest_path(directory), O_RDONLY_ | O_DIRECTORY_, 0);
            if (!IS_ERR(dir)) {
                fs_chdir(task->fs, dir);
            } else if (working_directory.length > 0) {
                message = [NSString stringWithFormat:@"The working directory %@ cannot be opened in Linux (error %ld).",
                        directory, (long) PTR_ERR(dir)];
                ok = false;
            }
        } else if (ok && working_directory.length > 0) {
            message = [NSString stringWithFormat:@"The working directory %@ does not exist in Linux.", directory];
            ok = false;
        }
        if (!ok) {
            message = message ?: @"The standard streams could not be set up.";
            task_discard_unstarted(task);
            current = saved;
            return;
        }

        NSData *args = termios_run_pack(argv);
        NSData *environment = termios_run_pack(environment_for(home, user));
        err = do_execve(guest_path(argv[0]), argv.count, args.bytes, environment.bytes);
        if (err < 0) {
            message = [NSString stringWithFormat:@"%@ could not be started (error %d).", argv[0], err];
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
static NSError *check_unlocked_named(NSString *action) {
    __block BOOL unlocked = YES;
    on_main(^{
        unlocked = UIApplication.sharedApplication.protectedDataAvailable;
    });
    if (unlocked)
        return nil;
    NSString *detail = [action stringByAppendingString:@" from Shortcuts, phone locked"];
    if (guest_policy_request(GUEST_CAP_SHORTCUTS_LOCKED, "", detail.UTF8String) == 0)
        return nil;
    return guest_policy_safe_mode() ? termios_run_denied_error(YES) : termios_run_locked_error();
}

static NSError *check_unlocked(TermiosRunAction action) {
    return check_unlocked_named(termios_run_action_name(action));
}

// for_app: a run the app's own screen asked for on the owner's tap
// (termios_run_for_app), without the Shortcuts checks and journal lines.
static TermiosRunResult *run(TermiosRunRequest *request, bool for_app, NSError **error) {
    double timeout = 0;
    if (!termios_run_check(request, &timeout, error))
        return nil;
    if (!for_app && ((*error = check_allowed(request.action)) != nil || (*error = check_unlocked(request.action)) != nil))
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
        pid = spawn_command(termios_run_argv(request), request.workingDirectory,
                ^NSArray<NSString *> *(NSString *home, NSString *user) {
            return termios_run_environment(request, home, user, NSTimeZone.localTimeZone.name);
        }, host_fds, ended, &failure);
    }
    TermiosRunResult *result = nil;
    if (pid == 0) {
        [stdout_reader stop];
        [stderr_reader stop];
        *error = termios_run_error(TermiosRunErrorFailed, failure);
        if (!for_app)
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
            if (!for_app)
                journal_event(@"shortcuts", [NSString stringWithFormat:@"%@ cancelled, %@ after %.1f s",
                        termios_run_action_name(request.action), request.keepRunning ? @"left running" : @"stopped",
                        seconds]);
        } else if (!exited && !request.keepRunning) {
            *error = termios_run_timeout_error(timeout, termios_run_text(stdout_reader.data),
                    termios_run_text(stderr_reader.data));
            if (!for_app)
                log_run(request.action, 0, YES, seconds);
        } else {
            result = [TermiosRunResult new];
            result.standardOutput = termios_run_text(stdout_reader.data);
            result.standardError = termios_run_text(stderr_reader.data);
            result.exitStatus = exited && !ended.statusUnknown ? termios_run_exit_status(ended.status) : -1;
            result.timedOut = !exited;
            result.outputTruncated = stdout_reader.truncated || stderr_reader.truncated;
            if (!for_app)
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

// --- Queue Job ---
//
// The steps of the app-side contract in docs/JOB_SPOOL.md: find the spool,
// write incoming/.app-ID.tmp through the guest filesystem, owned by the
// spool's user with mode 0600, rename it to incoming/ID.job, and wake the
// daemon through its FIFO without blocking.

#define JOB_POINTER_LIMIT ((size_t) 64 << 10)

// The text of a guest file of at most limit bytes, or nil. current must be a
// guest task. Files with only pread, such as those under /proc, are read as
// read(2) reads them (sys_read in kernel/fs.c), from a running offset.
static NSData *read_guest(NSString *path, size_t limit) {
    struct fd *fd = generic_open(guest_path(path), O_RDONLY_ | O_NONBLOCK_, 0);
    if (IS_ERR(fd))
        return nil;
    NSMutableData *data = [NSMutableData data];
    char buffer[4096];
    ssize_t n = 0;
    while (data.length <= limit) {
        if (fd->ops->read != NULL)
            n = fd->ops->read(fd, buffer, sizeof(buffer));
        else if (fd->ops->pread != NULL)
            n = fd->ops->pread(fd, buffer, sizeof(buffer), (off_t) data.length);
        else
            n = _EINVAL;
        if (n <= 0)
            break;
        [data appendBytes:buffer length:(NSUInteger) n];
    }
    fd_close(fd);
    return n < 0 || data.length > limit ? nil : data;
}

// A live guest process running termios-jobd: the contract's check, since the
// status file outlives a daemon that was killed, and process IDs are reused
// after the app restarts.
static BOOL jobd_alive(int pid) {
    return termios_jobd_cmdline(read_guest([NSString stringWithFormat:@"/proc/%d/cmdline", pid], 64 << 10));
}

// Makes the directory path, mode 0700, unless a directory is there. New
// directories and files belong to the task's effective user (write_job).
static int make_owned_dir(NSString *path) {
    struct statbuf info;
    if (generic_statat(AT_PWD, guest_path(path), &info, false) == 0)
        return (info.mode & S_IFMT) == S_IFDIR ? 0 : _ENOTDIR;
    int err = generic_mkdirat(AT_PWD, guest_path(path), 0700);
    return err < 0 && err != _EEXIST ? err : 0;
}

// Writes data to path, a new file of mode 0600.
static int write_owned_file(NSString *path, NSData *data) {
    struct fd *fd = generic_open(guest_path(path), O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0600);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    const char *bytes = data.bytes;
    size_t left = data.length;
    int err = 0;
    while (left > 0) {
        ssize_t n = fd->ops->write != NULL ? fd->ops->write(fd, bytes, left) : _EIO;
        if (n <= 0) {
            err = n < 0 ? (int) n : _EIO;
            break;
        }
        bytes += n;
        left -= (size_t) n;
    }
    fd_close(fd);
    if (err != 0)
        generic_unlinkat(AT_PWD, guest_path(path));
    return err;
}

// One byte into the wake FIFO, never blocking: ENXIO (no daemon) and EAGAIN
// (already woken) are not errors, and anything but a FIFO is left alone.
static void wake_daemon(NSString *wake) {
    struct statbuf info;
    if (generic_statat(AT_PWD, guest_path(wake), &info, false) != 0 || (info.mode & S_IFMT) != S_IFIFO)
        return;
    struct fd *fd = generic_open(guest_path(wake), O_WRONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
    if (IS_ERR(fd))
        return;
    if (fd->ops->write != NULL)
        fd->ops->write(fd, "w", 1);
    fd_close(fd);
}

static NSString *job_errno_text(int err) {
    switch (-err) {
        case 2: return @"no such file or directory";
        case 13: return @"permission denied";
        case 17: return @"file exists";
        case 20: return @"not a directory";
        case 28: return @"no space left";
        case 30: return @"read-only file system";
    }
    return [NSString stringWithFormat:@"error %d", err];
}

// Writes the job; current must be a guest task of its own with root's
// credentials, which this may change.
static TermiosJobQueued *write_job(TermiosJobRequest *request, NSError **error) {
    int uid, gid;
    NSString *home, *user;
    inbound_default_user(&uid, &gid, &home, &user);
    if (home.length == 0 || ![home hasPrefix:@"/"])
        home = @"/root";
    NSString *base = [home stringByAppendingPathComponent:@".termios"];
    NSString *spool = [base stringByAppendingPathComponent:@"spool"];
    NSString *wake = [spool stringByAppendingPathComponent:@"wake"];
    BOOL running = NO, from_pointer = NO;
    struct statbuf info;
    NSString *pointer_path = [base stringByAppendingPathComponent:@"jobd.json"];
    NSDictionary *pointer = termios_job_pointer(read_guest(pointer_path, JOB_POINTER_LIMIT));
    // The app writes as root. A default user other than root can write their
    // own pointer, so it is followed only when it is that user's own file and
    // names that user's spool: never into a directory of another user.
    if (pointer != nil && uid != 0 &&
            (generic_statat(AT_PWD, guest_path(pointer_path), &info, false) != 0 ||
             (info.mode & S_IFMT) != S_IFREG || (int) info.uid != uid || [pointer[@"uid"] intValue] != uid))
        pointer = nil;
    // The pointer outlives the daemon (a clean stop marks it stopped, a kill
    // or the app's end leaves it as it was). Its spool is still where the
    // daemon looks when it starts again, so it is used whenever it is a
    // directory of the pointer's user.
    if (pointer != nil) {
        int pointer_uid = [pointer[@"uid"] intValue];
        NSString *pointer_spool = pointer[@"spool"];
        if (generic_statat(AT_PWD, guest_path(pointer_spool), &info, false) == 0 &&
                (info.mode & S_IFMT) == S_IFDIR && (int) info.uid == pointer_uid) {
            spool = pointer_spool;
            wake = pointer[@"wake"];
            uid = pointer_uid;
            gid = (int) info.gid;
            from_pointer = YES;
            running = jobd_alive([pointer[@"pid"] intValue]);
        }
    }
    // The writes below go by path. A user other than root could swap a
    // checked directory for a link to one of root's in between, so they are
    // made with that user's credentials: they reach only where the user can
    // write, and what they make is the user's. The task is discarded after.
    if (uid != 0) {
        current->uid = current->euid = current->suid = current->fsuid = (uid_t_) uid;
        current->gid = current->egid = current->sgid = current->fsgid = (uid_t_) gid;
        current->ngroups = 0;
    }
    // The default spool and its incoming directory may not exist before the
    // daemon first starts; the job then waits for it.
    int err = 0;
    if (!from_pointer) {
        err = make_owned_dir(base);
        if (err == 0)
            err = make_owned_dir(spool);
    }
    if (err == 0)
        err = generic_statat(AT_PWD, guest_path(spool), &info, false);
    if (err == 0 && ((info.mode & S_IFMT) != S_IFDIR || (int) info.uid != uid))
        err = _EACCES;
    if (err == 0)
        err = make_owned_dir([spool stringByAppendingPathComponent:@"incoming"]);
    if (err != 0) {
        *error = termios_run_error(TermiosRunErrorFailed, [NSString stringWithFormat:@"The job spool %@ cannot be "
                "used (%@).", spool, job_errno_text(err)]);
        return nil;
    }

    NSDate *now = NSDate.date;
    NSString *jobID = termios_job_id(now, arc4random());
    NSData *content = termios_job_content(request, jobID, now);
    if (content == nil) {
        *error = termios_run_error(TermiosRunErrorInvalid, @"The job would be larger than 64 KiB; shorten the input.");
        return nil;
    }
    NSString *incoming = [spool stringByAppendingPathComponent:@"incoming"];
    NSString *temporary = [incoming stringByAppendingPathComponent:[NSString stringWithFormat:@".%@.tmp", jobID]];
    NSString *final = [incoming stringByAppendingPathComponent:[jobID stringByAppendingString:@".job"]];
    err = write_owned_file(temporary, content);
    if (err == 0) {
        err = generic_renameat(AT_PWD, guest_path(temporary), AT_PWD, guest_path(final));
        if (err != 0)
            generic_unlinkat(AT_PWD, guest_path(temporary));
    }
    if (err != 0) {
        *error = termios_run_error(TermiosRunErrorFailed, [NSString stringWithFormat:@"The job could not be written "
                "to %@ (%@).", incoming, job_errno_text(err)]);
        return nil;
    }
    wake_daemon(wake);
    TermiosJobQueued *queued = [TermiosJobQueued new];
    queued.jobID = jobID;
    queued.daemonRunning = running;
    queued.message = termios_job_queued_message(jobID, running);
    return queued;
}

// The guest's filesystem context for write_job: an unstarted child of init,
// as file imports use (app/InboundFiles.m), discarded afterwards.
static TermiosJobQueued *write_job_as_guest(TermiosJobRequest *request, NSError **error) {
    struct task *saved = current;
    int err = linux_running() ? become_new_init_child() : _ESRCH;
    if (err < 0) {
        current = saved;
        *error = termios_run_error(TermiosRunErrorNotRunning, @"Linux is not running in Termios.");
        return nil;
    }
    struct task *task = current;
    TermiosJobQueued *queued = write_job(request, error);
    task_discard_unstarted(task);
    current = saved;
    return queued;
}

static NSError *check_jobs_allowed(void) {
    if (guest_policy_request(GUEST_CAP_SHORTCUTS_JOBS, "", "Queue Job from Shortcuts") == 0)
        return nil;
    return termios_job_denied_error(guest_policy_safe_mode());
}

// After a launch in the background for the action, Linux starts during the
// launch; wait for it within the action's time.
static BOOL wait_for_linux(double start) {
    while (!linux_running()) {
        if (NSProcessInfo.processInfo.systemUptime - start > TERMIOS_JOB_BOOT_WAIT)
            return NO;
        usleep(100000);
    }
    return YES;
}

// Every Queue Job runs on this queue, so two jobs never interleave their
// steps.
static dispatch_queue_t job_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("app.termios.queue-job", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

static TermiosJobQueued *queue_job(TermiosJobRequest *request, BOOL checked, NSError **error) {
    if (request.startTime <= 0)
        request.startTime = NSProcessInfo.processInfo.systemUptime;
    if (!termios_job_check(request, error))
        return nil;
    if (checked && ((*error = check_jobs_allowed()) != nil || (*error = check_unlocked_named(@"Queue Job")) != nil))
        return nil;
    if (!wait_for_linux(request.startTime)) {
        *error = termios_run_error(TermiosRunErrorNotRunning, @"Linux is not running in Termios.");
        return nil;
    }
    TermiosJobQueued *queued = write_job_as_guest(request, error);
    // The app's own record of what was asked: the guest's audit log can be
    // changed by any guest program. The template name was checked above.
    NSString *what = [NSString stringWithFormat:@"template %@, input %lu bytes", request.templateName ?: @"none",
            (unsigned long) [request.input lengthOfBytesUsingEncoding:NSUTF8StringEncoding]];
    journal_event(@"shortcuts", queued != nil ?
            [NSString stringWithFormat:@"queue-job %@ (%@), %@", queued.jobID, what,
                    queued.daemonRunning ? @"daemon running" : @"waiting for the daemon"] :
            [NSString stringWithFormat:@"queue-job failed (%@)", what]);
    return queued;
}

#if TARGET_OS_SIMULATOR || defined(TERMIOS_DEVICE_SELF_TEST)
void termios_self_test_queue_job(TermiosJobRequest *request, BOOL checked,
        void (^handler)(TermiosJobQueued *queued, NSError *error)) {
    dispatch_async(job_queue(), ^{
        NSError *error = nil;
        TermiosJobQueued *queued = queue_job(request, checked, &error);
        handler(queued, queued != nil ? nil : error);
    });
}
#endif

@implementation TermiosShortcutRunner

+ (void)runRequest:(TermiosRunRequest *)request
        completionHandler:(void (^)(TermiosRunResult *result, NSError *error))completionHandler {
    if (request.startTime <= 0)
        request.startTime = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        TermiosRunResult *result = run(request, false, &error);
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

void termios_run_for_app(TermiosRunRequest *request, void (^completion)(TermiosRunResult *result, NSError *error)) {
    if (request.startTime <= 0)
        request.startTime = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        TermiosRunResult *result = run(request, true, &error);
        completion(result, result != nil ? nil : error);
    });
}

TermiosRunResult *termios_run_program(NSArray<NSString *> *argv,
        NSArray<NSString *> *(^environment_for)(NSString *home, NSString *user), double seconds,
        NSUInteger output_limit, NSError **error) {
    if (argv.count == 0 || ![argv[0] hasPrefix:@"/"]) {
        *error = termios_run_error(TermiosRunErrorInvalid, @"The program is not an absolute path.");
        return nil;
    }
    if (!linux_running()) {
        *error = termios_run_error(TermiosRunErrorNotRunning, @"Linux is not running in Termios.");
        return nil;
    }
    int input = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int out[2] = {-1, -1};
    int err_fd = -1;
    if (input < 0 || pipe(out) < 0 || (err_fd = dup(out[1])) < 0) {
        int fds[] = {input, out[0], out[1], err_fd};
        for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
            if (fds[i] >= 0)
                close(fds[i]);
        }
        *error = termios_run_error(TermiosRunErrorFailed, @"The program's input and output could not be set up.");
        return nil;
    }
    fcntl(out[0], F_SETFD, FD_CLOEXEC);
    TermiosOutputCollector *reader = [[TermiosOutputCollector alloc] initWithFileDescriptor:out[0] limit:output_limit];
    [reader start];
    __block UIBackgroundTaskIdentifier background = UIBackgroundTaskInvalid;
    dispatch_async(dispatch_get_main_queue(), ^{
        background = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Termios program"
                expirationHandler:^{
            [UIApplication.sharedApplication endBackgroundTask:background];
            background = UIBackgroundTaskInvalid;
        }];
    });
    TermiosRunExit *ended = [TermiosRunExit new];
    ended.done = dispatch_semaphore_create(0);
    NSString *failure = nil;
    int host_fds[3] = {input, out[1], err_fd};
    int pid = spawn_command(argv, nil, environment_for, host_fds, ended, &failure);
    TermiosRunResult *result = nil;
    if (pid == 0) {
        [reader stop];
        *error = termios_run_error(TermiosRunErrorFailed, failure);
    } else {
        bool exited = wait_for_exit(ended, pid, seconds, nil) == RUN_EXITED;
        if (!exited) {
            send_group_signal((dword_t) pid, SIGKILL_, SIGINFO_NIL);
            wait_for_exit(ended, pid, RUN_KILL_WAIT, nil);
            forget_run(pid);
        }
        [reader waitForEndOfFile:RUN_OUTPUT_GRACE];
        [reader stop];
        result = [TermiosRunResult new];
        result.standardOutput = termios_run_text(reader.data);
        result.standardError = @"";
        result.exitStatus = exited && !ended.statusUnknown ? termios_run_exit_status(ended.status) : -1;
        result.timedOut = !exited;
        result.outputTruncated = reader.truncated;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (background != UIBackgroundTaskInvalid)
            [UIApplication.sharedApplication endBackgroundTask:background];
        background = UIBackgroundTaskInvalid;
    });
    return result;
}

@implementation TermiosShortcutRunner (QueueJob)

+ (void)queueJob:(TermiosJobRequest *)request
        completionHandler:(void (^)(TermiosJobQueued *queued, NSError *error))completionHandler {
    if (request.startTime <= 0)
        request.startTime = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(job_queue(), ^{
        NSError *error = nil;
        TermiosJobQueued *queued = queue_job(request, YES, &error);
        completionHandler(queued, queued != nil ? nil : error);
    });
}

@end

#else

void termios_run_for_app(TermiosRunRequest *request, void (^completion)(TermiosRunResult *result, NSError *error)) {
    completion(nil, termios_run_error(TermiosRunErrorFailed, @"This build of Termios cannot run commands."));
}

TermiosRunResult *termios_run_program(NSArray<NSString *> *argv,
        NSArray<NSString *> *(^environment_for)(NSString *home, NSString *user), double seconds,
        NSUInteger output_limit, NSError **error) {
    *error = termios_run_error(TermiosRunErrorFailed, @"This build of Termios cannot run programs.");
    return nil;
}

@implementation TermiosShortcutRunner (QueueJob)

+ (void)queueJob:(TermiosJobRequest *)request
        completionHandler:(void (^)(TermiosJobQueued *queued, NSError *error))completionHandler {
    completionHandler(nil, termios_run_error(TermiosRunErrorFailed, @"This build of Termios cannot queue jobs."));
}

@end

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
