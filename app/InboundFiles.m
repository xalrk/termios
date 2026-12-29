// Files that come into the guest from iOS (see InboundFiles.h).

#import "InboundFiles.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#import "TerminalView.h"
#import "TerminalViewController.h"
#import "GuestPure.h"
#import "GuestCommandsSupport.h"
#import "GuestImage.h"
#import "UserPreferences.h"
#import "LinuxUserSetup.h"
#import "GuestConsent.h"
#import "GuestActivity.h"
#import "InboxHook.h"
#include "GuestAppWrites.h"
#include "GuestFileReplace.h"
#include "BackgroundHold.h"
#include "NoticeHold.h"
#import "GuestBanner.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"

#define INBOUND_CHUNK 65536
#define INBOUND_NAME_ATTEMPTS 1000
#define INBOUND_MAX_DEPTH 64
#define INBOUND_NAME_BYTES 200
#define INBOUND_PASSWD_LIMIT ((size_t) 1 << 20)
#define INBOUND_NOTICE_SECONDS 6
#define INBOUND_COORDINATION_SECONDS 120
#define INBOUND_KEEP_FAILED_DAYS 7
// How long a shared photo or movie waits for the user image slot.
#define INBOUND_IMAGE_WAIT 5.0

// --- Copying into the guest ---

static NSString *guest_errno_text(NSString *path, int err) {
    return [NSString stringWithFormat:@"%@: %s", path, strerror(-err)];
}

static NSString *join_guest_path(NSString *dir, NSString *name) {
    return [dir isEqualToString:@"/"] ? [@"/" stringByAppendingString:name] :
            [NSString stringWithFormat:@"%@/%@", dir, name];
}

// A name that is valid as one guest path component.
static NSString *usable_name(NSString *name) {
    name = [name stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    if (name.length == 0 || [name isEqualToString:@"."] || [name isEqualToString:@".."])
        return @"file";
    if ([name lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= INBOUND_NAME_BYTES)
        return name;
    NSString *extension = name.pathExtension;
    NSString *base = name.stringByDeletingPathExtension;
    while (base.length > 1 && [base lengthOfBytesUsingEncoding:NSUTF8StringEncoding] + extension.length + 1 > INBOUND_NAME_BYTES)
        base = [base substringToIndex:[base rangeOfComposedCharacterSequenceAtIndex:base.length - 1].location];
    return extension.length > 0 ? [base stringByAppendingPathExtension:extension] : base;
}

// name, name-2, name-3, ...; the number goes before the extension, and
// before ".tar" in "x.tar.gz".
static NSString *numbered_name(NSString *name, NSUInteger number) {
    if (number < 2)
        return name;
    NSString *extension = name.pathExtension;
    NSString *base = name.stringByDeletingPathExtension;
    if (base.length == 0 || extension.length == 0)
        return [NSString stringWithFormat:@"%@-%lu", name, (unsigned long) number];
    if ([base.pathExtension isEqualToString:@"tar"]) {
        extension = [@"tar." stringByAppendingString:extension];
        base = base.stringByDeletingPathExtension;
    }
    return [NSString stringWithFormat:@"%@-%lu.%@", base, (unsigned long) number, extension];
}

struct copy_context {
    // Retained by the caller for the whole copy.
    __unsafe_unretained bool (^cancelled)(void);
    // Whether the caller keeps a record of the import itself, by which the
    // user is told when it did not finish (record_imports).
    bool recorded;
};

// Owners are never changed: what is made belongs to the current task's
// user, who is the receiving user (a path is never given to anyone after
// root made it, as a link could have redirected it). Only the times are set.
static void apply_times(NSString *guest, const struct stat *st) {
    if (!S_ISLNK(st->st_mode))
        generic_utime(AT_PWD, guest.UTF8String, st->st_atimespec, st->st_mtimespec, false);
}

static int copy_file(const char *host, NSString *guest, const struct stat *st, const struct copy_context *context) {
    int in = open(host, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0)
        return err_map(errno);
    // O_NOFOLLOW_ with O_EXCL_, as open(2) treats a link at the name: it is
    // refused, never created through.
    struct fd *out = generic_open(guest.UTF8String, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_,
            (st->st_mode & 0111) ? 0755 : 0644);
    if (IS_ERR(out)) {
        close(in);
        return (int) PTR_ERR(out);
    }
    char *buffer = malloc(INBOUND_CHUNK);
    int err = buffer == NULL ? _ENOMEM : out->ops->write == NULL ? _EINVAL : 0;
    while (err == 0) {
        if (context->cancelled != nil && context->cancelled()) {
            err = _EINTR;
            break;
        }
        ssize_t n = read(in, buffer, INBOUND_CHUNK);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            err = err_map(errno);
        if (n <= 0)
            break;
        for (ssize_t done = 0; done < n && err == 0;) {
            ssize_t written = out->ops->write(out, buffer + done, (size_t) (n - done));
            if (written <= 0)
                err = written < 0 ? (int) written : _EIO;
            else
                done += written;
        }
    }
    free(buffer);
    close(in);
    fd_close(out);
    if (err != 0)
        generic_unlinkat(AT_PWD, guest.UTF8String);
    return err;
}

// Copies one item. *created is set once the item itself exists in the guest,
// so the caller can tell a name collision from a later failure.
static int copy_tree(NSString *host, NSString *guest, int depth, const struct copy_context *context,
        bool *created, NSString **failure) {
    *created = false;
    struct stat st;
    if (lstat(host.fileSystemRepresentation, &st) < 0) {
        int err = err_map(errno);
        *failure = guest_errno_text(host.lastPathComponent, err);
        return err;
    }
    int err = 0;
    if (S_ISREG(st.st_mode)) {
        err = copy_file(host.fileSystemRepresentation, guest, &st, context);
    } else if (S_ISLNK(st.st_mode)) {
        char target[MAX_PATH];
        ssize_t length = readlink(host.fileSystemRepresentation, target, sizeof(target) - 1);
        if (length < 0) {
            err = err_map(errno);
        } else {
            target[length] = '\0';
            err = generic_symlinkat(target, AT_PWD, guest.UTF8String);
        }
    } else if (S_ISDIR(st.st_mode)) {
        if (depth >= INBOUND_MAX_DEPTH) {
            *failure = [NSString stringWithFormat:@"%@: folders are nested too deeply", host.lastPathComponent];
            return _ELOOP;
        }
        err = generic_mkdirat(AT_PWD, guest.UTF8String, 0755);
    } else {
        // Sockets, pipes and devices have no content to copy.
        return 0;
    }
    if (err < 0) {
        if (err != _EEXIST || depth > 0)
            *failure = guest_errno_text(guest, err);
        return err;
    }
    *created = true;
    if (S_ISDIR(st.st_mode)) {
        NSError *listError = nil;
        NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:host error:&listError];
        if (names == nil) {
            *failure = [NSString stringWithFormat:@"%@: %@", host.lastPathComponent, listError.localizedDescription];
            return _EIO;
        }
        for (NSString *child in names) {
            bool child_created;
            err = copy_tree([host stringByAppendingPathComponent:child], join_guest_path(guest, child),
                    depth + 1, context, &child_created, failure);
            if (err < 0)
                return err;
        }
    }
    apply_times(guest, &st);
    return 0;
}

// Background time for one import (BackgroundHold.h): without it iOS pauses
// Termios some seconds after the user leaves, in the middle of a large file.
// When the time runs out the import is paused with the app, not cancelled.
@interface TermiosImportTime : NSObject
- (void)end;
@end

@implementation TermiosImportTime {
    struct background_hold _hold;
    UIBackgroundTaskIdentifier _task;
}

- (instancetype)init {
    if (self = [super init]) {
        _task = UIBackgroundTaskInvalid;
        // The handler keeps this object, and iOS keeps the handler only until
        // the time ends.
        UIBackgroundTaskIdentifier task = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Termios import"
                expirationHandler:^{
            [self end];
        }];
        BOOL now;
        @synchronized (self) {
            _task = task;
            now = background_hold_granted(&_hold, task != UIBackgroundTaskInvalid);
        }
        if (now)
            [UIApplication.sharedApplication endBackgroundTask:task];
    }
    return self;
}

