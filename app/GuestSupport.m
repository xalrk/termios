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

extern struct mount *g_fakefs_mount;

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

UIViewController *guest_presenter(void) {
    UIApplication *application = UIApplication.sharedApplication;
    if (application.applicationState != UIApplicationStateActive)
        return nil;
    UIWindow *window = nil;
    for (UIScene *scene in application.connectedScenes) {
        if (scene.activationState != UISceneActivationStateForegroundActive ||
                ![scene isKindOfClass:UIWindowScene.class])
            continue;
        for (UIWindow *candidate in ((UIWindowScene *) scene).windows) {
            if (candidate.isKeyWindow || window == nil)
                window = candidate;
        }
    }
    UIViewController *controller = window.rootViewController;
    while (controller.presentedViewController != nil && !controller.presentedViewController.isBeingDismissed)
        controller = controller.presentedViewController;
    return controller;
}

int guest_run_ui(double seconds, guest_ui_start start) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Main-thread state: the first of finish and the timeout wins.
    __block int status = 0;
    __block BOOL finished = NO;
    __block UIViewController *shown = nil;
    void (^finish)(int) = ^(int result) {
        if (finished)
            return;
        finished = YES;
        status = result;
        shown = nil;
        dispatch_semaphore_signal(done);
    };
    dispatch_async(dispatch_get_main_queue(), ^{
        UIViewController *presenter = guest_presenter();
        if (presenter == nil) {
            finish(GUEST_EXIT_BACKGROUND);
            return;
        }
        UIViewController *presented = start(presenter, finish);
        if (!finished)
            shown = presented;
    });
    if (!guest_wait(done, seconds)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (finished)
                return;
            UIViewController *visible = shown;
            finish(GUEST_EXIT_TIMEOUT);
            [visible.presentingViewController dismissViewControllerAnimated:YES completion:nil];
        });
        // Not cancellable: the dismissal above always finishes promptly.
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    }
    return status;
}

// --- Files ---

// The guest path for an argument, or NULL when the argument names a host file
// outside the root filesystem (a bind mount), which is used directly.
static const char *guest_path(const char *argument) {
    if (argument[0] != '/')
        return argument;
    const char *source = g_fakefs_mount != NULL ? g_fakefs_mount->source : NULL;
    size_t length = source != NULL ? strlen(source) : 0;
    if (length > 0 && strncmp(argument, source, length) == 0 && argument[length] == '/')
        return argument + length;
    return NULL;
}

static NSString *guest_error(const char *argument, long err) {
    return [NSString stringWithFormat:@"%@: %s", guest_string(argument), strerror((int) -err)];
}

NSData *guest_read_file(const char *argument, size_t limit, NSString **error) {
    const char *path = guest_path(argument);
    if (path == NULL) {
        NSError *readError = nil;
        NSData *data = [NSData dataWithContentsOfFile:guest_string(argument) options:0 error:&readError];
        if (data == nil)
            *error = [NSString stringWithFormat:@"%@: %@", guest_string(argument), readError.localizedDescription];
        else if (data.length > limit)
            *error = [NSString stringWithFormat:@"%@: file is too large", guest_string(argument)];
        return data.length > limit ? nil : data;
    }
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd)) {
        *error = guest_error(argument, PTR_ERR(fd));
        return nil;
    }
    struct statbuf stat;
    if (fd->mount->fs->fstat(fd, &stat) < 0 || (stat.mode & S_IFMT) != S_IFREG || fd->ops->read == NULL) {
        fd_close(fd);
        *error = [NSString stringWithFormat:@"%@: not a regular file", guest_string(argument)];
        return nil;
    }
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
        *error = n == _EFBIG ? [NSString stringWithFormat:@"%@: file is too large", guest_string(argument)] :
                guest_error(argument, buffer == NULL ? _ENOMEM : n);
        return nil;
    }
    return data;
}

bool guest_write_file(const char *argument, NSData *data, NSString **error) {
    const char *path = guest_path(argument);
    if (path == NULL) {
        NSError *writeError = nil;
        if (![data writeToFile:guest_string(argument) options:NSDataWritingAtomic error:&writeError]) {
            *error = [NSString stringWithFormat:@"%@: %@", guest_string(argument), writeError.localizedDescription];
            return false;
        }
        return true;
    }
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
    if (IS_ERR(fd)) {
        *error = guest_error(argument, PTR_ERR(fd));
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
        *error = guest_error(argument, n < 0 ? n : _EIO);
        return false;
    }
    return true;
}

NSURL *guest_copy_to_temporary(const char *argument, NSString **error) {
    NSString *directory = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [@"termios-" stringByAppendingString:NSUUID.UUID.UUIDString]];
    NSString *name = guest_string(argument).lastPathComponent;
    if (name.length == 0 || [name isEqualToString:@"/"] || [name isEqualToString:@".."])
        name = @"file";
    NSError *fileError = nil;
    if (![NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
            attributes:nil error:&fileError]) {
        *error = fileError.localizedDescription;
        return nil;
    }
    NSURL *url = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:name]];
    const char *path = guest_path(argument);
    if (path == NULL) {
        if (![NSFileManager.defaultManager copyItemAtURL:[NSURL fileURLWithPath:guest_string(argument)]
                toURL:url error:&fileError]) {
            *error = [NSString stringWithFormat:@"%@: %@", guest_string(argument), fileError.localizedDescription];
            guest_remove_temporary(url);
            return nil;
        }
        return url;
    }
    // Guest symlinks and metadata live in the fakefs database, so the backing
    // file on disk is not always the content; read through the guest VFS.
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd)) {
        *error = guest_error(argument, PTR_ERR(fd));
        guest_remove_temporary(url);
        return nil;
    }
    struct statbuf stat;
    if (fd->mount->fs->fstat(fd, &stat) < 0 || (stat.mode & S_IFMT) != S_IFREG || fd->ops->read == NULL) {
        fd_close(fd);
        *error = [NSString stringWithFormat:@"%@: not a regular file", guest_string(argument)];
        guest_remove_temporary(url);
        return nil;
    }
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
        *error = guest_error(argument, n);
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
