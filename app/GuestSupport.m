// Shared helpers for the built-in guest commands (see GuestCommandsSupport.h).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#include <pthread.h>
#include <poll.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "fs/stat.h"
#include "fs/path.h"
#include "fs/real.h"
#include "GuestRegularFile.h"
#include "kernel/native_offload.h"

#define GUEST_IO_CHUNK 65536
#define GUEST_WAIT_SLICE 0.1

// The calling guest task's cancellation token while a command runs.
static __thread struct native_cancel *cancel_token;







bool guest_cancelled(void) {
    return cancel_token != NULL && native_cancel_signal(cancel_token) != 0;
}

int guest_run_cancellable(int (*handler)(int, char **, int, int, int), int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd) {
    struct native_cancel token;
    bool cancellable = native_cancel_begin(current, &token);
    cancel_token = cancellable ? &token : NULL;
    int status = handler(argc, argv, stdin_fd, stdout_fd, stderr_fd);
    cancel_token = NULL;
    int signo = cancellable ? native_cancel_finish(current, &token) : 0;
    return signo != 0 ? 128 + signo : status;
}

bool guest_wait(dispatch_semaphore_t semaphore, double seconds) {
    double waited = 0;
    for (;;) {
        double slice = seconds > 0 && seconds - waited < GUEST_WAIT_SLICE ? seconds - waited : GUEST_WAIT_SLICE;
        if (dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (slice * NSEC_PER_SEC))) == 0)
            return true;
        waited += slice;
        if (guest_cancelled() || (seconds > 0 && waited >= seconds))
            return false;
    }
}


int guest_open_url(NSURL *url, double seconds) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL opened = NO;
    dispatch_async(dispatch_get_main_queue(), ^{
        [UIApplication.sharedApplication openURL:url options:@{} completionHandler:^(BOOL success) {
            opened = success;
            dispatch_semaphore_signal(done);
        }];
    });
    if (!guest_wait(done, seconds))
        return GUEST_EXIT_TIMEOUT;
    return opened ? 0 : 1;
}


bool guest_stdout_is_terminal(void) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, 1);
    if (fd != NULL)
        fd_retain(fd);
    unlock(&current->files->lock);
    if (fd == NULL)
        return false;
    struct statbuf stat;
    bool terminal = fd->mount != NULL && fd->mount->fs->fstat != NULL && fd->mount->fs->fstat(fd, &stat) == 0 &&
            (stat.mode & S_IFMT) == S_IFCHR;
    fd_close(fd);
    return terminal;
}


bool guest_stdout_reader_gone(void) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, 1);
    if (fd != NULL)
        fd_retain(fd);
    unlock(&current->files->lock);
    if (fd == NULL)
        return false;
    bool gone = false;
    struct stat info;
    // For a host's pipe with no reader left, polling the write end reports
    // POLLHUP on Darwin (POLLERR on Linux).
    if (fd_pipe(fd) != NULL) {
        gone = pipe_readers_gone(fd);
    } else if (fd->ops == &realfs_fdops && fd->real_fd >= 0 && fstat(fd->real_fd, &info) == 0 && S_ISFIFO(info.st_mode)) {
        struct pollfd ready = {.fd = fd->real_fd, .events = POLLOUT};
        gone = poll(&ready, 1, 0) == 1 && (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
    }
    fd_close(fd);
    return gone;
}

// A guest signal never interrupts a host write (it only marks the command
// cancelled), so a plain blocking write to a reader that stopped reading
// would hold the guest thread for good, Ctrl-C and kill included.
bool guest_print_data(int fd, NSData *data) {
    return guest_write_reply(fd, data.bytes, data.length, ^bool { return guest_cancelled(); });
}

void guest_print_json(int fd, NSDictionary *object) {
    // A line of up to GUEST_PENDING_CHUNK bytes is one write, so short lines
    // from different threads do not interleave.
    guest_print_data(fd, guest_json_line(object));
}

int guest_printf(int fd, const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *text = NULL;
    int length = vasprintf(&text, format, args);
    va_end(args);
    if (length < 0)
        return -1;
    bool written = guest_write_reply(fd, text, (size_t) length, ^bool { return guest_cancelled(); });
    free(text);
    return written ? length : -1;
}

static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static int audio_users;
static bool audio_recording;