- (void)end {
    UIBackgroundTaskIdentifier task;
    BOOL now;
    @synchronized (self) {
        now = background_hold_over(&_hold);
        task = _task;
    }
    if (now)
        [UIApplication.sharedApplication endBackgroundTask:task];
}

@end

// --- Unfinished imports ---
//
// An import is written under a hidden name of its own (guest_partial_name)
// and gets its real name when it is complete. Each hidden name is recorded in
// Application Support, where guest programs cannot write, before anything is
// made, and the record goes when the import ends. What is left of an import
// that iOS cut short is removed at the next start, by these records alone, as
// the user it was written as: a file a program gave such a name stays.
//
// The same file records each import into the Inbox from the moment it is
// asked for, with the file's own name and the copy iOS made of it, until its
// result is known. A record left by an earlier launch is an import nobody
// heard of again: the user is told once a window is active.

static NSString *this_launch(void) {
    static NSString *launch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        launch = NSUUID.UUID.UUIDString;
    });
    return launch;
}

static NSURL *partial_records_file(void) {
    NSURL *support = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory
            inDomain:NSUserDomainMask appropriateForURL:nil create:YES error:nil];
    return [support URLByAppendingPathComponent:@"Unfinished imports.plist"];
}

// Reads the records, changes them and writes them back. Any thread.
static void change_partial_records(void (^change)(NSMutableArray<NSDictionary *> *records)) {
    @synchronized (TermiosImportTime.class) {
        NSURL *file = partial_records_file();
        if (file == nil)
            return;
        NSArray *saved = [NSArray arrayWithContentsOfURL:file error:nil];
        NSMutableArray<NSDictionary *> *records = [NSMutableArray array];
        for (id record in saved) {
            if ([record isKindOfClass:NSDictionary.class])
                [records addObject:record];
        }
        change(records);
        if (records.count == 0)
            [NSFileManager.defaultManager removeItemAtURL:file error:nil];
        else
            [records writeToURL:file error:nil];
    }
}

// name: the file's own, when no other record of the import has it.
static void record_partial(NSString *path, NSString *name) {
    NSMutableDictionary *record = [@{@"path": path, @"uid": @(current->euid), @"gid": @(current->egid),
            @"date": NSDate.date, @"launch": this_launch()} mutableCopy];
    record[@"name"] = name;
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        [records addObject:record];
    });
}

static void forget_partial(NSString *path) {
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        for (NSUInteger i = records.count; i > 0; i--) {
            if ([records[i - 1][@"path"] isEqual:path])
                [records removeObjectAtIndex:i - 1];
        }
    });
}

// The copy is made under a hidden name in guest_dir and renamed at the end,
// to the first of its names that is free then.
static NSString *copy_into_guest(NSURL *source, NSString *guest_dir, NSString *name,
        const struct copy_context *context, NSString **error) {
    name = usable_name(name.length > 0 ? name : source.lastPathComponent);
    NSString *wanted = join_guest_path(guest_dir, name);
    uint64_t random;
    arc4random_buf(&random, sizeof(random));
    char partial_name[GUEST_PARTIAL_NAME_SIZE];
    guest_partial_name(random, partial_name);
    NSString *partial = join_guest_path(guest_dir, @(partial_name));
    record_partial(partial, context->recorded ? nil : name);
    bool created = false;
    NSString *failure = nil;
    int err = copy_tree(source.path, partial, 0, context, &created, &failure);
    if (err == 0 && !created) {
        // A socket, pipe or device.
        forget_partial(partial);
        *error = [NSString stringWithFormat:@"%@: not a file or folder", name];
        return nil;
    }
    for (NSUInteger number = 1; err == 0 && number < INBOUND_NAME_ATTEMPTS; number++) {
        NSString *guest = join_guest_path(guest_dir, numbered_name(name, number));
        err = guest_partial_publish(partial.UTF8String, guest.UTF8String);
        if (err == 0) {
            forget_partial(partial);
            return guest;
        }
        if (err == _EEXIST)
            err = 0;
        else
            failure = guest_errno_text(guest, err);
    }
    // What could not be removed keeps its record for the next start.
    if (!created || guest_remove_tree(partial.UTF8String) == 0)
        forget_partial(partial);
    if (err == 0)
        *error = [NSString stringWithFormat:@"%@: no free name in %@", name, guest_dir];
    else if (err == _EINTR)
        *error = @"cancelled";
    else
        *error = [failure stringByReplacingOccurrencesOfString:partial withString:wanted] ?:
                guest_errno_text(wanted, err);
    return nil;
}

static NSString *copy_coordinated(NSURL *source, NSString *guest_dir, NSString *name, bool coordinate,
        bool recorded, bool (^cancelled)(void), NSString **error) {
    struct copy_context context = {.cancelled = cancelled, .recorded = recorded};
    if (!coordinate)
        return copy_into_guest(source, guest_dir, name, &context, error);
    // Reading under coordination waits for other writers and makes file
    // providers download the item first.
    __block NSString *result = nil;
    __block NSString *failure = nil;
    NSError *coordinationError = nil;
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    // A file provider that never grants access would hold the import queue
    // for good; cancelling makes the wait below return with an error. Once
    // the copy has started it runs to the end.
    __block BOOL started = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (INBOUND_COORDINATION_SECONDS * NSEC_PER_SEC)),
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!started)
            [coordinator cancel];
    });
    [coordinator coordinateReadingItemAtURL:source
                                    options:NSFileCoordinatorReadingWithoutChanges
                                      error:&coordinationError
                                 byAccessor:^(NSURL *url) {
        started = YES;
        NSString *copyError = nil;
        result = copy_into_guest(url, guest_dir, name.length > 0 ? name : source.lastPathComponent, &context, &copyError);
        failure = copyError;
    }];
    if (result == nil)
        *error = failure ?: [NSString stringWithFormat:@"%@: %@", source.lastPathComponent,
                coordinationError.localizedDescription ?: @"cannot be read"];
    return result;
}

NSString *inbound_copy_into_guest(NSURL *source, NSString *guest_dir, NSString *name, bool coordinate,
        bool (^cancelled)(void), NSString **error) {
    TermiosImportTime *time = [TermiosImportTime new];
    NSString *path = copy_coordinated(source, guest_dir, name, coordinate, false, cancelled, error);
    [time end];
    return path;
}

// --- Destination: the default user's ~/Inbox ---

