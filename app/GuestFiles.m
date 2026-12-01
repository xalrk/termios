// termios files, mounts, export and quicklook: files between the Files app and
// the guest. Arguments and printed paths are guest paths.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuickLook/QuickLook.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestFiles.h"
#import "InboundFiles.h"
#import "iOSFS.h"
#include "kernel/fs.h"
#include "fs/path.h"

#define TEXT_SNIFF_BYTES 4096
// Mount table changes on the main thread are quick; this only bounds a stall.
#define MAIN_THREAD_SECONDS 30

bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size);

// --- Paths ---

// The normalized absolute guest path an argument names; relative arguments
// are relative to the guest working directory. out holds MAX_PATH bytes.
static bool argument_guest_path(const char *argument, char *out) {
    if (path_normalize(AT_PWD, argument, out, N_SYMLINK_NOFOLLOW) < 0)
        return false;
    if (out[0] == '\0')
        strcpy(out, "/");
    return true;
}

static NSString *display_path(const char *argument) {
    char guest[MAX_PATH];
    return argument_guest_path(argument, guest) ? guest_string(guest) : guest_string(argument);
}

static bool guest_directory_exists(const char *path) {
    struct statbuf info;
    return generic_statat(AT_PWD, path, &info, true) == 0 && (info.mode & S_IFMT) == S_IFDIR;
}

// --- Mount descriptions ---

static NSDictionary *mount_json(NSDictionary<NSString *, id> *mount) {
    return @{
        @"name": mount[@"name"],
        @"display_name": mount[@"displayName"],
        @"host_path": mount[@"path"],
        @"path": mount[@"mountPoint"],
        @"kind": mount[@"kind"],
        @"read_only": mount[@"readOnly"],
        @"mounted": mount[@"mounted"],
        @"stale": mount[@"renewed"],
        @"error": mount[@"error"] ?: [NSNull null],
    };
}

static NSArray<NSDictionary *> *mounts_json(NSArray<NSDictionary<NSString *, id> *> *mounts) {
    NSMutableArray<NSDictionary *> *result = [NSMutableArray array];
    for (NSDictionary<NSString *, id> *mount in mounts)
        [result addObject:mount_json(mount)];
    return result;
}

// Adds a mount on the main thread, where the mount table lives.
static NSDictionary<NSString *, id> *add_mount(NSURL *url, NSString *point, bool read_only, NSString **failure) {
    __block NSDictionary<NSString *, id> *mount = nil;
    __block NSString *message = nil;
    if (!guest_on_main(MAIN_THREAD_SECONDS, ^{
        NSError *error = nil;
        mount = iosfs_add_external_mount(url, point, read_only, &error);
        message = error.localizedDescription;
    })) {
        *failure = @"the app did not respond";
        return nil;
    }
    if (mount == nil)
        *failure = message ?: @"the item could not be mounted";
    return mount;
}

// --- Document picker ---

@interface TermiosPickSession : NSObject <UIDocumentPickerDelegate, UIAdaptivePresentationControllerDelegate>
@property (copy) void (^finish)(int);
@property NSArray<NSURL *> *urls;
@end

@implementation TermiosPickSession

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    self.urls = urls;
    self.finish(urls.count > 0 ? 0 : 1);
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    self.finish(1);
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    self.finish(1);
}

@end

// Presents the picker that make returns (called on the main thread) and
// waits for it; the session receives the picked URLs.
static int run_picker(TermiosPickSession *session, double timeout, int stderr_fd, const char *name,
        UIDocumentPickerViewController *(^make)(void)) {
    return guest_run_ui(timeout, stderr_fd, name, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        session.finish = finish;
        UIDocumentPickerViewController *picker = make();
        picker.delegate = session;
        picker.presentationController.delegate = session;
        [presenter presentViewController:picker animated:YES completion:nil];
        return picker;
    }, NULL);
}

// --- termios files ---