bool guest_audio_claim(bool recording) {
    pthread_mutex_lock(&audio_lock);
    bool ok = audio_users == 0 || (!recording && !audio_recording);
    if (ok) {
        audio_users++;
        audio_recording = recording;
    }
    pthread_mutex_unlock(&audio_lock);
    return ok;
}

void guest_audio_release(void) {
    pthread_mutex_lock(&audio_lock);
    if (audio_users > 0 && --audio_users == 0)
        audio_recording = false;
    pthread_mutex_unlock(&audio_lock);
}

NSData *guest_read_fd(int fd, size_t limit) {
    NSMutableData *data = [NSMutableData data];
    char buffer[GUEST_IO_CHUNK];
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        // A guest signal only marks the command cancelled
        // (kernel/native_cancel.c); it does not interrupt this read, which
        // waits until the writer writes or closes. A host EINTR is retried
        // unless the command was cancelled meanwhile.
        if (n < 0 && errno == EINTR && guest_cancelled())
            return nil;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return nil;
        if (n == 0)
            return data;
        if (data.length + (size_t) n > limit)
            return nil;
        [data appendBytes:buffer length:(NSUInteger) n];
    }
}

// --- UI ---

#define GUEST_UI_SETTLE 3.0
#define GUEST_UI_POLL 0.1
#define GUEST_UI_VERIFY 1.0
#define GUEST_UI_DISMISS_LIMIT 10.0
// As the consent prompt's inert period (GuestConsent.m): sheets and alerts a
// guest command raises take no touch until this long after they finished
// appearing with no new touch begun, so a tap meant for the keyboard or the
// terminal cannot land on an item (an AirDrop target in the share sheet).
#define GUEST_UI_INERT 0.6
// When the presentation gives no transition to wait for (the open-in menu).
#define GUEST_UI_APPEAR 0.4

// --- Inert period of guest sheets ---

// A clear window above the app's windows and below the consent prompt that
// takes every touch while it is up. It covers sheets the system draws as
// well (share sheet, pickers), which the app cannot make inert itself. It
// never becomes key, so the keyboard and the focus stay where they are, and
// the keyboard's own window stays above it.
@interface GuestInertWindow : UIWindow
@end

static GuestInertWindow *inert_window;
// Each shield and each arming; a timer acts only while its arming is current.
static NSUInteger inert_shield, inert_arming;

static void inert_hide(void) {
    inert_arming++;
    inert_window.hidden = YES;
    inert_window = nil;
}

// Main thread: the shield goes away after GUEST_UI_INERT seconds plus delay
// unless a touch begins meanwhile.
static void inert_arm(double delay) {
    if (inert_window == nil)
        return;
    NSUInteger arming = ++inert_arming;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) ((delay + GUEST_UI_INERT) * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (arming == inert_arming)
            inert_hide();
    });
}

@implementation GuestInertWindow

- (void)sendEvent:(UIEvent *)event {
    if (event.type == UIEventTypeTouches) {
        for (UITouch *touch in [event touchesForWindow:self]) {
            if (touch.phase == UITouchPhaseBegan) {
                inert_arm(0);
                break;
            }
        }
    }
    [super sendEvent:event];
}

@end

// Main thread: covers the scene until the presentation has appeared and
// GUEST_UI_INERT seconds passed. Returns the shield's number for
// inert_appeared.
static NSUInteger inert_show(UIWindowScene *scene) {
    inert_hide();
    if (scene == nil)
        return ++inert_shield;
    inert_window = [[GuestInertWindow alloc] initWithWindowScene:scene];
    inert_window.windowLevel = UIWindowLevelAlert + 50;
    inert_window.backgroundColor = UIColor.clearColor;
    inert_window.accessibilityElementsHidden = YES;
    inert_window.hidden = NO;
    return ++inert_shield;
}

// Starts the inert period once presented has appeared.
static void inert_appeared(NSUInteger shield, UIViewController *presented) {
    id<UIViewControllerTransitionCoordinator> coordinator = presented.transitionCoordinator;
    if (coordinator != nil && [coordinator animateAlongsideTransition:nil
            completion:^(id<UIViewControllerTransitionCoordinatorContext> context) {
        if (shield == inert_shield)
            inert_arm(0);
    }])
        return;
    inert_arm(GUEST_UI_APPEAR);
}