// Called on the main thread (a new session, a Shortcuts run): opened only
// when the name is a regular file and no link (a link could lead to a device
// or into a mounted Files folder, whose open has side effects), without
// following a final link and without waiting, and read only when what was
// opened is a regular file, so a FIFO or device the guest put at the path
// cannot hold the app.
static NSData *read_guest_file(const char *path, size_t limit) {
    struct statbuf st;
    if (generic_statat(AT_PWD, path, &st, false) < 0 || (st.mode & S_IFMT) != S_IFREG)
        return nil;
    struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
    if (IS_ERR(fd))
        return nil;
    if (fd->mount->fs->fstat(fd, &st) < 0 || (st.mode & S_IFMT) != S_IFREG) {
        fd_close(fd);
        return nil;
    }
    NSMutableData *data = [NSMutableData data];
    char buffer[4096];
    ssize_t n;
    while (fd->ops->read != NULL && (n = fd->ops->read(fd, buffer, sizeof(buffer))) > 0 && data.length + (size_t) n <= limit)
        [data appendBytes:buffer length:(NSUInteger) n];
    fd_close(fd);
    return data;
}

// The user the terminal logs in as: "login -f USER" in the launch command, or
// root. Its uid, gid and home come from the guest's /etc/passwd.
static void find_default_user(NSString *user, int *uid, int *gid, NSString **home) {
    *uid = 0;
    *gid = 0;
    *home = @"/root";
    NSData *data = read_guest_file("/etc/passwd", INBOUND_PASSWD_LIMIT);
    NSString *passwd = data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    for (NSString *line in [passwd componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count < 7 || ![fields[0] isEqualToString:user])
            continue;
        *uid = fields[2].intValue;
        *gid = fields[3].intValue;
        if ([fields[5] hasPrefix:@"/"])
            *home = fields[5];
        return;
    }
}

static NSString *login_user(NSArray<NSString *> *command) {
    if (command.count == 2 && [command[0] isEqualToString:@"/usr/local/libexec/termios/login-as"])
        return command[1];
    NSUInteger flag = [command indexOfObject:@"-f"];
    if (command.count > 0 && [command[0].lastPathComponent isEqualToString:@"login"] &&
            flag != NSNotFound && flag + 1 < command.count)
        return command[flag + 1];
    return @"root";
}

void inbound_default_user(int *uid, int *gid, NSString **home, NSString **name) {
    NSString *user = login_user(linux_setup_launch_command());
    find_default_user(user, uid, gid, home);
    if (name != NULL)
        *name = user;
}

// Imports run on their own serial queue, with a task of their own as the
// current task: its root directory is the guest filesystem context, and it
// acts as the default user (guest_task_act_as), so everything it makes is
// that user's and it reaches only what that user may: a link the user put
// in their home leads nowhere root's.
static dispatch_queue_t inbound_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("app.termios.inbound", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

@interface TermiosInboundItem : NSObject
@property NSURL *url;
@property NSString *name;
@property BOOL securityScoped;
// The copy belongs to the app (Documents/Inbox or a temporary directory) and
// is deleted once imported.
@property BOOL owned;
@property NSString *record; // names its record while the import is under way
@end

@implementation TermiosInboundItem
@end

static void show_notice(NSArray<NSString *> *landed, NSArray<NSString *> *failures, NSArray<NSString *> *warnings,
        NSArray<NSString *> *notes);
static void record_failed_copy(NSURL *url);
static NSURL *documents_inbox(void);

// Records imports before anything is done for them (see Unfinished imports).
// The copy iOS made is recorded by its name in Documents/Inbox, as the app's
// folder can move with an update.
static void record_imports(NSArray<TermiosInboundItem *> *items) {
    NSString *inbox = documents_inbox().path;
    NSMutableArray<NSDictionary *> *added = [NSMutableArray array];
    for (TermiosInboundItem *item in items) {
        item.record = NSUUID.UUID.UUIDString;
        NSMutableDictionary *record = [@{@"import": item.record, @"launch": this_launch(), @"date": NSDate.date,
                @"name": (item.name.length > 0 ? item.name : item.url.lastPathComponent) ?: @"a file"} mutableCopy];
        NSURL *copy = item.owned ? item.url.URLByResolvingSymlinksInPath : nil;
        if ([copy.URLByDeletingLastPathComponent.path isEqualToString:inbox])
            record[@"copy"] = copy.lastPathComponent;
        [added addObject:record];
    }
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        [records addObjectsFromArray:added];
    });
}

// The result of these imports is known.
static void forget_imports(NSArray<TermiosInboundItem *> *items) {
    NSMutableSet<NSString *> *known = [NSMutableSet set];
    for (TermiosInboundItem *item in items)
        [known addObject:item.record];
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        for (NSUInteger i = records.count; i > 0; i--) {
            NSString *import = records[i - 1][@"import"];
            if (import != nil && [known containsObject:import])
                [records removeObjectAtIndex:i - 1];
        }
    });
}

static NSURL *temporary_folder(void) {
    NSURL *folder = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:
            [@"termios-photo-" stringByAppendingString:NSUUID.UUID.UUIDString] isDirectory:YES];
    return [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil
                                                        error:nil] ? folder : nil;
}

// A shared or dropped item as the Shared Photos settings want it: a photo
// converted to JPEG and without its location, a movie without its location,
// in a temporary directory of its own (the caller removes it with its
// directory). nil when the original is to be imported, and then *problem
// says why when the user should know: the location could not be removed
// from a photo or movie, or the item is a folder or bundle, which is never
// changed. *problem is set only after every autorelease pool here has ended.
// *location says whether the problem is that a location may still be inside.
static NSURL *shared_media_copy(NSURL *url, NSString *name, NSString **problem, bool *location) {
    UserPreferences *preferences = UserPreferences.shared;
    struct guest_image_options options = {
        preferences.convertSharedPhotosToJPEG ? GUEST_IMAGE_JPEG : GUEST_IMAGE_KEEP, 0,
        preferences.removeLocationFromSharedPhotos,
    };
    BOOL directory = NO;
    if (!guest_image_options_active(&options) ||
            ![NSFileManager.defaultManager fileExistsAtPath:url.path isDirectory:&directory])
        return nil;
    NSString *note = nil;
    NSURL *result = nil;
    // The user slot: only the user's own imports and picks use it, so the
    // wait is short; past INBOUND_IMAGE_WAIT the original is imported.
    bool needs_slot = !directory && (guest_media_is_movie(url) ? options.strip_location : guest_image_is_still(url));
    enum guest_image_slot slot = needs_slot ? guest_image_slot_take(GUEST_IMAGE_WORK_USER, INBOUND_IMAGE_WAIT) :
            GUEST_IMAGE_SLOT_TAKEN;
    if (slot != GUEST_IMAGE_SLOT_TAKEN) {
        note = [NSString stringWithFormat:@"%@: imported unchanged, with any location it holds (another image job "
                "was still running).", name];
    } else if (directory) {
        if (options.strip_location)
            note = [NSString stringWithFormat:@"%@: a folder or bundle is imported unchanged, with any location in the "
                    "photos and videos inside it.", name];
    } else if (guest_media_is_movie(url)) {
        if (options.strip_location) {
            NSURL *folder = temporary_folder();
            NSURL *copy = [folder URLByAppendingPathComponent:usable_name(name)];
            NSString *failure = nil;
            if (folder != nil && guest_movie_strip_location(url, copy, &failure)) {
                result = copy;
            } else {
                if (folder != nil)
                    [NSFileManager.defaultManager removeItemAtURL:folder error:nil];
                note = [NSString stringWithFormat:@"%@: imported unchanged, with any location it holds (%@).", name,
                        failure ?: @"no temporary folder"];
            }
        }
    } else if (guest_image_is_still(url)) {
        NSString *failure = nil;
        enum guest_image_format format = GUEST_IMAGE_KEEP;
        @autoreleasepool {
            // failure is a strong local: it outlives this pool.
            NSData *data = guest_image_process_file(url, &options, &format, &failure);
            if (data != nil) {
                NSURL *folder = temporary_folder();
                NSURL *copy = [folder URLByAppendingPathComponent:usable_name(guest_image_output_name(name, format))];
                if (folder != nil && [data writeToURL:copy atomically:NO]) {
                    result = copy;
                } else {
                    if (folder != nil)
                        [NSFileManager.defaultManager removeItemAtURL:folder error:nil];
                    failure = @"the changed copy could not be saved";
                }
            }
        }
        if (result == nil && failure != nil)
            note = [NSString stringWithFormat:options.strip_location ?
                    @"%@: imported unchanged, with any location it holds (%@)." :
                    @"%@: imported unchanged, not converted (%@).", name, failure];
    }
    if (needs_slot && slot == GUEST_IMAGE_SLOT_TAKEN)
        guest_image_slot_release(GUEST_IMAGE_WORK_USER);
    if (problem != NULL)
        *problem = note;
    *location = note != nil && options.strip_location;
    return result;
}