static UTType *type_for_argument(NSString *text) {
    if ([text containsString:@"/"])
        return [UTType typeWithMIMEType:text];
    if ([text containsString:@"."])
        return [UTType typeWithIdentifier:text];
    return [UTType typeWithFilenameExtension:text];
}

static void pick_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [-m] [-t TYPE]... [--to DIR | --in-place [--ro]] [-T SECONDS]\n"
            "       %s -d [--at PATH] [--ro] [-T SECONDS]\n", name, name);
}

int guest_files_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        pick_usage(stdout_fd, name);
        dprintf(stdout_fd, "Picks files or a folder with the system document picker and prints JSON.\n"
                "  -m          pick several files\n"
                "  -t TYPE     offer only this type: an extension, a type identifier or a MIME type\n"
                "  --to DIR    copy the files into DIR (default: the current directory)\n"
                "  --in-place  mount each file at /mnt/NAME instead of copying it\n"
                "  -d          mount a folder at /mnt/NAME, or at PATH with --at\n"
                "  --ro        mount read-only\n"
                "  -T SEC      give up after this long\n");
        return 0;
    }
    bool folder = false, multiple = false, in_place = false, read_only = false;
    const char *at = NULL, *to = NULL;
    double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    @autoreleasepool {
        NSMutableArray<UTType *> *types = [NSMutableArray array];
        for (int i = 1; i < argc; i++) {
            const char *arg = argv[i];
            if (strcmp(arg, "-d") == 0) {
                folder = true;
            } else if (strcmp(arg, "-m") == 0) {
                multiple = true;
            } else if (strcmp(arg, "--in-place") == 0) {
                in_place = true;
            } else if (strcmp(arg, "--ro") == 0) {
                read_only = true;
            } else if (strcmp(arg, "-t") == 0 && i + 1 < argc) {
                for (NSString *text in [guest_string(argv[++i]) componentsSeparatedByString:@","]) {
                    UTType *type = text.length > 0 ? type_for_argument(text) : nil;
                    if (type == nil) {
                        dprintf(stderr_fd, "%s: unknown type: %s\n", name, text.UTF8String);
                        return GUEST_EXIT_USAGE;
                    }
                    [types addObject:type];
                }
            } else if (strcmp(arg, "--at") == 0 && i + 1 < argc) {
                at = argv[++i];
            } else if (strcmp(arg, "--to") == 0 && i + 1 < argc) {
                to = argv[++i];
            } else if (strcmp(arg, "-T") == 0 && i + 1 < argc && guest_parse_timeout(argv[i + 1], &timeout)) {
                i++;
            } else {
                pick_usage(stderr_fd, name);
                return GUEST_EXIT_USAGE;
            }
        }
        bool conflict = folder ? (multiple || in_place || to != NULL || types.count > 0) :
                (at != NULL || (in_place && to != NULL) || (read_only && !in_place));
        if (conflict) {
            pick_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }

        // Check the destination before the picker appears.
        char destination[MAX_PATH] = "";
        NSString *point = nil;
        if (folder && at != NULL) {
            if (!argument_guest_path(at, destination)) {
                dprintf(stderr_fd, "%s: not a usable path: %s\n", name, at);
                return GUEST_EXIT_USAGE;
            }
            point = guest_string(destination);
            __block NSString *problem = @"the app did not respond";
            guest_on_main(MAIN_THREAD_SECONDS, ^{
                problem = iosfs_external_mount_point_problem(point);
            });
            if (problem != nil) {
                dprintf(stderr_fd, "%s: %s\n", name, problem.UTF8String);
                return GUEST_EXIT_USAGE;
            }
        } else if (!folder && !in_place) {
            const char *dir = to != NULL ? to : ".";
            if (!argument_guest_path(dir, destination) || !guest_directory_exists(destination)) {
                dprintf(stderr_fd, "%s: not a directory: %s\n", name, dir);
                return GUEST_EXIT_USAGE;
            }
        }

        // Permission check point: capability "files.pick", target the guest
        // directory (or "in-place", or "folder" with -d), after parsing and
        // the destination checks and before the picker is shown.
        // Imports take copies that iOS makes, already downloaded; mounts open
        // the original with security-scoped access.
        NSArray<UTType *> *content = folder ? @[UTTypeFolder] : types.count > 0 ? types : @[UTTypeItem];
        BOOL copy = !folder && !in_place;
        TermiosPickSession *session = [TermiosPickSession new];
        int status = run_picker(session, timeout, stderr_fd, name, ^UIDocumentPickerViewController *{
            UIDocumentPickerViewController *picker =
                    [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:content asCopy:copy];
            picker.allowsMultipleSelection = multiple;
            picker.shouldShowFileExtensions = YES;
            return picker;
        });
        if (status != 0) {
            for (NSURL *url in session.urls) {
                if (copy)
                    [NSFileManager.defaultManager removeItemAtURL:url error:nil];
            }
            return status;
        }

        if (folder) {
            // Permission check point: capability "files.mount", target the
            // picked folder's display name and the mount point, after the
            // pick and before the folder is mounted.
            NSString *failure = nil;
            NSDictionary<NSString *, id> *mount = add_mount(session.urls.firstObject, point, read_only, &failure);
            if (mount == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
                return 1;
            }
            guest_print_json(stdout_fd, mount_json(mount));
            return 0;
        }

        NSMutableArray<NSString *> *paths = [NSMutableArray array];
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        bool failed = false;
        // Permission check point (with --in-place): capability "files.mount",
        // target each picked file's name, before it is mounted.
        for (NSURL *url in session.urls) {
            NSString *failure = nil;
            if (in_place) {
                NSDictionary<NSString *, id> *mount = add_mount(url, nil, read_only, &failure);
                if (mount != nil) {
                    [paths addObject:mount[@"mountPoint"]];
                    [names addObject:mount[@"name"]];
                }
            } else if (!guest_cancelled()) {
                NSString *path = inbound_copy_into_guest(url, guest_string(destination), nil, false, -1, -1,
                        ^bool { return guest_cancelled(); }, &failure);
                if (path != nil)
                    [paths addObject:path];
                [NSFileManager.defaultManager removeItemAtURL:url error:nil];
            } else {
                [NSFileManager.defaultManager removeItemAtURL:url error:nil];
                continue;
            }
            if (failure != nil) {
                dprintf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
                failed = true;
            }
        }
        if (in_place)
            guest_print_json(stdout_fd, @{@"files": paths, @"mounts": names});
        else
            guest_print_json(stdout_fd, @{@"files": paths});
        return failed ? 1 : 0;
    }
}