bool guest_on_main(double seconds, void (^block)(void)) {
    if ([NSThread isMainThread]) {
        block();
        return true;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{
        block();
        dispatch_semaphore_signal(done);
    });
    return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (seconds * NSEC_PER_SEC))) == 0;
}

bool guest_on_main_or_never(double seconds, void (^block)(void)) {
    if ([NSThread isMainThread]) {
        block();
        return true;
    }
    NSObject *lock = [NSObject new];
    __block bool abandoned = false, ran = false;
    guest_on_main(seconds, ^{
        @synchronized (lock) {
            if (abandoned)
                return;
            block();
            ran = true;
        }
    });
    @synchronized (lock) {
        abandoned = true;
        return ran;
    }
}

static UIWindow *foreground_window(bool *inactive) {
    UIApplication *application = UIApplication.sharedApplication;
    *inactive = application.applicationState == UIApplicationStateInactive;
    if (application.applicationState != UIApplicationStateActive)
        return nil;
    UIWindow *window = nil;
    for (UIScene *scene in application.connectedScenes) {
        if (scene.activationState == UISceneActivationStateForegroundInactive)
            *inactive = true;
        if (scene.activationState != UISceneActivationStateForegroundActive ||
                ![scene isKindOfClass:UIWindowScene.class])
            continue;
        // Windows below the normal level (the headless web sessions) never
        // present anything.
        for (UIWindow *candidate in ((UIWindowScene *) scene).windows) {
            if (candidate.windowLevel < UIWindowLevelNormal || guest_policy_owns_window(candidate) ||
                    [candidate isKindOfClass:GuestInertWindow.class])
                continue;
            if (candidate.isKeyWindow || window == nil)
                window = candidate;
        }
    }
    return window;
}

static UIViewController *top_controller(UIWindow *window) {
    UIViewController *controller = window.rootViewController;
    while (controller.presentedViewController != nil)
        controller = controller.presentedViewController;
    return controller;
}

UIViewController *guest_presenter(void) {
    bool inactive;
    return top_controller(foreground_window(&inactive));
}

// Main thread. Calls ready with a controller that can present now, waiting up
// to settle seconds while the app is briefly inactive (a system prompt, Control
// Center) or while another presentation or dismissal is still animating.
// ready gets nil when the app is not in the foreground or never settles.
static void when_presentable(double settle, void (^ready)(UIViewController *presenter)) {
    bool inactive = false;
    UIViewController *top = top_controller(foreground_window(&inactive));
    bool moving = top != nil && (top.isBeingPresented || top.isBeingDismissed || top.transitionCoordinator != nil);
    if (top != nil && !moving) {
        ready(top);
        return;
    }
    if (settle <= 0 || (top == nil && !inactive && UIApplication.sharedApplication.applicationState ==
            UIApplicationStateBackground)) {
        ready(nil);
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (GUEST_UI_POLL * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        when_presentable(settle - GUEST_UI_POLL, ready);
    });
}

bool guest_foreground(double settle) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL active = NO;
    dispatch_async(dispatch_get_main_queue(), ^{
        when_presentable(settle, ^(UIViewController *presenter) {
            active = presenter != nil;
            dispatch_semaphore_signal(done);
        });
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
            (int64_t) ((settle + GUEST_UI_SETTLE) * NSEC_PER_SEC))) != 0)
        return false;
    return active;
}

// Main thread: true while a guest command shows UI. Guest UI is shown one at
// a time, so a timeout or Close never tears down another command's sheet.
static BOOL ui_in_use;
// A copy of ui_in_use for other threads (guest_ui_busy).
static _Atomic bool ui_busy;

bool guest_ui_busy(void) {
    return ui_busy;
}