static bool linux_running(void) {
    lock(&pids_lock);
    bool running = pid_get_task(1) != NULL;
    unlock(&pids_lock);
    return running;
}

// The import's task: an unstarted child of init, made the way a terminal
// session's first task is, and current until import_done. It holds its own
// references to the root directory and, through it, the root mount, so a
// guest poweroff during an import (init exits, which releases init's own
// directories and descriptors, and the system halts) frees nothing the
// import still uses. Acting as init itself, as imports did before, used
// init's directories after that release. NULL when Linux is not running.
static struct task *become_import_task(void) {
    if (!linux_running())
        return NULL;
    struct task *saved = current;
    if (become_new_init_child() < 0) {
        current = saved;
        return NULL;
    }
    return current;
}

static void import_done(struct task *task, struct task *saved) {
    task_discard_unstarted(task);
    current = saved;
}

// Removes what imports of earlier launches left unfinished. On the import
// queue; does its work once per launch, as soon as Linux runs.
static void remove_unfinished_imports(void) {
    static bool done;
    if (done)
        return;
    NSMutableArray<NSDictionary *> *old = [NSMutableArray array];
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        for (NSDictionary *record in records) {
            if (record[@"path"] != nil && ![record[@"launch"] isEqual:this_launch()])
                [old addObject:record];
        }
    });
    if (old.count == 0) {
        done = true;
        return;
    }
    struct task *saved = current;
    struct task *task = become_import_task();
    if (task == NULL)
        return;
    done = true;
    for (NSDictionary *record in old) {
        NSString *path = record[@"path"];
        NSDate *date = record[@"date"];
        bool kept = false;
        if ([path isKindOfClass:NSString.class] && [date isKindOfClass:NSDate.class] &&
                [record[@"uid"] isKindOfClass:NSNumber.class] && [record[@"gid"] isKindOfClass:NSNumber.class] &&
                guest_partial_name_is(path.lastPathComponent.UTF8String)) {
            guest_task_act_as(task, [record[@"uid"] intValue], [record[@"gid"] intValue]);
            int result = guest_remove_tree(path.UTF8String);
            struct statbuf info;
            bool folder = generic_statat(AT_PWD, path.stringByDeletingLastPathComponent.UTF8String, &info, true) == 0;
            kept = guest_partial_record_kept(result, folder, -date.timeIntervalSinceNow);
        }
        if (!kept) {
            change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
                [records removeObject:record];
                // The user is still to be told (tell_unfinished_imports).
                if (record[@"name"] != nil)
                    [records addObject:@{@"import": NSUUID.UUID.UUIDString, @"launch": record[@"launch"] ?: @"",
                            @"date": NSDate.date, @"name": record[@"name"]}];
            });
        }
    }
    import_done(task, saved);
}

// Tells the user of imports that an earlier launch did not finish, and gives
// the copies iOS made for them to the list of those deleted after a while.
// On the import queue, once a window is active, so that a launch in the
// background does not use the message up.
static void tell_unfinished_imports(void) {
    NSMutableArray<NSDictionary *> *old = [NSMutableArray array];
    change_partial_records(^(NSMutableArray<NSDictionary *> *records) {
        for (NSUInteger i = 0; i < records.count; i++) {
            NSDictionary *record = records[i];
            if (record[@"name"] == nil || [record[@"launch"] isEqual:this_launch()])
                continue;
            [old addObject:record];
            // What it left in Linux is still to be removed.
            if (record[@"path"] != nil) {
                NSMutableDictionary *told = [record mutableCopy];
                [told removeObjectForKey:@"name"];
                records[i] = told;
            }
        }
        for (NSDictionary *record in old) {
            if (record[@"path"] == nil)
                [records removeObject:record];
        }
    });
    NSMutableArray<NSString *> *failures = [NSMutableArray array];
    for (NSDictionary *record in old) {
        NSString *name = record[@"name"], *copy_name = record[@"copy"];
        if (![name isKindOfClass:NSString.class])
            continue;
        bool copied = [copy_name isKindOfClass:NSString.class] && copy_name.length > 0 &&
                [copy_name rangeOfString:@"/"].location == NSNotFound;
        NSURL *copy = copied ? [documents_inbox() URLByAppendingPathComponent:copy_name] : nil;
        struct stat st;
        bool there = copy != nil && lstat(copy.fileSystemRepresentation, &st) == 0;
        if (!guest_import_unfinished(copied, there))
            continue;
        if (there)
            record_failed_copy(copy);
        [failures addObject:[NSString stringWithFormat:@"%@: Termios was closed before it was complete. "
                "Import it again.", name]];
    }
    if (failures.count > 0) {
        dispatch_async(dispatch_get_main_queue(), ^{
            show_notice(@[], failures, @[], @[]);
        });
    }
}

