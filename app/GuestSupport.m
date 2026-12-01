// Shared helpers for the built-in guest commands (see GuestCommandsSupport.h).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/stat.h"
#include "kernel/native_offload.h"

#define GUEST_IO_CHUNK 65536
#define GUEST_WAIT_SLICE 0.1

// The calling guest task's cancellation token while a command runs.
static __thread struct native_cancel *cancel_token;

const char *guest_command_name(char **argv) {
    const char *name = strrchr(argv[0], '/');
    return name != NULL ? name + 1 : argv[0];
}

bool guest_wants_help(int argc, char **argv) {
    return argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0);
}

NSString *guest_string(const char *argument) {
    NSString *string = [NSString stringWithUTF8String:argument];
    return string != nil ? string : [NSString stringWithCString:argument encoding:NSISOLatin1StringEncoding];
}

int guest_parse_options(int argc, char **argv, const char *spec, guest_option_handler handler, char **positional) {
    int count = 0;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (options && strcmp(arg, "--") == 0) {
            options = false;
            continue;
        }
        if (!options || arg[0] != '-' || arg[1] == '\0') {
            positional[count++] = argv[i];
            continue;
        }
        if (arg[2] != '\0')
            return -1;
        const char *letter = strchr(spec, arg[1]);
        if (letter == NULL || arg[1] == ':')
            return -1;
        const char *value = NULL;
        if (letter[1] == ':') {
            if (i + 1 >= argc)
                return -1;
            value = argv[++i];
        }
        if (!handler(arg[1], value))
            return -1;
    }
    return count;
}

bool guest_parse_timeout(const char *text, double *seconds) {
    return guest_parse_seconds(text, seconds) && *seconds > 0;
}

bool guest_parse_seconds(const char *text, double *seconds) {
    char *end = NULL;
    double value = strtod(text, &end);
    if (end == text || *end != '\0' || !(value >= 0) || value > 86400)
        return false;
    *seconds = value;
    return true;
}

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

NSString *guest_url_refusal(NSURL *url, bool other_apps) {
    static NSSet<NSString *> *denied;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        denied = [NSSet setWithArray:@[@"shortcuts", @"workflow", @"livecontainer", @"livecontainer2",
                @"livecontainer3", @"sidestore", @"altstore", @"itms-services", @"prefs", @"app-prefs",
                @"termios", @"file", @"javascript", @"data", @"blob", @"about"]];
    });
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || scheme.length == 0)
        return @"not a URL";
    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])
        return url.host.length > 0 ? nil : @"no host in the URL";
    if ([denied containsObject:scheme])
        return [NSString stringWithFormat:@"%@: URLs are never opened for the guest", scheme];
    return other_apps ? nil : @"only http and https URLs can be opened without -a";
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

NSString *guest_query_value(NSString *value) {
    NSCharacterSet *unreserved = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~"];
    return [value stringByAddingPercentEncodingWithAllowedCharacters:unreserved];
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

NSString *guest_clean_text(NSString *text, bool bidi, NSUInteger limit) {
    static NSCharacterSet *controls, *with_bidi;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableCharacterSet *set = [NSMutableCharacterSet characterSetWithRange:NSMakeRange(0x00, 0x20)];
        [set addCharactersInRange:NSMakeRange(0x7f, 0x21)];
        [set removeCharactersInString:@"\n\t"];
        controls = [set copy];
        [set addCharactersInRange:NSMakeRange(0x200e, 2)];
        [set addCharactersInRange:NSMakeRange(0x202a, 5)];
        [set addCharactersInRange:NSMakeRange(0x2066, 4)];
        [set addCharactersInString:@"\u061c"];
        with_bidi = [set copy];
    });
    NSString *clean = [[text componentsSeparatedByCharactersInSet:bidi ? with_bidi : controls]
            componentsJoinedByString:@""];
    if (limit > 0 && clean.length > limit)
        clean = [[clean substringToIndex:[clean rangeOfComposedCharacterSequenceAtIndex:limit].location]
                stringByAppendingString:@"…"];
    return clean;
}