int guest_run_ui(double seconds, int stderr_fd, const char *name, guest_ui_start start, void (^tick)(void)) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Main-thread state: the first of finish and the timeout wins.
    __block int status = 0;
    __block BOOL finished = NO, owner = NO, verified = NO;
    __block UIViewController *shown = nil;
    void (^finish)(int) = ^(int result) {
        if (finished)
            return;
        finished = YES;
        status = result;
        // A sheet that stays up after its command ends (a web session)
        // keeps the shield until its inert period is over; anything closed
        // drops it at once, so the terminal takes the next touch.
        UIViewController *was = shown;
        shown = nil;
        if (owner) {
            ui_in_use = ui_busy = NO;
            if (was == nil || was.presentingViewController == nil || was.isBeingDismissed)
                inert_hide();
        }
        dispatch_semaphore_signal(done);
    };
    dispatch_async(dispatch_get_main_queue(), ^{
        if (ui_in_use || guest_consent_showing()) {
            finish(GUEST_EXIT_BUSY);
            return;
        }
        ui_in_use = owner = YES;
        ui_busy = true;
        when_presentable(GUEST_UI_SETTLE, ^(UIViewController *presenter) {
            if (finished)
                return;
            if (presenter == nil) {
                finish(GUEST_EXIT_BACKGROUND);
                return;
            }
            NSUInteger shield = inert_show(presenter.view.window.windowScene);
            UIViewController *presented = start(presenter, finish);
            if (finished) {
                if (shield == inert_shield && presented.presentingViewController == nil)
                    inert_hide();
                return;
            }
            inert_appeared(shield, presented);
            if (presented == nil)
                return;
            shown = presented;
            // UIKit refuses a presentation silently (no completion, no
            // callbacks) when the presenter is busy; do not wait forever.
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (GUEST_UI_VERIFY * NSEC_PER_SEC)),
                    dispatch_get_main_queue(), ^{
                if (!finished && shown == presented && presented.presentingViewController == nil) {
                    finish(GUEST_EXIT_UI_FAILED);
                    return;
                }
                verified = YES;
            });
        });
    });
    double waited = 0;
    bool timed_out = false;
    for (;;) {
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (GUEST_UI_POLL * NSEC_PER_SEC))) == 0)
            break;
        waited += GUEST_UI_POLL;
        // An alert torn down from outside (another command dismissing what
        // it was presented on) never calls its handlers; end the command
        // instead of waiting for its timeout. Only alerts: other sheets may
        // legitimately finish some time after they are dismissed.
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!finished && verified && [shown isKindOfClass:UIAlertController.class] &&
                    shown.presentingViewController == nil)
                finish(GUEST_EXIT_UI_LOST);
        });
        if (tick != NULL)
            tick();
        if (guest_cancelled() || (seconds > 0 && waited >= seconds)) {
            timed_out = true;
            break;
        }
    }
    if (timed_out) {
        // Dismiss the command's own UI and report once it is gone, so the next
        // command does not meet a presentation still animating away.
        dispatch_async(dispatch_get_main_queue(), ^{
            if (finished)
                return;
            UIViewController *visible = shown;
            UIViewController *presenting = visible.presentingViewController;
            if (presenting == nil) {
                finish(GUEST_EXIT_TIMEOUT);
                return;
            }
            [presenting dismissViewControllerAnimated:YES completion:^{
                finish(GUEST_EXIT_TIMEOUT);
            }];
        });
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
                (int64_t) (GUEST_UI_DISMISS_LIMIT * NSEC_PER_SEC))) != 0)
            return GUEST_EXIT_TIMEOUT;
    }
    if (tick != NULL)
        tick();
    if (guest_cancelled())
        return status;
    switch (status) {
        case GUEST_EXIT_BACKGROUND:
            guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            break;
        case GUEST_EXIT_BUSY:
            guest_printf(stderr_fd, "%s: another command is showing a sheet or alert; try again when it is closed\n", name);
            break;
        case GUEST_EXIT_TIMEOUT:
            guest_printf(stderr_fd, "%s: no answer within %g s\n", name, seconds);
            break;
        case GUEST_EXIT_UI_FAILED:
            guest_printf(stderr_fd, "%s: the system did not show the sheet\n", name);
            status = 1;
            break;
        case GUEST_EXIT_UI_LOST:
            guest_printf(stderr_fd, "%s: the sheet was closed without an answer\n", name);
            status = 1;
            break;
    }
    return status;
}

// --- Files ---

// Built-in commands receive argv untranslated, so a file argument is always a
// guest path, absolute or relative to the guest working directory. It is only
// ever opened through the guest VFS, which also resolves bind mounts; there is
// no host-path fallback, and messages show the guest path.
static NSString *guest_errno_text(long err) {
    switch (-err) {
        case 1: case 13: return @"Permission denied";
        case 2: return @"No such file or directory";
        case 5: return @"Input/output error";
        case 12: return @"Out of memory";
        case 17: return @"File exists";
        case 20: return @"Not a directory";
        case 21: return @"Is a directory";
        case 27: return @"File too large";
        case 28: return @"No space left on device";
        case 30: return @"Read-only file system";
        case 36: return @"File name too long";
        case 40: return @"Too many levels of symbolic links";
    }
    return [NSString stringWithFormat:@"error %ld", -err];
}