// unreadable: what could not even be read, told with the rest.
static void import_items(NSArray<TermiosInboundItem *> *items, NSArray<NSString *> *unreadable) {
    if (items.count == 0) {
        show_notice(@[], unreadable, @[], @[]);
        return;
    }
    // From here, so that imports waiting behind another one have both too.
    TermiosImportTime *time = [TermiosImportTime new];
    record_imports(items);
    NSString *user = login_user(linux_setup_launch_command());
    dispatch_async(inbound_queue(), ^{
        NSMutableArray<NSString *> *landed = [NSMutableArray array];
        NSMutableArray<NSString *> *failures = [unreadable mutableCopy];
        NSMutableArray<NSString *> *warnings = [NSMutableArray array];
        NSMutableArray<NSString *> *notes = [NSMutableArray array];
        remove_unfinished_imports();
        struct task *saved = current;
        struct task *importer = become_import_task();
        if (importer == NULL) {
            [failures addObject:@"Linux is not running, so nothing was imported."];
            for (TermiosInboundItem *item in items) {
                if (item.owned)
                    record_failed_copy(item.url);
            }
        } else {
            int uid, gid;
            NSString *home;
            find_default_user(user, &uid, &gid, &home);
            guest_task_act_as(importer, uid, gid);
            NSString *inbox = join_guest_path(home, @"Inbox");
            int err = guest_inbox_ready(inbox.UTF8String);
            if (err < 0) {
                [failures addObject:guest_errno_text(inbox, err)];
                for (TermiosInboundItem *item in items) {
                    if (item.owned)
                        record_failed_copy(item.url);
                }
            } else {
                NSMutableArray<NSString *> *hooked = [NSMutableArray array];
                NSString *hook = nil;
                TermiosInboxHookQueued refusal = TermiosInboxHookOff;
                for (TermiosInboundItem *item in items) {
                    if (!linux_running()) {
                        [failures addObject:[NSString stringWithFormat:@"%@: Linux stopped before it was imported.",
                                item.url.lastPathComponent]];
                        if (item.owned)
                            record_failed_copy(item.url);
                        continue;
                    }
                    BOOL accessing = item.securityScoped && [item.url startAccessingSecurityScopedResource];
                    NSString *error = nil, *problem = nil;
                    NSString *name = item.name.length > 0 ? item.name : item.url.lastPathComponent;
                    bool location = false;
                    NSURL *photo = shared_media_copy(item.url, name, &problem, &location);
                    NSString *path = photo != nil ?
                            copy_coordinated(photo, inbox, photo.lastPathComponent, false, true, nil, &error) :
                            copy_coordinated(item.url, inbox, item.name, item.securityScoped, true, nil, &error);
                    if (photo != nil)
                        [NSFileManager.defaultManager removeItemAtURL:photo.URLByDeletingLastPathComponent error:nil];
                    if (accessing)
                        [item.url stopAccessingSecurityScopedResource];
                    // What was not imported has no location to warn of.
                    if (path != nil && problem != nil)
                        [location ? warnings : notes addObject:problem];
                    if (path != nil) {
                        [landed addObject:path];
                        // In this order: a copy that is gone tells the next
                        // start that the import was complete.
                        if (item.owned)
                            [NSFileManager.defaultManager removeItemAtURL:item.url error:nil];
                        forget_imports(@[item]);
                        NSString *queued_hook = nil;
                        TermiosInboxHookQueued queued = inbox_hook_arrived(path, home, &queued_hook);
                        if (queued == TermiosInboxHookWaiting) {
                            [hooked addObject:path];
                            hook = queued_hook;
                        } else if (queued == TermiosInboxHookFull || queued == TermiosInboxHookSafeMode) {
                            refusal = queued;
                            hook = queued_hook ?: hook;
                        }
                    } else {
                        [failures addObject:error];
                        if (item.owned)
                            record_failed_copy(item.url);
                    }
                }
                if (hooked.count > 0)
                    [notes addObject:[NSString stringWithFormat:@"The Inbox hook %@ will run for %@.",
                            hook.lastPathComponent, hooked.count == 1 ? hooked[0].lastPathComponent :
                            [NSString stringWithFormat:@"each of the %lu items", (unsigned long) hooked.count]]];
                if (refusal == TermiosInboxHookSafeMode)
                    [notes addObject:@"The Inbox hook does not run in safe mode."];
                else if (refusal == TermiosInboxHookFull)
                    [notes addObject:[NSString stringWithFormat:@"The Inbox hook %@ did not run for some items: "
                            "%d were already waiting.", hook.lastPathComponent, INBOX_HOOK_QUEUE_MAX]];
            }
            import_done(importer, saved);
        }
        forget_imports(items);
        dispatch_async(dispatch_get_main_queue(), ^{
            show_notice(landed, failures, warnings, notes);
        });
        [time end];
    });
}

static NSURL *documents_inbox(void) {
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
                                                            inDomains:NSUserDomainMask].firstObject;
    return [documents URLByAppendingPathComponent:@"Inbox" isDirectory:YES].URLByResolvingSymlinksInPath;
}

static BOOL url_is_inside(NSURL *url, NSURL *folder) {
    NSString *path = url.URLByResolvingSymlinksInPath.path;
    NSString *base = folder.URLByResolvingSymlinksInPath.path;
    return base.length > 1 && [path hasPrefix:[base stringByAppendingString:@"/"]];
}

// The copies iOS makes for an Open in that is not in place: in
// Documents/Inbox, or in the temporary folder. Only those are deleted after
// import. Documents is the shared folder, so a file of the user's there is
// never taken for one.
static BOOL url_is_ios_copy(NSURL *url) {
    return url_is_inside(url, documents_inbox()) ||
            url_is_inside(url, [NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES]);
}

void inbound_files_open_url_contexts(NSSet<UIOpenURLContext *> *contexts) {
    NSMutableArray<TermiosInboundItem *> *items = [NSMutableArray array];
    for (UIOpenURLContext *context in contexts) {
        // termios:// URLs are callbacks for guest commands and never carry
        // content; only file URLs, which iOS hands over after the user chose
        // Termios, are imported.
        if (!context.URL.isFileURL)
            continue;
        TermiosInboundItem *item = [TermiosInboundItem new];
        item.url = context.URL;
        item.securityScoped = context.options.openInPlace;
        item.owned = !item.securityScoped && url_is_ios_copy(context.URL);
        [items addObject:item];
    }
    import_items(items, @[]);
}

// --- Notice ---

void inbound_files_import_for_self_test(NSURL *url) {
    TermiosInboundItem *item = [TermiosInboundItem new];
    item.url = url;
    item.name = url.lastPathComponent;
    item.owned = YES;
    import_items(@[item], @[]);
}

static UIWindow *foreground_window(void) {
    UIWindow *found = nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (scene.activationState != UISceneActivationStateForegroundActive ||
                ![scene isKindOfClass:UIWindowScene.class])
            continue;
        for (UIWindow *window in ((UIWindowScene *) scene).windows) {
            if (guest_policy_owns_window(window))
                continue;
            if (window.isKeyWindow || found == nil)
                found = window;
        }
    }
    return found;
}

@interface TermiosNoticeView : UIView
@property UILabel *label;
@property NSString *pathToCopy;
@property UIButton *pathButton, *closeButton; // nil for a line about the screen
@property NSTimeInterval shownAt;
@property (weak) UIView *above;
@property CGFloat windowWidth; // it was laid out for
@end

static void notice_closed(TermiosNoticeView *notice);

@implementation TermiosNoticeView

- (UIButton *)addButton:(NSString *)title action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:title forState:UIControlStateNormal];
    button.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [self addSubview:button];
    return button;
}