void guest_print_json(int fd, NSDictionary *object) {
    NSJSONWritingOptions options = NSJSONWritingSortedKeys;
    if (@available(iOS 13.0, *))
        options |= NSJSONWritingWithoutEscapingSlashes;
    NSData *data = [NSJSONSerialization isValidJSONObject:object] ?
            [NSJSONSerialization dataWithJSONObject:object options:options error:nil] : nil;
    if (data == nil)
        data = [@"{\"error\":\"output is not valid JSON\"}" dataUsingEncoding:NSUTF8StringEncoding];
    // One write per line, so lines from different threads do not interleave.
    NSMutableData *line = [data mutableCopy];
    [line appendBytes:"\n" length:1];
    const char *bytes = line.bytes;
    size_t remaining = line.length;
    while (remaining > 0) {
        ssize_t written = write(fd, bytes, remaining);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return;
        bytes += written;
        remaining -= (size_t) written;
    }
}

NSData *guest_read_fd(int fd, size_t limit) {
    NSMutableData *data = [NSMutableData data];
    char buffer[GUEST_IO_CHUNK];
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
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
        for (UIWindow *candidate in ((UIWindowScene *) scene).windows) {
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

int guest_run_ui(double seconds, int stderr_fd, const char *name, guest_ui_start start, void (^tick)(void)) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Main-thread state: the first of finish and the timeout wins.
    __block int status = 0;
    __block BOOL finished = NO, owner = NO;
    __block UIViewController *shown = nil;
    void (^finish)(int) = ^(int result) {
        if (finished)
            return;
        finished = YES;
        status = result;
        shown = nil;
        if (owner)
            ui_in_use = NO;
        dispatch_semaphore_signal(done);
    };
    dispatch_async(dispatch_get_main_queue(), ^{
        if (ui_in_use) {
            finish(GUEST_EXIT_BUSY);
            return;
        }
        ui_in_use = owner = YES;
        when_presentable(GUEST_UI_SETTLE, ^(UIViewController *presenter) {
            if (finished)
                return;
            if (presenter == nil) {
                finish(GUEST_EXIT_BACKGROUND);
                return;
            }
            UIViewController *presented = start(presenter, finish);
            if (finished || presented == nil)
                return;
            shown = presented;
            // UIKit refuses a presentation silently (no completion, no
            // callbacks) when the presenter is busy; do not wait forever.
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (GUEST_UI_VERIFY * NSEC_PER_SEC)),
                    dispatch_get_main_queue(), ^{
                if (!finished && shown == presented && presented.presentingViewController == nil) {
                    finish(GUEST_EXIT_UI_FAILED);
                }
            });
        });
    });
    double waited = 0;
    bool timed_out = false;
    for (;;) {
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (GUEST_UI_POLL * NSEC_PER_SEC))) == 0)
            break;
        waited += GUEST_UI_POLL;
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
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            break;
        case GUEST_EXIT_BUSY:
            dprintf(stderr_fd, "%s: another command is showing a sheet or alert; try again when it is closed\n", name);
            break;
        case GUEST_EXIT_TIMEOUT:
            dprintf(stderr_fd, "%s: no answer within %g s\n", name, seconds);
            break;
        case GUEST_EXIT_UI_FAILED:
            dprintf(stderr_fd, "%s: the system did not show the sheet\n", name);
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

// Opens a regular file for reading, or sets *error.
static struct fd *open_regular(const char *path, NSString **error) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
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

bool guest_write_file(const char *path, NSData *data, NSString **error) {
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
    if (IS_ERR(fd)) {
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
    if (remaining > 0) {
        *error = guest_error(path, n < 0 ? n : _EIO);
        return false;
    }
    return true;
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