static NSString *guest_error(const char *path, long err) {
    return [NSString stringWithFormat:@"%@: %@", guest_string(path), guest_errno_text(err)];
}

// Opens a regular file for reading, or sets *error. Non-blocking, so a FIFO
// named by mistake or on purpose is refused instead of holding the thread;
// the flag does not change how a regular file reads.
static struct fd *open_regular(const char *path, NSString **error) {
    struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_, 0);
    if (IS_ERR(fd)) {
        *error = guest_error(path, PTR_ERR(fd));
        return NULL;
    }
    struct statbuf stat;
    if (fd->mount->fs->fstat(fd, &stat) < 0 || (stat.mode & S_IFMT) != S_IFREG || fd->ops->read == NULL) {
        fd_close(fd);
        *error = [NSString stringWithFormat:@"%@: not a regular file", guest_string(path)];
        return NULL;
    }
    return fd;
}

NSData *guest_read_file(const char *path, size_t limit, NSString **error) {
    struct fd *fd = open_regular(path, error);
    if (fd == NULL)
        return nil;
    NSMutableData *data = [NSMutableData data];
    char *buffer = malloc(GUEST_IO_CHUNK);
    ssize_t n = 0;
    while (buffer != NULL && (n = fd->ops->read(fd, buffer, GUEST_IO_CHUNK)) > 0) {
        if (data.length + (size_t) n > limit) {
            n = _EFBIG;
            break;
        }
        [data appendBytes:buffer length:(NSUInteger) n];
    }
    free(buffer);
    fd_close(fd);
    if (buffer == NULL || n < 0) {
        *error = n == _EFBIG ? [NSString stringWithFormat:@"%@: file is too large", guest_string(path)] :
                guest_error(path, buffer == NULL ? _ENOMEM : n);
        return nil;
    }
    return data;
}

// Opens the file a command writes to: links are followed, and anything but
// a regular file or the null device is refused without waiting (a FIFO
// would hold the thread in the host's open(), beyond any cancel;
// GuestRegularFile.h).
static struct fd *open_output(const char *path, NSString **error) {
    struct fd *fd = guest_regular_open_write(path, 0644, GUEST_FILE_FOLLOW);
    if (!IS_ERR(fd))
        return fd;
    *error = PTR_ERR(fd) == _EINVAL ? [NSString stringWithFormat:@"%@: not a regular file or /dev/null", guest_string(path)] :
            guest_error(path, PTR_ERR(fd));
    return NULL;
}

bool guest_write_file(const char *path, NSData *data, NSString **error) {
    struct fd *fd = open_output(path, error);
    if (fd == NULL)
        return false;
    const char *bytes = data.bytes;
    size_t remaining = data.length;
    ssize_t n = 0;
    while (remaining > 0 && fd->ops->write != NULL &&
            (n = fd->ops->write(fd, bytes, remaining > GUEST_IO_CHUNK ? GUEST_IO_CHUNK : remaining)) > 0) {
        bytes += n;
        remaining -= (size_t) n;
    }
    fd_close(fd);
    if (remaining > 0) {
        *error = guest_error(path, n < 0 ? n : _EIO);
        return false;
    }
    return true;
}