- (instancetype)initWithText:(NSString *)text pathToCopy:(NSString *)pathToCopy closes:(BOOL)closes {
    if (self = [super initWithFrame:CGRectZero]) {
        self.pathToCopy = pathToCopy;
        self.shownAt = NSProcessInfo.processInfo.systemUptime;
        self.backgroundColor = UIColor.secondarySystemBackgroundColor;
        self.layer.cornerRadius = 12;
        self.layer.borderWidth = 1;
        self.layer.borderColor = UIColor.separatorColor.CGColor;
        self.label = [UILabel new];
        self.label.numberOfLines = 0;
        self.label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
        self.label.textColor = UIColor.labelColor;
        self.label.text = text;
        [self addSubview:self.label];
        // Any change of the window's size changes this view's, and with it
        // its layout (layoutSubviews).
        self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleLeftMargin |
                UIViewAutoresizingFlexibleRightMargin;
        if (pathToCopy != nil)
            self.pathButton = [self addButton:@"Copy Path" action:@selector(copyPath)];
        if (closes)
            self.closeButton = [self addButton:@"Close" action:@selector(close)];
    }
    return self;
}

- (BOOL)takesTaps {
    return notice_takes_taps(self.shownAt, NSProcessInfo.processInfo.systemUptime);
}

- (void)copyPath {
    if (!self.takesTaps)
        return;
    UIPasteboard.generalPasteboard.string = self.pathToCopy;
    // What the notice says stays readable.
    [self.pathButton setTitle:@"Copied" forState:UIControlStateNormal];
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification,
            [NSString stringWithFormat:@"Copied %@", guest_clean_line(self.pathToCopy, 300)]);
}

- (void)close {
    if (self.takesTaps)
        notice_closed(self);
}

// The window was turned or resized: a notice that stays may live through it.
- (void)layoutSubviews {
    [super layoutSubviews];
    UIWindow *window = self.window;
    if (window != nil && window.bounds.size.width != self.windowWidth)
        [self layoutInWindow:window below:self.above];
}

// Below any standing banner of a guest command (GuestBanner.h), which must
// stay in sight.
- (void)layoutInWindow:(UIWindow *)window below:(UIView *)above {
    self.above = above;
    self.windowWidth = window.bounds.size.width;
    CGFloat width = MIN(window.bounds.size.width - 32, 560);
    CGSize size = [self.label sizeThatFits:CGSizeMake(width - 24, CGFLOAT_MAX)];
    CGFloat y = guest_banner_bottom(window, window.safeAreaInsets.top + 8);
    if (above.window == window)
        y = MAX(y, CGRectGetMaxY(above.frame) + 8);
    // The buttons in a row of their own at the right, 44 points high.
    CGFloat row = self.closeButton != nil ? 44 : 0, right = width - 4;
    self.frame = CGRectMake((window.bounds.size.width - width) / 2, y, width, size.height + (row > 0 ? 10 + row : 20));
    self.label.frame = CGRectMake(12, 10, width - 24, size.height);
    for (UIButton *button in [self.closeButton != nil ? @[self.closeButton] : @[]
            arrayByAddingObjectsFromArray:self.pathButton != nil ? @[self.pathButton] : @[]]) {
        CGFloat wide = MAX([button sizeThatFits:CGSizeMake(width / 2, row)].width + 16, 60);
        button.frame = CGRectMake(right - wide, size.height + 10, wide, row);
        right -= wide;
    }
}

@end

// Results not shown yet, all in the next notice. Main thread, as everything
// here.
static NSArray<NSString *> *waiting_landed;
static NSMutableArray<NSString *> *waiting_failures, *waiting_warnings, *waiting_notes;
// The notices on screen: one that stays until it is closed, and below it one
// that leaves by itself, whose place a new one takes.
static __weak TermiosNoticeView *kept_notice, *brief_notice;

static void take_notice_away(TermiosNoticeView *notice, double seconds) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (seconds * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        [UIView animateWithDuration:0.25 animations:^{
            notice.alpha = 0;
        } completion:^(BOOL finished) {
            [notice removeFromSuperview];
        }];
    });
}

static void put_notice(UIWindow *window, NSString *text, NSString *pathToCopy, BOOL kept, BOOL closes) {
    [(kept ? kept_notice : brief_notice) removeFromSuperview];
    TermiosNoticeView *notice = [[TermiosNoticeView alloc] initWithText:text pathToCopy:pathToCopy closes:closes];
    if (kept)
        kept_notice = notice;
    else
        brief_notice = notice;
    [notice layoutInWindow:window below:kept ? nil : kept_notice];
    notice.alpha = 0;
    [window addSubview:notice];
    // One that leaves by itself moves out of the way of one that stays.
    if (kept && brief_notice.window == window)
        [brief_notice layoutInWindow:window below:notice];
    guest_banners_to_front();
    [UIView animateWithDuration:0.25 animations:^{
        notice.alpha = 1;
    }];
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, text);
    if (!kept)
        take_notice_away(notice, INBOUND_NOTICE_SECONDS);
}

static void add_notice_lines(NSMutableArray<NSString *> *lines, NSArray<NSString *> *texts, NSString *format) {
    NSUInteger listed = notice_lines_listed(texts.count);
    for (NSString *text in [texts subarrayWithRange:NSMakeRange(0, listed)])
        [lines addObject:[NSString stringWithFormat:format, guest_clean_line(text, 300)]];
    if (texts.count > listed)
        [lines addObject:[NSString stringWithFormat:format, [NSString stringWithFormat:@"and %lu more",
                (unsigned long) (texts.count - listed)]]];
}

// Shows what waits, when a window is active (NoticeHold.h).
static void show_waiting_notice(void) {
    UIWindow *window = foreground_window();
    BOOL keep = waiting_failures.count > 0 || waiting_warnings.count > 0;
    BOOL waiting = keep || waiting_landed.count > 0 || waiting_notes.count > 0;
    enum notice_step step = notice_next(waiting, keep, window != nil, kept_notice.window != nil);
    if (step == NOTICE_WAIT)
        return;
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSString *pathToCopy = nil;
    if (waiting_landed.count == 1) {
        pathToCopy = waiting_landed[0];
        [lines addObject:[NSString stringWithFormat:@"Saved in Linux as %@",
                guest_clean_line(pathToCopy, 300)]];
    } else if (waiting_landed.count > 1) {
        pathToCopy = waiting_landed[0].stringByDeletingLastPathComponent;
        [lines addObject:[NSString stringWithFormat:@"Saved %lu files in Linux in %@",
                (unsigned long) waiting_landed.count, guest_clean_line(pathToCopy, 300)]];
    }
    add_notice_lines(lines, waiting_failures, @"Not imported: %@");
    add_notice_lines(lines, waiting_warnings, @"%@");
    add_notice_lines(lines, waiting_notes, @"%@");
    waiting_landed = nil;
    waiting_failures = waiting_warnings = waiting_notes = nil;
    put_notice(window, [lines componentsJoinedByString:@"\n"], pathToCopy, step == NOTICE_SHOW_KEPT,
            keep || pathToCopy != nil);
}

static void notice_closed(TermiosNoticeView *notice) {
    BOOL kept = kept_notice == notice;
    if (kept)
        kept_notice = nil;
    take_notice_away(notice, 0);
    if (!kept)
        return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        show_waiting_notice();
    });
}

static NSMutableArray<NSString *> *with_waiting(NSMutableArray<NSString *> *waiting, NSArray<NSString *> *texts) {
    NSMutableArray<NSString *> *all = waiting ?: [NSMutableArray array];
    for (NSString *text in texts) {
        if (all.count < NOTICE_WAITING_MAX)
            [all addObject:text];
    }
    return all;
}