// --- termios mounts ---

static void mounts_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [list] | remove NAME | refresh\n", name);
}

int guest_mounts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        mounts_usage(stdout_fd, name);
        dprintf(stdout_fd, "Lists the folders and files mounted from the Files app as JSON, removes\n"
                "one by name or mount point, or resolves every bookmark again.\n");
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "list";
    bool list = strcmp(action, "list") == 0 && argc <= 2;
    bool refresh = strcmp(action, "refresh") == 0 && argc == 2;
    bool removing = strcmp(action, "remove") == 0 && argc == 3;
    if (!list && !refresh && !removing) {
        mounts_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "files.mount", target the action
    // and, for remove, the mount name, after parsing and before the table is
    // read or changed.
    @autoreleasepool {
        if (!removing) {
            __block NSArray<NSDictionary<NSString *, id> *> *mounts = nil;
            if (!guest_on_main(MAIN_THREAD_SECONDS, ^{
                mounts = refresh ? iosfs_refresh_external_mounts() : iosfs_external_folder_mounts();
            })) {
                dprintf(stderr_fd, "%s: the app did not respond\n", name);
                return 1;
            }
            guest_print_json(stdout_fd, @{@"mounts": mounts_json(mounts)});
            if (refresh) {
                for (NSDictionary<NSString *, id> *mount in mounts) {
                    if (mount[@"error"] != nil)
                        return 1;
                }
            }
            return 0;
        }

        NSString *target = guest_string(argv[2]);
        char guest[MAX_PATH];
        NSString *path = argument_guest_path(argv[2], guest) ? guest_string(guest) : nil;
        __block NSString *removed = nil;
        guest_on_main(MAIN_THREAD_SECONDS, ^{
            NSDictionary<NSString *, id> *match = nil;
            for (NSDictionary<NSString *, id> *mount in iosfs_external_folder_mounts()) {
                if ([mount[@"name"] isEqualToString:target]) {
                    match = mount;
                    break;
                }
                if (path != nil && [mount[@"mountPoint"] isEqualToString:path])
                    match = mount;
            }
            if (match != nil && iosfs_remove_external_folder_mount(match[@"name"]))
                removed = match[@"name"];
        });
        if (removed == nil) {
            dprintf(stderr_fd, "%s: no mount named %s\n", name, argv[2]);
            return GUEST_EXIT_USAGE;
        }
        guest_print_json(stdout_fd, @{@"removed": removed});
        return 0;
    }
}