bool guest_replace_file(const char *path, NSData *data, NSString **error) {
    struct statbuf stat;
    // A symlink is written through, in place, as cp does; anything else
    // that is not a regular file is refused there.
    int err = generic_statat(AT_PWD, path, &stat, false);
    if (err == 0 && (stat.mode & S_IFMT) != S_IFREG)
        return guest_write_file(path, data, error);
    char temporary[MAX_PATH];
    if (snprintf(temporary, sizeof(temporary), "%s.termios-%08x", path, arc4random()) >= (int) sizeof(temporary)) {
        *error = guest_error(path, _ENAMETOOLONG);
        return false;
    }
    struct fd *fd = generic_open(temporary, O_WRONLY_ | O_CREAT_ | O_EXCL_, err == 0 ? stat.mode & 0777 : 0644);
    if (IS_ERR(fd)) {
        // A directory where the file may be rewritten but nothing created.
        if (err == 0 && PTR_ERR(fd) == _EACCES)
            return guest_write_file(path, data, error);
        *error = guest_error(path, PTR_ERR(fd));
        return false;
    }
    const char *bytes = data.bytes;
    size_t remaining = data.length;
    ssize_t n = 0;
    while (remaining > 0 && fd->ops->write != NULL &&
            (n = fd->ops->write(fd, bytes, remaining > GUEST_IO_CHUNK ? GUEST_IO_CHUNK : remaining)) > 0) {
        bytes += n;
        remaining -= (size_t) n;
    }
    fd_close(fd);
    long failed = remaining > 0 ? (n < 0 ? n : _EIO) : generic_renameat(AT_PWD, temporary, AT_PWD, path);
    if (failed != 0) {
        generic_unlinkat(AT_PWD, temporary);
        *error = guest_error(path, failed);
        return false;
    }
    return true;
}

bool guest_copy_into_guest(NSURL *source, const char *path, NSString **error) {
    FILE *in = fopen(source.fileSystemRepresentation, "rb");
    if (in == NULL) {
        *error = [NSString stringWithFormat:@"cannot read %@", source.lastPathComponent];
        return false;
    }
    struct fd *fd = open_output(path, error);
    if (fd == NULL) {
        fclose(in);
        return false;
    }
    char *buffer = malloc(GUEST_IO_CHUNK);
    long err = buffer == NULL ? _ENOMEM : 0;
    size_t got;
    while (err == 0 && (got = fread(buffer, 1, GUEST_IO_CHUNK, in)) > 0) {
        size_t done = 0;
        while (done < got) {
            ssize_t n = fd->ops->write != NULL ? fd->ops->write(fd, buffer + done, got - done) : _EIO;
            if (n <= 0) {
                err = n < 0 ? n : _EIO;
                break;
            }
            done += (size_t) n;
        }
    }
    if (err == 0 && ferror(in))
        err = _EIO;
    free(buffer);
    fclose(in);
    fd_close(fd);
    if (err != 0) {
        *error = guest_error(path, err);
        return false;
    }
    return true;
}

bool guest_exists(const char *path) {
    struct statbuf stat;
    return generic_statat(AT_PWD, path, &stat, false) == 0;
}

bool guest_is_directory(const char *path) {
    struct statbuf stat;
    return generic_statat(AT_PWD, path, &stat, true) == 0 && (stat.mode & S_IFMT) == S_IFDIR;
}

NSURL *guest_copy_to_temporary(const char *path, NSString **error) {
    struct fd *fd = open_regular(path, error);
    if (fd == NULL)
        return nil;
    NSString *directory = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [@"termios-" stringByAppendingString:NSUUID.UUID.UUIDString]];
    NSString *name = guest_string(path).lastPathComponent;
    if (name.length == 0 || [name isEqualToString:@"/"] || [name isEqualToString:@".."])
        name = @"file";
    NSError *fileError = nil;
    if (![NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
            attributes:nil error:&fileError]) {
        fd_close(fd);
        *error = fileError.localizedDescription;
        return nil;
    }
    NSURL *url = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:name]];
    // Guest symlinks and metadata live in the fakefs database, so the backing
    // file on disk is not always the content; read through the guest VFS.
    FILE *out = fopen(url.fileSystemRepresentation, "wx");
    char *buffer = malloc(GUEST_IO_CHUNK);
    ssize_t n = out != NULL && buffer != NULL ? 0 : _EIO;
    while (n == 0 && (n = fd->ops->read(fd, buffer, GUEST_IO_CHUNK)) > 0)
        n = fwrite(buffer, 1, (size_t) n, out) == (size_t) n ? 0 : _EIO;
    free(buffer);
    fd_close(fd);
    if (out != NULL && fclose(out) != 0 && n == 0)
        n = _EIO;
    if (n < 0) {
        *error = guest_error(path, n);
        guest_remove_temporary(url);
        return nil;
    }
    return url;
}

void guest_remove_temporary(NSURL *url) {
    if (url != nil)
        [NSFileManager.defaultManager removeItemAtURL:url.URLByDeletingLastPathComponent error:nil];
}

#endif