void inbound_files_show_notice(NSString *text) {
    // About what is on screen now, so it does not wait behind a notice that
    // stays.
    UIWindow *window = foreground_window();
    if (window != nil && text.length > 0) {
        NSLog(@"inbound files: %@", text);
        put_notice(window, guest_clean_line(text, 300), nil, NO, NO);
        return;
    }
    show_notice(@[], @[], @[], text.length > 0 ? @[text] : @[]);
}

static void show_notice(NSArray<NSString *> *landed, NSArray<NSString *> *failures, NSArray<NSString *> *warnings,
        NSArray<NSString *> *notes) {
    NSLog(@"inbound files: %lu saved, not imported: %@, notes: %@", (unsigned long) landed.count, failures,
            [warnings arrayByAddingObjectsFromArray:notes]);
    if (landed.count > 0)
        guest_activity_record(@"Files received", guest_activity_escape(landed.count == 1 ? landed[0] :
                landed[0].stringByDeletingLastPathComponent), @"allowed: sent by the user from another app", @"iOS", YES);
    // A few of them: the log also holds what programs were refused.
    for (NSString *failure in [failures subarrayWithRange:NSMakeRange(0, MIN(failures.count, (NSUInteger) 10))])
        guest_activity_record(@"File not received", guest_activity_escape(failure), @"failed: not imported", @"iOS", NO);
    for (NSString *warning in [warnings subarrayWithRange:NSMakeRange(0, MIN(warnings.count, (NSUInteger) 10))])
        guest_activity_record(@"Files received", guest_activity_escape(warning),
                @"allowed: received with any location it holds", @"iOS", YES);
    waiting_landed = [(waiting_landed ?: @[]) arrayByAddingObjectsFromArray:landed];
    waiting_failures = with_waiting(waiting_failures, failures);
    waiting_warnings = with_waiting(waiting_warnings, warnings);
    waiting_notes = with_waiting(waiting_notes, notes);
    show_waiting_notice();
}

// --- Drops on the terminal ---

// The type to load an item as a file, or nil for text, links and other
// content without a file behind it.
static NSString *file_type_for_provider(NSItemProvider *provider) {
    for (NSString *identifier in provider.registeredTypeIdentifiers) {
        UTType *type = [UTType typeWithIdentifier:identifier];
        if (type == nil || [type conformsToType:UTTypeURL])
            continue;
        if ([type conformsToType:UTTypeDirectory])
            return identifier;
        if ([type conformsToType:UTTypeData] && (provider.suggestedName.length > 0 || ![type conformsToType:UTTypeText]))
            return identifier;
    }
    return nil;
}

#define DROP_TEXT_LIMIT ((NSUInteger) 1 << 20)

// The one place dropped text reaches the terminal: as a paste through the
// terminal view, which uses bracketed paste mode when the program asked for
// it and applies the same checks as a paste from the clipboard, never as
// keystrokes. The drop target is the terminal's web view, inside the
// TerminalView.
static void paste_dropped_text(UIView *web_view, NSString *text) {
    if (text.length == 0)
        return;
    if (text.length > DROP_TEXT_LIMIT) {
        dispatch_async(dispatch_get_main_queue(), ^{
            show_notice(@[], @[@"the dropped text is too long to paste"], @[], @[]);
        });
        return;
    }
    dispatch_block_t paste = ^{
        for (UIView *view = web_view; view != nil; view = view.superview) {
            if ([view isKindOfClass:TerminalView.class]) {
                [(TerminalView *) view pasteText:text];
                return;
            }
        }
    };
    if (NSThread.isMainThread)
        paste();
    else
        dispatch_async(dispatch_get_main_queue(), paste);
}

@interface TermiosDropTarget : NSObject <UIDropInteractionDelegate>
@end

@implementation TermiosDropTarget

- (BOOL)dropInteraction:(UIDropInteraction *)interaction canHandleSession:(id<UIDropSession>)session {
    for (UIDragItem *item in session.items) {
        if (file_type_for_provider(item.itemProvider) != nil)
            return YES;
    }
    return [session canLoadObjectsOfClass:NSString.class];
}

- (UIDropProposal *)dropInteraction:(UIDropInteraction *)interaction sessionDidUpdate:(id<UIDropSession>)session {
    return [[UIDropProposal alloc] initWithDropOperation:UIDropOperationCopy];
}

- (void)dropInteraction:(UIDropInteraction *)interaction performDrop:(id<UIDropSession>)session {
    BOOL files = NO;
    for (UIDragItem *item in session.items)
        files = files || file_type_for_provider(item.itemProvider) != nil;
    if (!files) {
        // Text alone is pasted; the completion runs on the main queue.
        UIView *view = interaction.view;
        [session loadObjectsOfClass:NSString.class completion:^(NSArray<__kindof id<NSItemProviderReading>> *objects) {
            paste_dropped_text(view, [objects componentsJoinedByString:@"\n"]);
        }];
        return;
    }
    NSURL *staging = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:
            [@"termios-drop-" stringByAppendingString:NSUUID.UUID.UUIDString] isDirectory:YES];
    NSError *stagingError = nil;
    if (![NSFileManager.defaultManager createDirectoryAtURL:staging withIntermediateDirectories:YES attributes:nil error:&stagingError]) {
        show_notice(@[], @[[NSString stringWithFormat:@"what was dropped: %@",
                stagingError.localizedDescription ?: @"no temporary folder"]], @[], @[]);
        return;
    }
    // Until the items are staged and the import has its own.
    TermiosImportTime *time = [TermiosImportTime new];
    dispatch_group_t group = dispatch_group_create();
    NSMutableArray<TermiosInboundItem *> *items = [NSMutableArray array];
    NSMutableArray<NSString *> *unreadable = [NSMutableArray array]; // with items
    for (UIDragItem *dragItem in session.items) {
        NSItemProvider *provider = dragItem.itemProvider;
        NSString *type = file_type_for_provider(provider);
        if (type == nil)
            continue;
        NSString *suggested = provider.suggestedName;
        NSString *extension = [UTType typeWithIdentifier:type].preferredFilenameExtension;
        if (suggested.length > 0 && suggested.pathExtension.length == 0 && extension.length > 0)
            suggested = [suggested stringByAppendingPathExtension:extension];
        dispatch_group_enter(group);
        // The loaded file is removed when the handler returns, so it is moved
        // to the staging directory first.
        [provider loadFileRepresentationForTypeIdentifier:type completionHandler:^(NSURL *url, NSError *error) {
            NSString *problem = nil;
            if (url != nil) {
                NSURL *copy = [[staging URLByAppendingPathComponent:NSUUID.UUID.UUIDString isDirectory:YES]
                        URLByAppendingPathComponent:usable_name(suggested.length > 0 ? suggested : url.lastPathComponent)];
                [NSFileManager.defaultManager createDirectoryAtURL:copy.URLByDeletingLastPathComponent
                                       withIntermediateDirectories:YES attributes:nil error:nil];
                NSError *copyError = nil;
                if ([NSFileManager.defaultManager copyItemAtURL:url toURL:copy error:&copyError]) {
                    TermiosInboundItem *item = [TermiosInboundItem new];
                    item.url = copy;
                    @synchronized (items) {
                        [items addObject:item];
                    }
                } else {
                    problem = copyError.localizedDescription ?: @"cannot be copied";
                }
            } else {
                NSLog(@"inbound files: dropped item not loaded: %@", error);
                problem = error.localizedDescription ?: @"cannot be read";
            }
            if (problem != nil) {
                @synchronized (items) {
                    [unreadable addObject:[NSString stringWithFormat:@"%@: %@",
                            suggested.length > 0 ? suggested : @"a dropped item", problem]];
                }
            }
            dispatch_group_leave(group);
        }];
    }
    dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        if (items.count > 0 || unreadable.count > 0)
            import_items(items, unreadable);
        // Imports run in order on their queue; the staging copies go after.
        dispatch_async(inbound_queue(), ^{
            [NSFileManager.defaultManager removeItemAtURL:staging error:nil];
            [time end];
        });
    });
}

