// termios files, mounts, export and quicklook: files between the Files app and
// the guest. Arguments and printed paths are guest paths.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuickLook/QuickLook.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "GuestFiles.h"
#import "InboundFiles.h"
#import "iOSFS.h"
#include "MountPointPolicy.h"
#include "kernel/fs.h"
#include "kernel/task.h"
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
        @"builtin": @([mount[@"builtin"] boolValue]),
    };
}

static NSArray<NSDictionary *> *mounts_json(NSArray<NSDictionary<NSString *, id> *> *mounts) {
    NSMutableArray<NSDictionary *> *result = [NSMutableArray array];
    for (NSDictionary<NSString *, id> *mount in mounts)
        [result addObject:mount_json(mount)];
    return result;
}

// Adds a mount on the main thread, where the mount table lives.
static NSDictionary<NSString *, id> *add_mount(NSURL *url, NSString *point, bool read_only, bool confirmed,
        NSString **failure) {
    __block NSDictionary<NSString *, id> *mount = nil;
    __block NSString *message = nil;
    if (!guest_on_main(MAIN_THREAD_SECONDS, ^{
        NSError *error = nil;
        mount = iosfs_add_external_mount(url, point, read_only, confirmed, &error);
        message = error.localizedDescription;
    })) {
        *failure = @"the app did not respond in time; the item may still be mounted, see termios mounts list";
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

// --- Git settings for repositories on mounted folders ---

// Settings that keep git's view of a repository on a mounted folder in line
// with what other apps see there: modes and symbolic links made in the guest
// exist only for the guest, and change times on the host folder say little.
static NSArray<NSArray<NSString *> *> *git_profile_settings(bool ignore_case) {
    return @[@[@"fileMode", @"false"], @[@"symlinks", @"false"], @[@"trustctime", @"false"],
            @[@"ignoreCase", ignore_case ? @"true" : @"false"]];
}

// Whether the host folder treats names that differ only in case as one name.
static bool host_folder_ignores_case(NSString *folder) {
#ifdef _PC_CASE_SENSITIVE
    long sensitive = pathconf(folder.fileSystemRepresentation, _PC_CASE_SENSITIVE);
    if (sensitive >= 0)
        return sensitive == 0;
#endif
    NSString *probe = [folder stringByAppendingPathComponent:
            [@".termios-case-" stringByAppendingString:NSUUID.UUID.UUIDString.lowercaseString]];
    if (![NSData.data writeToFile:probe atomically:NO])
        return false;
    bool same = [NSFileManager.defaultManager fileExistsAtPath:[folder stringByAppendingPathComponent:
            probe.lastPathComponent.uppercaseString]];
    [NSFileManager.defaultManager removeItemAtPath:probe error:nil];
    return same;
}

// True when path is a real directory, not a link to one: settings are
// written only inside the mounted folder itself.
static bool real_directory(NSString *path) {
    struct stat st;
    return lstat(path.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode);
}

// Git repositories at the top of a folder or one level down (host paths),
// whose .git is a real directory and whose config, if any, a regular file.
static bool git_repository(NSString *path) {
    struct stat st;
    NSString *config = [path stringByAppendingPathComponent:@".git/config"];
    return real_directory(path) && real_directory([path stringByAppendingPathComponent:@".git"]) &&
            (lstat(config.fileSystemRepresentation, &st) < 0 ? errno == ENOENT : S_ISREG(st.st_mode));
}

static NSArray<NSString *> *git_repositories(NSString *folder) {
    if (git_repository(folder))
        return @[folder];
    NSMutableArray<NSString *> *found = [NSMutableArray array];
    NSArray<NSString *> *children = [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:nil];
    for (NSString *child in [children sortedArrayUsingSelector:@selector(compare:)]) {
        NSString *path = [folder stringByAppendingPathComponent:child];
        if (git_repository(path))
            [found addObject:path];
    }
    return found;
}

// Sets key in the first [section] of a git config file's text, keeping the
// rest; with append, adds the line unless the same line is there already.
static NSString *git_config_set(NSString *text, NSString *section, NSString *key, NSString *value, bool append) {
    NSMutableArray<NSString *> *lines = [[text ?: @"" componentsSeparatedByString:@"\n"] mutableCopy];
    if (lines.count > 0 && lines.lastObject.length == 0)
        [lines removeLastObject];
    NSString *header = [NSString stringWithFormat:@"[%@]", section.lowercaseString];
    NSString *line = [NSString stringWithFormat:@"\t%@ = %@", key, value];
    NSInteger start = -1, insert = -1, existing = -1;
    for (NSUInteger i = 0; i < lines.count; i++) {
        NSString *trimmed = [lines[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([trimmed hasPrefix:@"["]) {
            if (start >= 0)
                break;
            if ([trimmed.lowercaseString isEqualToString:header])
                start = insert = (NSInteger) i + 1;
            continue;
        }
        if (start < 0)
            continue;
        insert = (NSInteger) i + 1;
        NSString *name = [[trimmed componentsSeparatedByString:@"="].firstObject
                stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([name caseInsensitiveCompare:key] == NSOrderedSame &&
                (!append || [[trimmed stringByReplacingOccurrencesOfString:@" " withString:@""] isEqualToString:
                    [[line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet]
                        stringByReplacingOccurrencesOfString:@" " withString:@""]]))
            existing = (NSInteger) i;
    }
    if (existing >= 0 && !append)
        lines[(NSUInteger) existing] = line;
    else if (existing < 0 && start >= 0)
        [lines insertObject:line atIndex:(NSUInteger) insert];
    else if (existing < 0)
        [lines addObjectsFromArray:@[header, line]];
    return [[lines componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"];
}

// The home directory of the calling user, from the guest's /etc/passwd.
static NSString *caller_home(void) {
    NSString *error = nil;
    NSData *data = guest_read_file("/etc/passwd", (size_t) 1 << 20, &error);
    NSString *passwd = data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    for (NSString *line in [passwd componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count >= 7 && fields[2].longLongValue == (long long) current->euid && [fields[5] hasPrefix:@"/"])
            return fields[5];
    }
    return current->euid == 0 ? @"/root" : nil;
}

// Asks with an alert; 0 when the user chose the action.
static int ask_user(double timeout, int stderr_fd, const char *name, NSString *title, NSString *message,
        NSString *action_title, bool destructive) {
    return guest_run_ui(timeout, stderr_fd, name, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                message:message preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                handler:^(UIAlertAction *action) { finish(1); }]];
        [alert addAction:[UIAlertAction actionWithTitle:action_title
                style:destructive ? UIAlertActionStyleDestructive : UIAlertActionStyleDefault
                handler:^(UIAlertAction *action) { finish(0); }]];
        [presenter presentViewController:alert animated:YES completion:nil];
        return alert;
    }, NULL);
}

static int ask_git_profile(double timeout, int stderr_fd, const char *name, NSString *message) {
    return ask_user(timeout, stderr_fd, name, @"Git settings for the mounted folder", message, @"Apply", false);
}

// Offers the git settings for the repositories in a new mount and writes them
// to each repository's .git/config, and the repositories to safe.directory in
// the caller's ~/.gitconfig, when the user agrees. Returns the "git" member of
// the output.
static NSDictionary *apply_git_profile(NSDictionary<NSString *, id> *mount, double timeout, int stderr_fd,
        const char *name) {
    NSString *host = mount[@"path"], *point = mount[@"mountPoint"];
    NSArray<NSString *> *repositories = git_repositories(host);
    NSMutableArray<NSString *> *guest_paths = [NSMutableArray array];
    for (NSString *repository in repositories)
        [guest_paths addObject:[point stringByAppendingString:[repository substringFromIndex:host.length]]];
    bool ignore_case = host_folder_ignores_case(host);
    NSMutableDictionary *settings = [NSMutableDictionary dictionary];
    for (NSArray<NSString *> *setting in git_profile_settings(ignore_case))
        settings[[@"core." stringByAppendingString:setting[0]]] = setting[1];
    NSMutableDictionary *result = [@{@"repositories": guest_paths, @"settings": settings, @"applied": @NO} mutableCopy];
    if (repositories.count == 0)
        return result;

    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (NSArray<NSString *> *setting in git_profile_settings(ignore_case))
        [lines addObject:[NSString stringWithFormat:@"core.%@ = %@", setting[0], setting[1]]];
    NSString *message = [NSString stringWithFormat:@"Set %@ in %@, and add %@ to safe.directory in ~/.gitconfig?",
            [lines componentsJoinedByString:@", "], [guest_paths componentsJoinedByString:@", "],
            guest_paths.count == 1 ? @"it" : @"them"];
    if (ask_git_profile(timeout, stderr_fd, name, message) != 0)
        return result;

    NSMutableArray<NSString *> *failures = [NSMutableArray array];
    for (NSString *repository in repositories) {
        NSString *config = [repository stringByAppendingPathComponent:@".git/config"];
        NSString *text = [NSString stringWithContentsOfFile:config encoding:NSUTF8StringEncoding error:nil];
        for (NSArray<NSString *> *setting in git_profile_settings(ignore_case))
            text = git_config_set(text, @"core", setting[0], setting[1], false);
        NSError *error = nil;
        if (![text writeToFile:config atomically:YES encoding:NSUTF8StringEncoding error:&error])
            [failures addObject:[NSString stringWithFormat:@"%@: %@", config.lastPathComponent, error.localizedDescription]];
    }
    NSString *home = caller_home();
    if (home != nil) {
        NSString *global = [home stringByAppendingPathComponent:@".gitconfig"];
        NSString *error = nil;
        NSData *data = guest_read_file(global.UTF8String, (size_t) 1 << 20, &error);
        NSString *text = data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : @"";
        for (NSString *path in guest_paths)
            text = git_config_set(text, @"safe", @"directory", path, true);
        if (!guest_write_file(global.UTF8String, [text dataUsingEncoding:NSUTF8StringEncoding], &error))
            [failures addObject:error ?: @"~/.gitconfig could not be written"];
    }
    for (NSString *failure in failures)
        guest_printf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
    result[@"applied"] = @(failures.count == 0);
    return result;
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
    guest_printf(fd, "usage: %s [-m] [-t TYPE]... [--to DIR | --in-place [--ro]] [-T SECONDS]\n"
            "       %s -d [--at PATH] [--ro] [--git] [-T SECONDS]\n", name, name);
}

int guest_files_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        pick_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Picks files or a folder with the system document picker and prints JSON.\n"
                "  -m          pick several files\n"
                "  -t TYPE     offer only this type: an extension, a type identifier or a MIME type\n"
                "  --to DIR    copy the files into DIR (default: the current directory)\n"
                "  --in-place  mount each file at /mnt/NAME instead of copying it\n"
                "  -d          mount a folder at /mnt/NAME, or at PATH with --at\n"
                "  --ro        mount read-only\n"
                "  --git       offer git settings for the repositories in the folder\n"
                "  -T SEC      give up after this long\n");
        return 0;
    }
    bool folder = false, multiple = false, in_place = false, read_only = false, git_profile = false;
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
            } else if (strcmp(arg, "--git") == 0) {
                git_profile = true;
            } else if (strcmp(arg, "-t") == 0 && i + 1 < argc) {
                for (NSString *text in [guest_string(argv[++i]) componentsSeparatedByString:@","]) {
                    UTType *type = text.length > 0 ? type_for_argument(text) : nil;
                    if (type == nil) {
                        guest_printf(stderr_fd, "%s: unknown type: %s\n", name, text.UTF8String);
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
                (at != NULL || git_profile || (in_place && to != NULL) || (read_only && !in_place));
        // A read-only mount is left as it is, git settings included.
        conflict = conflict || (git_profile && read_only);
        if (conflict) {
            pick_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }

        // Check the destination before the picker appears.
        char destination[MAX_PATH] = "";
        NSString *point = nil;
        bool point_confirmed = false;
        if (folder && at != NULL) {
            if (!argument_guest_path(at, destination)) {
                guest_printf(stderr_fd, "%s: not a usable path: %s\n", name, at);
                return GUEST_EXIT_USAGE;
            }
            point = guest_string(destination);
            // A program chooses the mount point, so the rules of
            // MountPointPolicy.h keep the picked folder away from system
            // directories, and anything outside /mnt, /media and the home
            // directories needs the user's word, given for the exact path.
            if (!mount_point_normalized(destination)) {
                guest_printf(stderr_fd, "%s: mount points are ASCII paths: %s\n", name, destination);
                return GUEST_EXIT_USAGE;
            }
            // Root's rules for root (no home: below /root too); a program of
            // another user has its own home only, and outside /mnt and
            // /media only a folder it owns.
            bool root = current->euid == 0;
            NSString *home = root ? nil : (caller_home() ?: @"/");
            if (!root && mount_point_needs_owner(destination)) {
                char parent[MAX_PATH];
                snprintf(parent, sizeof(parent), "%s", destination);
                struct statbuf info;
                bool found = false;
                for (char *slash = strrchr(parent, '/'); slash != NULL; slash = strrchr(parent, '/')) {
                    if (slash == parent)
                        slash[1] = '\0';
                    else
                        *slash = '\0';
                    if (generic_statat(AT_PWD, parent, &info, true) == 0) {
                        found = true;
                        break;
                    }
                    if (slash == parent)
                        break;
                }
                if (!found || (info.mode & S_IFMT) != S_IFDIR || info.uid != current->euid) {
                    guest_printf(stderr_fd, "%s: %s is not inside a folder of yours; mount points of a program that "
                            "is not root are below /mnt, /media or a folder it owns\n", name, destination);
                    return GUEST_EXIT_USAGE;
                }
            }
            switch (mount_point_classify(destination, home.fileSystemRepresentation)) {
                case MOUNT_POINT_FORBIDDEN:
                    guest_printf(stderr_fd, "%s: %s is a system location; folders are never mounted there\n", name, destination);
                    return GUEST_EXIT_USAGE;
                case MOUNT_POINT_NEEDS_WARNING: {
                    NSString *shown = guest_clean_line(point, 300);
                    NSString *message = [NSString stringWithFormat:@"A Linux program asks to place the folder you pick "
                            "at %@. Programs that use %@ will then see the files of your folder instead of what is "
                            "there now, and the folder will be mounted there again at every launch. Continue only if "
                            "you asked for this.", shown, shown];
                    int answer = ask_user(timeout, stderr_fd, name, @"Mount Outside the Usual Places?", message,
                            @"Continue", true);
                    if (answer != 0)
                        return answer;
                    point_confirmed = true;
                    break;
                }
                case MOUNT_POINT_ALLOWED:
                    point_confirmed = true;
                    break;
            }
            __block NSString *problem = @"the app did not respond";
            guest_on_main(MAIN_THREAD_SECONDS, ^{
                problem = iosfs_external_mount_point_problem(point);
            });
            if (problem != nil) {
                guest_printf(stderr_fd, "%s: %s\n", name, problem.UTF8String);
                return GUEST_EXIT_USAGE;
            }
        } else if (!folder && !in_place) {
            const char *dir = to != NULL ? to : ".";
            if (!argument_guest_path(dir, destination) || !guest_directory_exists(destination)) {
                guest_printf(stderr_fd, "%s: not a directory: %s\n", name, dir);
                return GUEST_EXIT_USAGE;
            }
        }

        NSArray<UTType *> *content = folder ? @[UTTypeFolder] : types.count > 0 ? types : @[UTTypeItem];
        BOOL copy = !folder && !in_place;
        // The dispatcher asked for files.pick; mounting needs files.mount.
        int denied = copy ? 0 : guest_policy_check(stderr_fd, name, GUEST_CAP_FILES_MOUNT, "",
                folder ? "mount a folder the user picks" : "mount the files the user picks");
        if (denied)
            return denied;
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
            NSString *failure = nil;
            NSDictionary<NSString *, id> *mount = add_mount(session.urls.firstObject, point, read_only, point_confirmed, &failure);
            if (mount == nil) {
                guest_printf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
                return 1;
            }
            NSMutableDictionary *output = [mount_json(mount) mutableCopy];
            if (git_profile)
                output[@"git"] = apply_git_profile(mount, timeout, stderr_fd, name);
            guest_print_json(stdout_fd, output);
            return 0;
        }

        NSMutableArray<NSString *> *paths = [NSMutableArray array];
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        bool failed = false;
        for (NSURL *url in session.urls) {
            NSString *failure = nil;
            if (in_place) {
                NSDictionary<NSString *, id> *mount = add_mount(url, nil, read_only, false, &failure);
                if (mount != nil) {
                    [paths addObject:mount[@"mountPoint"]];
                    [names addObject:mount[@"name"]];
                }
            } else if (!guest_cancelled()) {
                NSString *path = inbound_copy_into_guest(url, guest_string(destination), nil, false,
                        ^bool { return guest_cancelled(); }, &failure);
                if (path != nil)
                    [paths addObject:path];
                [NSFileManager.defaultManager removeItemAtURL:url error:nil];
            } else {
                [NSFileManager.defaultManager removeItemAtURL:url error:nil];
                continue;
            }
            if (failure != nil) {
                guest_printf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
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
    guest_printf(fd, "usage: %s [list] | remove NAME | refresh\n", name);
}

int guest_mounts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        mounts_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Lists the folders and files mounted from the Files app as JSON, removes\n"
                "one by name or mount point, or resolves every bookmark again. The shared\n"
                "folder (On My iPhone > Termios, at /mnt/Termios) is always listed first.\n");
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
    @autoreleasepool {
        if (!removing) {
            __block NSArray<NSDictionary<NSString *, id> *> *mounts = nil;
            if (!guest_on_main(MAIN_THREAD_SECONDS, ^{
                mounts = refresh ? iosfs_refresh_external_mounts() : iosfs_external_folder_mounts();
            })) {
                guest_printf(stderr_fd, "%s: the app did not respond\n", name);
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
        __block bool builtin = false;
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
            builtin = [match[@"builtin"] boolValue];
            if (match != nil && !builtin && iosfs_remove_external_folder_mount(match[@"name"]))
                removed = match[@"name"];
        });
        if (builtin) {
            guest_printf(stderr_fd, "%s: %s is the shared folder, which cannot be removed; Settings > Mounts can make "
                    "it read-only\n", name, argv[2]);
            return GUEST_EXIT_USAGE;
        }
        if (removed == nil) {
            guest_printf(stderr_fd, "%s: no mount named %s\n", name, argv[2]);
            return GUEST_EXIT_USAGE;
        }
        guest_print_json(stdout_fd, @{@"removed": removed});
        return 0;
    }
}

// --- termios export ---

static void export_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [--to-files] [-T SECONDS] FILE...\n", name);
}

int guest_export_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        export_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Saves copies of the files to a place the user picks in the Files app.\n"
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
    @autoreleasepool {
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        NSMutableArray<NSString *> *files = [NSMutableArray array];
        for (int i = first; i < argc; i++) {
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(argv[i], &error);
            if (copy == nil) {
                guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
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

// Web content: by the list in guest_quicklook_as_text, and by the system's
// type for the extension, from which Quick Look picks its viewer, so an
// extension the list misses but the system takes for a web page, an SVG
// image or a web archive counts too.
static bool quicklook_as_text(NSString *name) {
    if (guest_quicklook_as_text(name))
        return true;
    NSString *extension = name.pathExtension;
    UTType *type = extension.length > 0 ? [UTType typeWithFilenameExtension:extension] : nil;
    if (type == nil)
        return false;
    UTType *xhtml = [UTType typeWithIdentifier:@"public.xhtml"];
    return [type conformsToType:UTTypeHTML] || [type conformsToType:UTTypeSVG] ||
            [type conformsToType:UTTypeWebArchive] || (xhtml != nil && [type conformsToType:xhtml]);
}

// Quick Look picks a viewer by file name extension, so a temporary copy of
// text without one is named NAME.txt. So is a copy of a web page or SVG
// (quicklook_as_text): its source is shown, and nothing it refers to is
// loaded.
static NSURL *name_text_copy(NSURL *copy) {
    if (!quicklook_as_text(copy.lastPathComponent)) {
        if (copy.pathExtension.length > 0)
            return copy;
        NSFileHandle *handle = [NSFileHandle fileHandleForReadingFromURL:copy error:nil];
        NSData *head = [handle readDataUpToLength:TEXT_SNIFF_BYTES error:nil];
        [handle closeAndReturnError:nil];
        if (head == nil || memchr(head.bytes, 0, head.length) != NULL ||
                [[NSString alloc] initWithData:head encoding:NSUTF8StringEncoding] == nil)
            return copy;
    }
    NSURL *renamed = [copy URLByAppendingPathExtension:@"txt"];
    return [NSFileManager.defaultManager moveItemAtURL:copy toURL:renamed error:nil] ? renamed : copy;
}

static void quicklook_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [-T SECONDS] FILE...\n", name);
}

int guest_quicklook_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        quicklook_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Previews the files with Quick Look and returns when the preview is closed.\n");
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
            // Only a regular file is shown in place: a host link would be
            // followed by Quick Look to wherever it points on the device.
            // Web content is copied, to be shown as text.
            struct stat st;
            if (mounted && direct.pathExtension.length > 0 && !quicklook_as_text(direct.lastPathComponent) &&
                    lstat(host, &st) == 0 && S_ISREG(st.st_mode)) {
                [items addObject:direct];
                continue;
            }
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(arg, &error);
            if (copy == nil) {
                guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                for (NSURL *done in copies)
                    guest_remove_temporary(done);
                return GUEST_EXIT_USAGE;
            }
            copy = name_text_copy(copy);
            [copies addObject:copy];
            // Web content whose copy could not be renamed is left out.
            if (!quicklook_as_text(copy.lastPathComponent))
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
            guest_printf(stderr_fd, "%s: Quick Look cannot show these files\n", name);
        return status;
    }
}

#endif