// --- termios export ---

static void export_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [--to-files] [-T SECONDS] FILE...\n", name);
}

int guest_export_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        export_usage(stdout_fd, name);
        dprintf(stdout_fd, "Saves copies of the files to a place the user picks in the Files app.\n"
                "--to-files names that destination, the only one, and may be left out.\n");
        return 0;
    }
    double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    int first = 1;
    bool options_ended = false;
    for (; first < argc; first++) {
        if (strcmp(argv[first], "--to-files") == 0)
            continue;
        if (strcmp(argv[first], "-T") == 0 && first + 1 < argc && guest_parse_timeout(argv[first + 1], &timeout)) {
            first++;
            continue;
        }
        if (strcmp(argv[first], "--") == 0) {
            first++;
            options_ended = true;
        }
        break;
    }
    if (first >= argc || (!options_ended && argv[first][0] == '-')) {
        export_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "files.export", target the file
    // names, after parsing and before any file is read.
    @autoreleasepool {
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        NSMutableArray<NSString *> *files = [NSMutableArray array];
        for (int i = first; i < argc; i++) {
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(argv[i], &error);
            if (copy == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                for (NSURL *done in copies)
                    guest_remove_temporary(done);
                return GUEST_EXIT_USAGE;
            }
            [copies addObject:copy];
            [files addObject:display_path(argv[i])];
        }
        TermiosPickSession *session = [TermiosPickSession new];
        int status = run_picker(session, timeout, stderr_fd, name, ^UIDocumentPickerViewController *{
            UIDocumentPickerViewController *picker =
                    [[UIDocumentPickerViewController alloc] initForExportingURLs:copies asCopy:YES];
            picker.shouldShowFileExtensions = YES;
            return picker;
        });
        for (NSURL *copy in copies)
            guest_remove_temporary(copy);
        if (status != 0)
            return status;
        NSMutableArray<NSString *> *saved = [NSMutableArray array];
        for (NSURL *url in session.urls)
            [saved addObject:url.lastPathComponent ?: @""];
        guest_print_json(stdout_fd, @{@"files": files, @"saved": saved});
        return 0;
    }
}

// --- termios quicklook ---

@interface TermiosQuickLookSession : NSObject <QLPreviewControllerDataSource, QLPreviewControllerDelegate>
@property NSArray<NSURL *> *items;
@property (copy) void (^finish)(int);
@end

@implementation TermiosQuickLookSession

- (NSInteger)numberOfPreviewItemsInPreviewController:(QLPreviewController *)controller {
    return (NSInteger) self.items.count;
}