@end

static TermiosDropTarget *drop_target;

// Drops go to the deepest view with a drop interaction that accepts them.
// WebKit's own interaction inside the terminal's web view would take every
// drop and do nothing with files, so it is removed and Termios's is added to
// the web view.
static void install_drop(UIView *view) {
    if ([view isKindOfClass:WKWebView.class]) {
        BOOL installed = NO;
        for (id<UIInteraction> interaction in view.interactions) {
            if ([interaction isKindOfClass:UIDropInteraction.class] &&
                    ((UIDropInteraction *) interaction).delegate == drop_target)
                installed = YES;
        }
        NSMutableArray<UIView *> *pending = [view.subviews mutableCopy];
        while (pending.count > 0) {
            UIView *inner = pending.lastObject;
            [pending removeLastObject];
            for (id<UIInteraction> interaction in inner.interactions.copy) {
                if ([interaction isKindOfClass:UIDropInteraction.class])
                    [inner removeInteraction:interaction];
            }
            [pending addObjectsFromArray:inner.subviews];
        }
        if (!installed)
            [view addInteraction:[[UIDropInteraction alloc] initWithDelegate:drop_target]];
        return;
    }
    for (UIView *subview in view.subviews)
        install_drop(subview);
}

// Each terminal session has its own web view, swapped in when the session
// changes; the drop target follows the controller's terminal property.
@interface TermiosTerminalWatcher : NSObject
@property (weak) UIViewController *controller;
@end

@implementation TermiosTerminalWatcher

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary *)change
                       context:(void *)context {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIViewController *controller = self.controller;
        if (controller.isViewLoaded)
            install_drop(controller.view);
    });
}

@end

static char terminal_watcher_key;

static void install_drops_in_scene(UIScene *scene) {
    if (![scene isKindOfClass:UIWindowScene.class])
        return;
    for (UIWindow *window in ((UIWindowScene *) scene).windows) {
        UIViewController *root = window.rootViewController;
        if (![root isKindOfClass:TerminalViewController.class])
            continue;
        if (objc_getAssociatedObject(root, &terminal_watcher_key) == nil) {
            // Kept as long as the controller; observations of a released
            // object are removed by the system (iOS 11 and later).
            TermiosTerminalWatcher *watcher = [TermiosTerminalWatcher new];
            watcher.controller = root;
            objc_setAssociatedObject(root, &terminal_watcher_key, watcher, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            [root addObserver:watcher forKeyPath:@"terminal" options:0 context:NULL];
        }
        if (root.isViewLoaded)
            install_drop(root.view);
    }
}

// --- Copies left in Documents/Inbox ---
//
// A copy iOS put in Documents/Inbox for an import that failed stays there for
// INBOUND_KEEP_FAILED_DAYS, where the Files app shows it, and is then
// deleted. Documents is the shared folder: the user, the Files app and guest
// programs write there too, also into a folder named Inbox. So the app
// records each copy it leaves (name and identity, in Application Support) and
// deletes only those, and only while each is still the item it recorded
// (guest_inbox_expired). Nothing else in Inbox is ever deleted. Runs on the
// import queue.

static NSURL *inbox_records_file(void) {
    NSURL *support = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory
            inDomain:NSUserDomainMask appropriateForURL:nil create:YES error:nil];
    return [support URLByAppendingPathComponent:@"Inbox copies.plist"];
}

static NSDictionary *item_identity(NSURL *url) {
    struct stat st;
    if (lstat(url.fileSystemRepresentation, &st) < 0)
        return nil;
    return @{
        @"inode": @((unsigned long long) st.st_ino),
        @"size": @((long long) st.st_size),
        @"modified": @((double) st.st_mtimespec.tv_sec + st.st_mtimespec.tv_nsec / 1e9),
    };
}

static NSArray *read_inbox_records(void) {
    NSURL *file = inbox_records_file();
    NSArray *records = file != nil ? [NSArray arrayWithContentsOfURL:file error:nil] : nil;
    return records ?: @[];
}

static void write_inbox_records(NSArray *records) {
    NSURL *file = inbox_records_file();
    if (file == nil)
        return;
    if (records.count == 0)
        [NSFileManager.defaultManager removeItemAtURL:file error:nil];
    else
        [records writeToURL:file error:nil];
}

static void record_failed_copy(NSURL *url) {
    NSURL *inbox = documents_inbox();
    NSURL *resolved = url.URLByResolvingSymlinksInPath;
    // Only items directly in Documents/Inbox; the temporary folder is
    // emptied by iOS.
    if (![resolved.URLByDeletingLastPathComponent.path isEqualToString:inbox.path])
        return;
    NSDictionary *record = guest_inbox_record(resolved.lastPathComponent, item_identity(resolved), NSDate.date);
    if (record == nil)
        return;
    write_inbox_records([read_inbox_records() arrayByAddingObject:record]);
}

static void remove_old_inbox_copies(void) {
    NSArray *records = read_inbox_records();
    if (records.count == 0)
        return;
    NSURL *inbox = documents_inbox();
    NSMutableDictionary<NSString *, NSDictionary *> *current = [NSMutableDictionary dictionary];
    for (NSDictionary *record in records) {
        NSString *name = [record isKindOfClass:NSDictionary.class] ? record[@"name"] : nil;
        if (![name isKindOfClass:NSString.class] || [name rangeOfString:@"/"].location != NSNotFound)
            continue;
        NSDictionary *identity = item_identity([inbox URLByAppendingPathComponent:name]);
        if (identity != nil)
            current[name] = identity;
    }
    NSArray<NSDictionary *> *keep = nil;
    NSArray<NSString *> *expired = guest_inbox_expired(records, current, NSDate.date,
            INBOUND_KEEP_FAILED_DAYS * 24 * 60 * 60, &keep);
    for (NSString *name in expired)
        [NSFileManager.defaultManager removeItemAtURL:[inbox URLByAppendingPathComponent:name] error:nil];
    write_inbox_records(keep);
}

void inbound_files_scene_connected(UIScene *scene, NSSet<UIOpenURLContext *> *contexts) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_async(inbound_queue(), ^{
            remove_old_inbox_copies();
            remove_unfinished_imports();
        });
        drop_target = [TermiosDropTarget new];
        // The terminal's web view exists once the scene is active, and a new
        // session can bring a new one.
        [NSNotificationCenter.defaultCenter addObserverForName:UISceneDidActivateNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *notification) {
            install_drops_in_scene(notification.object);
            show_waiting_notice();
            // Linux may not have been running when the scene connected.
            dispatch_async(inbound_queue(), ^{
                remove_unfinished_imports();
                tell_unfinished_imports();
            });
        }];
    });
    inbound_files_open_url_contexts(contexts);
}

#endif