- (id<QLPreviewItem>)previewController:(QLPreviewController *)controller previewItemAtIndex:(NSInteger)index {
    return self.items[(NSUInteger) index];
}

- (void)previewControllerDidDismiss:(QLPreviewController *)controller {
    self.finish(0);
}

@end

// Quick Look picks a viewer by file name extension, so a temporary copy of
// text without one is named NAME.txt.
static NSURL *name_text_copy(NSURL *copy) {
    if (copy.pathExtension.length > 0)
        return copy;
    NSFileHandle *handle = [NSFileHandle fileHandleForReadingFromURL:copy error:nil];
    NSData *head = [handle readDataUpToLength:TEXT_SNIFF_BYTES error:nil];
    [handle closeAndReturnError:nil];
    if (head == nil || memchr(head.bytes, 0, head.length) != NULL ||
            [[NSString alloc] initWithData:head encoding:NSUTF8StringEncoding] == nil)
        return copy;
    NSURL *renamed = [copy URLByAppendingPathExtension:@"txt"];
    return [NSFileManager.defaultManager moveItemAtURL:copy toURL:renamed error:nil] ? renamed : copy;
}

static void quicklook_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [-T SECONDS] FILE...\n", name);
}

int guest_quicklook_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        quicklook_usage(stdout_fd, name);
        dprintf(stdout_fd, "Previews the files with Quick Look and returns when the preview is closed.\n");
        return 0;
    }
    double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    int first = 1;
    if (first + 1 < argc && strcmp(argv[first], "-T") == 0 && guest_parse_timeout(argv[first + 1], &timeout))
        first += 2;
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (first >= argc) {
        quicklook_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "quicklook", target the file names,
    // after parsing and before any file is read.
    @autoreleasepool {
        NSMutableArray<NSURL *> *items = [NSMutableArray array];
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        for (int i = first; i < argc; i++) {
            // Files in a mounted folder are real files and are shown in place;
            // fakefs keeps content and metadata apart, so others are copied.
            const char *arg = argv[i];
            char guest[MAX_PATH], host[MAX_PATH];
            bool mounted = argument_guest_path(arg, guest) &&
                    fakefs_bind_mount_translate_path(guest, host, sizeof(host));
            NSURL *direct = mounted ? [NSURL fileURLWithPath:guest_string(host)] : nil;
            BOOL isDirectory = NO;
            if (mounted && direct.pathExtension.length > 0 &&
                    [NSFileManager.defaultManager fileExistsAtPath:direct.path isDirectory:&isDirectory] && !isDirectory) {
                [items addObject:direct];
                continue;
            }
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(arg, &error);
            if (copy == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                for (NSURL *done in copies)
                    guest_remove_temporary(done);
                return GUEST_EXIT_USAGE;
            }
            copy = name_text_copy(copy);
            [copies addObject:copy];
            [items addObject:copy];
        }
        __block BOOL unsupported = NO;
        TermiosQuickLookSession *session = [TermiosQuickLookSession new];
        int status = guest_run_ui(timeout, stderr_fd, name, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            NSMutableArray<NSURL *> *previewable = [NSMutableArray array];
            for (NSURL *item in items) {
                if ([QLPreviewController canPreviewItem:item])
                    [previewable addObject:item];
            }
            if (previewable.count == 0) {
                unsupported = YES;
                finish(1);
                return nil;
            }
            session.items = previewable;
            session.finish = finish;
            QLPreviewController *preview = [QLPreviewController new];
            preview.dataSource = session;
            preview.delegate = session;
            preview.modalPresentationStyle = UIModalPresentationFullScreen;
            [presenter presentViewController:preview animated:YES completion:nil];
            return preview;
        }, NULL);
        for (NSURL *copy in copies)
            guest_remove_temporary(copy);
        if (unsupported)
            dprintf(stderr_fd, "%s: Quick Look cannot show these files\n", name);
        return status;
    }
}

#endif
