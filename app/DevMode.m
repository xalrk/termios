// Developer mode: work on the app's guest scripts and its terminal page from
// the phone itself, with no rebuild (docs/DEVELOPER_MODE.md).
//
// Design
//
// Two switches in Settings > Permissions > Developer Mode, both off by
// default and kept in the app's preferences, outside the guest:
//
//   Developer Mode                turning it on needs a confirmation and
//                                 device owner authentication, as raising a
//                                 permission to Always does. Safe mode and an
//                                 unattended self-test launch turn it off for
//                                 the run.
//   Terminal Page from the Guest  its own switch behind the same
//                                 authentication, usable only while developer
//                                 mode is in effect.
//
// No guest program can turn either on: there is no command for it, termios
// dev frontend on only says where the switch is, and with the mode off every
// termios dev command gives the same answer ("off"), whatever the reason.
//
// Guest scripts. The app's own guest files are the overlay
// (app/RootfsPatch.bundle, written when the bundled manifest is newer than
// /ish/overlay-version) and the files it installs at every launch (the
// termios command, the self-test and the compatibility scripts,
// GuestCommands.m). While the setting is on, a launch leaves every one of
// them that differs from the bundled copy alone, on a manifest bump too, and
// says how many it kept. After the setting goes off, the next launch puts
// the bundled copy back over every one that differs, once, and says so in
// one line; until developer mode is turned on again, launches behave exactly
// as without it. The decisions are DevModeCore.h (dev_edits_policy,
// dev_file_decide), tested on Linux by tests/devmode. A file is compared with
// lstat first: links, directories and large files count as edited and are
// never followed or read.
//
// termios dev status, diff, reset, export and bundled work on those files.
// diff runs in the guest script (TermiosDispatch.h) with busybox diff, on the
// bundled copy printed by termios dev bundled.
//
// Terminal page. With the page switch on, terminal web views load
// termios-dev://terminal/PAGE instead of the bundled file. That scheme is
// served here, from a copy of the guest folder DEV_FRONTEND_DIR read through
// the guest VFS (off the main thread, so a guest cannot stall the app), plus
// the bundled front-end files by name (dev_frontend_bundled: the fonts, which
// the folder need not copy) and nothing else of the app. The responses carry
// a Content-Security-Policy that keeps the page to its own scheme: no
// network, no frames. The page gets exactly the bundled page's message
// handlers (the same web view configuration) and may only navigate within
// its folder. If the folder or its page is missing, the load fails, or the
// page does not report loading within DEV_PAGE_TIMEOUT seconds, the bundled
// page is loaded and a notice says why; it is not tried again until
// termios dev frontend reload. Outside the page, a marker on every terminal
// screen shows that developer mode is on, and tapping it, or Settings >
// Permissions > Use the Bundled Terminal Page, returns to the bundled page
// whatever the page from the guest does.

#import "DevMode.h"

#if TERMIOS_DEV_MODE

#import <CommonCrypto/CommonDigest.h>
#import <objc/runtime.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#import "CurrentRoot.h"
#import "DevModeCore.h"
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "GuestPolicyViewController.h"
#import "Terminal.h"
#include "NativeProgram.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"

NSString *const DevModeChangedNotification = @"DevModeChangedNotification";

static NSString *const setting_key = @"Termios Developer Mode";
static NSString *const frontend_key = @"Termios Developer Mode Terminal Page";
// Developer mode was on at a launch, or was turned on, since edits were last
// restored.
static NSString *const was_on_key = @"Termios Developer Mode Was On";
// What the app last installed at each path while developer mode was on, as
// SHA-256 digests: a file that still has that content is an older version,
// not an edit.
static NSString *const installed_key = @"Termios Developer Mode Installed";
// Launches in a row whose restore left a file as it was (a guest directory
// where the file was, say). After DEV_RESTORE_ATTEMPTS of them the app stops
// trying and says which files it left.
static NSString *const restore_attempts_key = @"Termios Developer Mode Restore Attempts";
#define DEV_RESTORE_ATTEMPTS 3

#define DEV_FILE_LIMIT ((size_t) 4 << 20)
#define DEV_PAGE_FILE_LIMIT ((size_t) 16 << 20)
#define DEV_PAGE_TOTAL_LIMIT ((size_t) 64 << 20)
#define DEV_PAGE_FILE_COUNT 1024
#define DEV_PAGE_TIMEOUT 5

#if USE_XTERM_RENDERER
#define DEV_XTERM true
#else
#define DEV_XTERM false
#endif

static const char *const managed_paths[] = {
    "/usr/local/bin/termios",
    "/usr/local/share/termios/selftest.sh",
    "/usr/local/share/termios/termux-compat.sh",
    "/usr/local/share/termios/clipboard.sh",
};

// --- Settings ---

static NSUserDefaults *defaults(void) {
    return NSUserDefaults.standardUserDefaults;
}

static bool self_test_launch(void) {
    return [NSProcessInfo.processInfo.arguments containsObject:@"--termios-self-test"];
}

// The policy is read only when the setting is on, so a launch without
// developer mode does exactly what it did before.
static struct dev_mode_state current_state(void) {
    bool setting = [defaults() boolForKey:setting_key];
    return (struct dev_mode_state) {
        .setting = setting,
        .frontend_setting = [defaults() boolForKey:frontend_key],
        .safe_mode = setting && guest_policy_safe_mode(),
        .self_test = self_test_launch(),
    };
}

BOOL dev_mode_setting(void) {
    return [defaults() boolForKey:setting_key];
}

BOOL dev_mode_frontend_setting(void) {
    return [defaults() boolForKey:frontend_key];
}

BOOL dev_mode_is_active(void) {
    struct dev_mode_state state = current_state();
    return dev_mode_active(&state);
}

static void post_changed(void) {
    void (^post)(void) = ^{
        [NSNotificationCenter.defaultCenter postNotificationName:DevModeChangedNotification object:nil];
    };
    if (NSThread.isMainThread)
        post();
    else
        dispatch_async(dispatch_get_main_queue(), post);
}

// --- Notices: one line on the terminal screens until closed ---

static NSString *notice;

static void set_notice(NSString *text) {
    NSLog(@"developer mode: %@", text);
    dispatch_block_t store = ^{
        notice = text;
        post_changed();
    };
    if (NSThread.isMainThread)
        store();
    else
        dispatch_async(dispatch_get_main_queue(), store);
}

// --- The terminal page: state (main thread) ---

static enum dev_snapshot snapshot_state = DEV_SNAPSHOT_NOT_YET;
static BOOL snapshot_reading;
static NSDictionary<NSString *, NSData *> *snapshot;
static BOOL page_failed;
static NSString *page_failure;
static NSMapTable<WKWebView *, NSURL *> *expected_pages;
static void reload_pages(void);
static void note_bundled_versions(void);

void dev_mode_set(BOOL on) {
    // Turning it on records this version's bundled copies as installed, so
    // a guest file that still equals one counts as an older version after
    // the next update, not as an edit.
    if (on && !dev_mode_setting())
        note_bundled_versions();
    [defaults() setBool:on forKey:setting_key];
    if (on) {
        [defaults() setBool:YES forKey:was_on_key];
        [defaults() removeObjectForKey:restore_attempts_key];
    } else {
        [defaults() setBool:NO forKey:frontend_key];
        reload_pages();
    }
    post_changed();
}

void dev_mode_set_frontend(BOOL on) {
    [defaults() setBool:on && dev_mode_setting() forKey:frontend_key];
    page_failed = NO;
    page_failure = nil;
    snapshot_state = DEV_SNAPSHOT_NOT_YET;
    snapshot = nil;
    reload_pages();
    post_changed();
}

void dev_mode_use_bundled_page(void) {
    [defaults() setBool:NO forKey:frontend_key];
    reload_pages();
    post_changed();
}

// --- Guest files ---

// Runs block as a fresh unstarted child of init, as imports from Files do,
// so files can be read off a guest thread. False when Linux is not running.
static bool with_guest_task(void (^block)(void)) {
    lock(&pids_lock);
    bool running = pid_get_task(1) != NULL;
    unlock(&pids_lock);
    if (!running)
        return false;
    struct task *saved = current;
    if (become_new_init_child() < 0) {
        current = saved;
        return false;
    }
    struct task *task = current;
    block();
    task_discard_unstarted(task);
    current = saved;
    return true;
}

// The guest file at path compared with bundled (nil: nothing to compare,
// reported as DIFFERENT when it exists). Never follows a link, reads only a
// regular file of at most DEV_FILE_LIMIT bytes, and opens it non-blocking.
static enum dev_file_state guest_file_state(const char *path, NSData *bundled, NSData **content) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, false);
    if (err == _ENOENT || err == _ENOTDIR)
        return DEV_FILE_MISSING;
    if (err < 0 || (stat.mode & S_IFMT) != S_IFREG || stat.size > DEV_FILE_LIMIT)
        return DEV_FILE_OTHER;
    struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
    if (IS_ERR(fd))
        return DEV_FILE_OTHER;
    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger) stat.size + 1];
    size_t used = 0;
    ssize_t n = 0;
    struct statbuf opened;
    bool regular = fd->mount->fs->fstat(fd, &opened) == 0 && (opened.mode & S_IFMT) == S_IFREG &&
            fd->ops->read != NULL;
    while (regular && used < data.length && (n = fd->ops->read(fd, (char *) data.mutableBytes + used,
            data.length - used)) > 0)
        used += (size_t) n;
    fd_close(fd);
    // A file that grew past its size while being read is not the bundled one.
    if (!regular || n < 0 || used > stat.size)
        return DEV_FILE_OTHER;
    data.length = used;
    if (content != NULL)
        *content = data;
    return bundled != nil && [data isEqualToData:bundled] ? DEV_FILE_SAME : DEV_FILE_DIFFERENT;
}

static NSString *digest(NSData *data) {
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG) data.length, hash);
    NSMutableString *text = [NSMutableString stringWithCapacity:2 * CC_SHA256_DIGEST_LENGTH];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        [text appendFormat:@"%02x", hash[i]];
    return text;
}

static NSObject *records_lock(void) {
    static NSObject *lock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        lock = [NSObject new];
    });
    return lock;
}

static void note_installed(const char *path, NSData *data) {
    NSString *key = @(path), *value = digest(data);
    @synchronized (records_lock()) {
        NSDictionary *records = [defaults() dictionaryForKey:installed_key];
        if ([records[key] isEqual:value])
            return;
        NSMutableDictionary *changed = records != nil ? [records mutableCopy] : [NSMutableDictionary dictionary];
        changed[key] = value;
        [defaults() setObject:changed forKey:installed_key];
    }
}

static bool installed_matches(const char *path, NSData *content) {
    if (content == nil)
        return false;
    NSString *record;
    @synchronized (records_lock()) {
        record = [defaults() dictionaryForKey:installed_key][@(path)];
    }
    return [record isKindOfClass:NSString.class] && [record isEqualToString:digest(content)];
}

// The guest file compared with the bundled copy and with what the app last
// installed there.
static enum dev_file_state file_state(const char *path, NSData *bundled, NSData **content) {
    NSData *read = nil;
    enum dev_file_state state = guest_file_state(path, bundled, &read);
    if (content != NULL)
        *content = read;
    return dev_file_classify(state, state == DEV_FILE_DIFFERENT && installed_matches(path, read));
}

static void make_parents(const char *path) {
    char parent[MAX_PATH];
    snprintf(parent, sizeof(parent), "%s", path);
    for (char *slash = strchr(parent + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        generic_mkdirat(AT_PWD, parent, 0755);
        *slash = '/';
    }
}

// Writes a fresh copy at path: whatever is there (a file, a link) is removed
// and the new file created exclusively, so nothing is written through a link.
static int put_guest_file(const char *path, NSData *data, unsigned mode) {
    make_parents(path);
    struct statbuf stat;
    if (generic_statat(AT_PWD, path, &stat, false) == 0) {
        if ((stat.mode & S_IFMT) == S_IFDIR)
            return _EISDIR;
        int err = generic_unlinkat(AT_PWD, path);
        if (err < 0)
            return err;
    }
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, mode & 07777);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    const char *bytes = data.bytes;
    size_t remaining = data.length;
    ssize_t n = 0;
    while (remaining > 0 && fd->ops->write != NULL && (n = fd->ops->write(fd, bytes, remaining)) > 0) {
        bytes += n;
        remaining -= (size_t) n;
    }
    fd_close(fd);
    if (remaining > 0)
        return n < 0 ? (int) n : _EIO;
    generic_setattrat(AT_PWD, path, make_attr(mode, (mode_t_) (mode & 07777)), false);
    return 0;
}

// --- The files developer mode looks after ---

@interface DevTrackedFile : NSObject
@property NSString *path;      // in the guest
@property NSString *bundlePath; // in app/RootfsPatch.bundle, nil for a managed file
@property unsigned mode;
@property BOOL managed;
@property BOOL tracked;
@end

@implementation DevTrackedFile
@end

static NSBundle *overlay_bundle(void) {
    NSURL *url = [NSBundle.mainBundle URLForResource:@"RootfsPatch" withExtension:@"bundle"];
    return url != nil ? [NSBundle bundleWithURL:url] : nil;
}

static NSDictionary *overlay_manifest(NSBundle *bundle) {
    NSURL *url = [bundle URLForResource:@"manifest" withExtension:@"plist"];
    NSDictionary *manifest = url != nil ? [NSDictionary dictionaryWithContentsOfURL:url] : nil;
    return [manifest isKindOfClass:NSDictionary.class] ? manifest : nil;
}

static NSArray<DevTrackedFile *> *overlay_files(NSDictionary *manifest) {
    NSMutableArray<DevTrackedFile *> *files = [NSMutableArray array];
    NSArray *entries = [manifest[@"files"] isKindOfClass:NSArray.class] ? manifest[@"files"] : @[];
    for (NSDictionary *entry in entries) {
        if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"src"] isKindOfClass:NSString.class] ||
                ![entry[@"dst"] isKindOfClass:NSString.class])
            continue;
        DevTrackedFile *file = [DevTrackedFile new];
        file.path = entry[@"dst"];
        file.bundlePath = entry[@"src"];
        file.mode = [entry[@"mode"] isKindOfClass:NSNumber.class] ? [entry[@"mode"] unsignedIntValue] & 07777 : 0644;
        file.tracked = dev_file_tracked(file.path.UTF8String);
        [files addObject:file];
    }
    return files;
}

// Every file developer mode looks after: the overlay's, then the managed ones.
static NSArray<DevTrackedFile *> *tracked_files(void) {
    NSMutableArray<DevTrackedFile *> *files = [NSMutableArray array];
    for (DevTrackedFile *file in overlay_files(overlay_manifest(overlay_bundle()))) {
        if (file.tracked)
            [files addObject:file];
    }
    for (size_t i = 0; i < sizeof(managed_paths) / sizeof(managed_paths[0]); i++) {
        DevTrackedFile *file = [DevTrackedFile new];
        file.path = @(managed_paths[i]);
        file.mode = 0755;
        file.managed = YES;
        file.tracked = YES;
        [files addObject:file];
    }
    return files;
}

static NSData *bundled_copy(DevTrackedFile *file) {
    if (file.managed)
        return guest_commands_managed_file(file.path.UTF8String);
    NSBundle *bundle = overlay_bundle();
    return bundle != nil ? [NSData dataWithContentsOfURL:[bundle.bundleURL URLByAppendingPathComponent:file.bundlePath]] :
            nil;
}

static void note_bundled_versions(void) {
    for (DevTrackedFile *file in tracked_files()) {
        NSData *data = bundled_copy(file);
        if (data != nil)
            note_installed(file.path.UTF8String, data);
    }
}

// --- Launch ---

static bool run_overlay(enum dev_edits_policy policy) {
    NSBundle *bundle = overlay_bundle();
    NSDictionary *manifest = overlay_manifest(bundle);
    int version = [manifest[@"version"] isKindOfClass:NSNumber.class] ? [manifest[@"version"] intValue] : 0;
    if (bundle == nil || version <= 0)
        return false;
    char buffer[32] = "";
    int installed = 0;
    struct fd *fd = generic_open("/ish/overlay-version", O_RDONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
    if (!IS_ERR(fd)) {
        ssize_t n = fd->ops->read != NULL ? fd->ops->read(fd, buffer, sizeof(buffer) - 1) : -1;
        if (n > 0)
            buffer[n] = '\0';
        installed = atoi(buffer);
        fd_close(fd);
    }
    bool newer = installed < version;
    unsigned kept = 0, restored = 0, failed = 0;
    NSMutableArray<NSString *> *unrestored = [NSMutableArray array];
    // Overlay files not written: the version is recorded only without any,
    // by the same rule as a launch without developer mode (CurrentRoot.m).
    NSMutableArray<NSString *> *unwritten = [NSMutableArray array];
    if (dev_launch_needs_pass(policy, newer)) {
        for (DevTrackedFile *file in overlay_files(manifest)) {
            NSData *data = [NSData dataWithContentsOfURL:[bundle.bundleURL URLByAppendingPathComponent:file.bundlePath]];
            if (data == nil) {
                NSLog(@"[RootfsPatch] SKIP %@ (not found in bundle)", file.bundlePath);
                [unwritten addObject:file.path];
                continue;
            }
            enum dev_file_state state = file.tracked ? file_state(file.path.UTF8String, data, NULL) : DEV_FILE_SAME;
            switch (dev_file_decide(policy, state, newer, file.tracked)) {
                case DEV_ACTION_NONE:
                    if (state == DEV_FILE_SAME && file.tracked && policy == DEV_EDITS_KEEP)
                        note_installed(file.path.UTF8String, data);
                    break;
                case DEV_ACTION_KEEP:
                    kept++;
                    NSLog(@"[RootfsPatch] KEEP %@ (edited in developer mode)", file.path);
                    break;
                case DEV_ACTION_WRITE:
                case DEV_ACTION_RESTORE: {
                    int err = put_guest_file(file.path.UTF8String, data, file.mode);
                    if (err < 0) {
                        failed++;
                        [unrestored addObject:file.path];
                        [unwritten addObject:file.path];
                        NSLog(@"[RootfsPatch] FAIL %@ (error %d)", file.path, err);
                        break;
                    }
                    if (dev_file_edited(state) && policy == DEV_EDITS_RESTORE)
                        restored++;
                    if (file.tracked && policy == DEV_EDITS_KEEP)
                        note_installed(file.path.UTF8String, data);
                    break;
                }
            }
        }
        if (newer)
            FsRecordOverlayResult(version, unwritten);
    }
    // The managed files: an edit is removed here, and installed fresh by
    // guest_commands_init; one that is kept is skipped there.
    for (size_t i = 0; i < sizeof(managed_paths) / sizeof(managed_paths[0]); i++) {
        NSData *data = guest_commands_managed_file(managed_paths[i]);
        if (data == nil)
            continue;
        enum dev_file_state state = file_state(managed_paths[i], data, NULL);
        enum dev_file_action action = dev_file_decide(policy, state, false, true);
        if (action == DEV_ACTION_KEEP) {
            kept++;
        } else if (action == DEV_ACTION_RESTORE) {
            if (state == DEV_FILE_MISSING || put_guest_file(managed_paths[i], data, 0755) == 0) {
                restored++;
            } else {
                failed++;
                [unrestored addObject:@(managed_paths[i])];
            }
        }
    }
    NSLog(@"[RootfsPatch] developer mode: v%d (installed v%d), %u kept, %u restored, %u failed", version, installed,
            kept, restored, failed);
    if (policy == DEV_EDITS_KEEP && kept > 0 && newer)
        set_notice([NSString stringWithFormat:@"Developer mode kept %u edited Termios file%s over the new bundled "
                "copies; termios dev status lists them.", kept, kept == 1 ? "" : "s"]);
    bool give_up = false;
    if (policy == DEV_EDITS_RESTORE && failed > 0) {
        NSInteger attempts = [defaults() integerForKey:restore_attempts_key] + 1;
        give_up = attempts >= DEV_RESTORE_ATTEMPTS;
        [defaults() setInteger:attempts forKey:restore_attempts_key];
    }
    if (give_up)
        set_notice([NSString stringWithFormat:@"Developer mode is off: %u edited Termios file%s could not be restored "
                "in %d launches and %s now left alone: %@. Remove what is there; the app writes its copy again with "
                "a later update.", failed, failed == 1 ? "" : "s", DEV_RESTORE_ATTEMPTS, failed == 1 ? "is" : "are",
                [unrestored componentsJoinedByString:@", "]]);
    else if (policy == DEV_EDITS_RESTORE && restored + failed > 0)
        set_notice(failed == 0 ?
                [NSString stringWithFormat:@"Developer mode is off: %u edited Termios file%s restored to the "
                    "bundled cop%s.", restored, restored == 1 ? " was" : "s were", restored == 1 ? "y" : "ies"] :
                [NSString stringWithFormat:@"Developer mode is off: %u edited Termios file%s restored, %u could not "
                    "be; they are tried again at the next launch.", restored, restored == 1 ? " was" : "s were", failed]);
    if (dev_launch_clears_was_on(policy, failed) || give_up) {
        [defaults() setBool:NO forKey:was_on_key];
        [defaults() removeObjectForKey:restore_attempts_key];
        @synchronized (records_lock()) {
            [defaults() removeObjectForKey:installed_key];
        }
    }
    return true;
}

bool dev_mode_boot(void) {
    struct dev_mode_state state = current_state();
    if (state.setting)
        [defaults() setBool:YES forKey:was_on_key];
    enum dev_edits_policy policy = dev_edits_policy(&state, [defaults() boolForKey:was_on_key]);
    if (policy == DEV_EDITS_TODAY)
        return false;
    return run_overlay(policy);
}

void dev_mode_install_managed(const char *path, const void *content, size_t length, bool executable) {
    if (!dev_mode_setting()) {
        native_command_install_managed(path, content, length, executable);
        return;
    }
    NSData *data = [NSData dataWithBytes:content length:length];
    enum dev_file_state state = file_state(path, data, NULL);
    if (state == DEV_FILE_DIFFERENT || state == DEV_FILE_OTHER) {
        NSLog(@"developer mode: keeping the edited %s", path);
        return;
    }
    native_command_install_managed(path, content, length, executable);
    note_installed(path, data);
}

// --- The terminal page: the copy of the guest folder ---

static NSString *page_name(void) {
    return @(dev_frontend_entry(DEV_XTERM));
}

static NSURL *bundled_frontend_url(NSString *name) {
    return [NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:name];
}

// Reads every servable file under DEV_FRONTEND_DIR (links are skipped), or
// returns nil and sets *error.
static NSDictionary<NSString *, NSData *> *read_frontend(NSString **error) {
    NSMutableDictionary<NSString *, NSData *> *files = [NSMutableDictionary dictionary];
    NSMutableArray<NSString *> *pending = [NSMutableArray arrayWithObject:@""];
    size_t total = 0;
    // Entries read and directories found count against limits too, so an
    // empty or unservable tree cannot make the walk long.
    size_t entries = 0, directories = 0;
    while (pending.count > 0) {
        NSString *relative = pending.lastObject;
        [pending removeLastObject];
        NSString *directory = relative.length > 0 ?
                [NSString stringWithFormat:@"%s/%@", DEV_FRONTEND_DIR, relative] : @DEV_FRONTEND_DIR;
        struct fd *fd = generic_open(directory.UTF8String, O_RDONLY_ | O_DIRECTORY_ | O_NOFOLLOW_, 0);
        if (IS_ERR(fd)) {
            if (relative.length == 0) {
                *error = [NSString stringWithFormat:@"%s cannot be opened (error %ld); termios dev frontend init "
                        "creates it", DEV_FRONTEND_DIR, (long) PTR_ERR(fd)];
                return nil;
            }
            continue;
        }
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        struct dir_entry entry;
        while (fd->ops->readdir != NULL && names.count <= DEV_PAGE_FILE_COUNT) {
            memset(&entry, 0, sizeof(entry));
            if (fd->ops->readdir(fd, &entry) <= 0)
                break;
            if (++entries > 4 * DEV_PAGE_FILE_COUNT) {
                fd_close(fd);
                *error = [NSString stringWithFormat:@"%s holds more than %d entries", DEV_FRONTEND_DIR,
                        4 * DEV_PAGE_FILE_COUNT];
                return nil;
            }
            // A name that is not UTF-8 (a guest tmpfs or FUSE mount allows
            // any bytes) cannot be served: skip it.
            NSString *found = entry.name[0] != '.' ? [NSString stringWithUTF8String:entry.name] : nil;
            if (found.length > 0)
                [names addObject:found];
        }
        fd_close(fd);
        for (NSString *name in names) {
            NSString *child = relative.length > 0 ? [NSString stringWithFormat:@"%@/%@", relative, name] : name;
            char checked[DEV_PATH_LIMIT + 1];
            if (!dev_frontend_name([@"/" stringByAppendingString:child].UTF8String, NULL, checked, sizeof(checked)))
                continue;
            NSString *path = [NSString stringWithFormat:@"%s/%@", DEV_FRONTEND_DIR, child];
            struct statbuf stat;
            if (generic_statat(AT_PWD, path.UTF8String, &stat, false) < 0)
                continue;
            if ((stat.mode & S_IFMT) == S_IFDIR) {
                if (++directories > DEV_PAGE_FILE_COUNT) {
                    *error = [NSString stringWithFormat:@"%s holds more than %d folders", DEV_FRONTEND_DIR,
                            DEV_PAGE_FILE_COUNT];
                    return nil;
                }
                [pending addObject:child];
                continue;
            }
            if ((stat.mode & S_IFMT) != S_IFREG || dev_frontend_type(checked) == NULL)
                continue;
            if (files.count >= DEV_PAGE_FILE_COUNT || stat.size > DEV_PAGE_FILE_LIMIT ||
                    total + stat.size > DEV_PAGE_TOTAL_LIMIT) {
                *error = [NSString stringWithFormat:@"%s holds more than %d files or %zu MiB", DEV_FRONTEND_DIR,
                        DEV_PAGE_FILE_COUNT, DEV_PAGE_TOTAL_LIMIT >> 20];
                return nil;
            }
            NSData *data = nil;
            if (guest_file_state(path.UTF8String, nil, &data) != DEV_FILE_DIFFERENT || data == nil) {
                // Larger than a script: read through the guest VFS as is.
                NSString *problem = nil;
                data = guest_read_file(path.UTF8String, DEV_PAGE_FILE_LIMIT, &problem);
                if (data == nil)
                    continue;
            }
            total += data.length;
            files[@(checked)] = data;
        }
    }
    if (files[page_name()] == nil) {
        *error = [NSString stringWithFormat:@"%s/%@ is missing; termios dev frontend init copies the bundled page",
                DEV_FRONTEND_DIR, page_name()];
        return nil;
    }
    return files;
}

// --- The terminal page: the termios-dev scheme ---

@interface DevFrontEndServer : NSObject <WKURLSchemeHandler>
@property NSMutableArray<id<WKURLSchemeTask>> *waiting;
@property NSHashTable *stopped;
@end

static NSString *const content_policy = @"default-src 'none'; "
        "script-src " DEV_SCHEME ": 'unsafe-inline' 'unsafe-eval' 'wasm-unsafe-eval'; "
        "style-src " DEV_SCHEME ": 'unsafe-inline'; img-src " DEV_SCHEME ": data: blob:; "
        "font-src " DEV_SCHEME ": data:; connect-src " DEV_SCHEME ":; media-src 'none'; frame-src 'none'; "
        "worker-src 'none'; object-src 'none'; base-uri 'none'; form-action 'none'";

@implementation DevFrontEndServer

+ (instancetype)shared {
    static DevFrontEndServer *server;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        server = [DevFrontEndServer new];
        server.waiting = [NSMutableArray array];
        server.stopped = [NSHashTable weakObjectsHashTable];
    });
    return server;
}

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    // Every terminal web view has the scheme; only a page from the guest,
    // while it may load, gets an answer.
    if (!dev_mode_is_active() || !dev_mode_frontend_setting()) {
        [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorResourceUnavailable
                userInfo:@{NSLocalizedDescriptionKey: @"developer mode or the terminal page from the guest is off"}]];
        return;
    }
    if (snapshot_state == DEV_SNAPSHOT_NOT_YET) {
        [self.waiting addObject:task];
        [self readSnapshot];
        return;
    }
    [self answer:task];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    [self.stopped addObject:task];
    [self.waiting removeObject:task];
}

// The folder is read once, on a queue of its own: a guest cannot stall the
// main thread with it, and the page's load timeout covers a read that never
// ends.
- (void)readSnapshot {
    if (snapshot_reading)
        return;
    snapshot_reading = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        __block NSDictionary *files = nil;
        __block NSString *error = nil;
        if (!with_guest_task(^{
            NSString *problem = nil;
            files = read_frontend(&problem);
            error = problem;
        }))
            error = @"Linux is not running";
        dispatch_async(dispatch_get_main_queue(), ^{
            snapshot_reading = NO;
            // Changed meanwhile (termios dev frontend reload, a setting).
            if (snapshot_state != DEV_SNAPSHOT_NOT_YET)
                return;
            snapshot = files;
            snapshot_state = files != nil ? DEV_SNAPSHOT_READY : DEV_SNAPSHOT_MISSING;
            if (files == nil)
                page_failure = error;
            NSArray *waiting = [self.waiting copy];
            [self.waiting removeAllObjects];
            for (id<WKURLSchemeTask> task in waiting)
                [self answer:task];
        });
    });
}

- (void)answer:(id<WKURLSchemeTask>)task {
    if ([self.stopped containsObject:task])
        return;
    NSURL *url = task.request.URL;
    char name[DEV_PATH_LIMIT + 1] = "";
    NSData *body = nil;
    const char *type = NULL;
    bool page = [url.host isEqualToString:@DEV_SCHEME_HOST] &&
            [(task.request.HTTPMethod ?: @"GET") isEqualToString:@"GET"] &&
            dev_frontend_name((url.path.length > 0 ? url.path : @"/").UTF8String, page_name().UTF8String, name,
                    sizeof(name)) &&
            (type = dev_frontend_type(name)) != NULL;
    if (page && snapshot_state == DEV_SNAPSHOT_READY) {
        body = snapshot[@(name)];
        if (body == nil && dev_frontend_bundled(name, DEV_XTERM))
            body = [NSData dataWithContentsOfURL:bundled_frontend_url(@(name))];
    }
    // Without the folder the page itself fails to load, so the app falls
    // back at once instead of after the timeout.
    if (body == nil && (snapshot_state != DEV_SNAPSHOT_READY || (page && strcmp(name, page_name().UTF8String) == 0))) {
        [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorFileDoesNotExist
                userInfo:@{NSLocalizedDescriptionKey: page_failure ?: @"the page is missing"}]];
        return;
    }
    NSDictionary *headers = @{
        @"Content-Type": body != nil ? @(type) : @"text/plain; charset=utf-8",
        @"Content-Length": [NSString stringWithFormat:@"%lu", (unsigned long) body.length],
        @"Content-Security-Policy": content_policy,
        @"X-Content-Type-Options": @"nosniff",
        @"Cache-Control": @"no-store",
    };
    NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:url statusCode:body != nil ? 200 : 404
            HTTPVersion:@"HTTP/1.1" headerFields:headers];
    [task didReceiveResponse:response];
    [task didReceiveData:body ?: [NSData data]];
    [task didFinish];
}

@end

void dev_frontend_configure(WKWebViewConfiguration *configuration) {
    [configuration setURLSchemeHandler:DevFrontEndServer.shared forURLScheme:@DEV_SCHEME];
}

static NSURL *guest_page_url(void) {
    return [NSURL URLWithString:[NSString stringWithFormat:@"%s://%s/%@", DEV_SCHEME, DEV_SCHEME_HOST, page_name()]];
}

// Whether any terminal web view has the page from the guest loaded.
static bool any_guest_page(void) {
    for (NSURL *url in expected_pages.objectEnumerator) {
        if ([url.scheme isEqualToString:@DEV_SCHEME])
            return true;
    }
    return false;
}

static void expect_page(WKWebView *webView, NSURL *url) {
    if (expected_pages == nil)
        expected_pages = [NSMapTable weakToStrongObjectsMapTable];
    bool before = any_guest_page();
    [expected_pages setObject:url forKey:webView];
    // The marker says whether a page from the guest is loaded.
    if (any_guest_page() != before)
        dispatch_async(dispatch_get_main_queue(), ^{
            post_changed();
        });
}

// After a policy change (safe mode turns developer mode off, or back on),
// reloads the terminal pages when what they show is no longer the page to
// use, so no page from the guest stays loaded while the mode is off.
static void pages_follow_policy(void) {
    struct dev_mode_state state = current_state();
    bool guest = dev_page_choice(dev_mode_active(&state), state.frontend_setting, snapshot_state, page_failed) ==
            DEV_PAGE_GUEST;
    bool stale = false;
    for (NSURL *url in expected_pages.objectEnumerator)
        stale = stale || [url.scheme isEqualToString:@DEV_SCHEME] != guest;
    if (!stale)
        return;
    reload_pages();
    // A web view the reload did not reach (a dropped spare page) is no
    // longer used: forget it, so it does not cause a reload at every change.
    for (WKWebView *webView in [expected_pages.keyEnumerator allObjects]) {
        if ([[expected_pages objectForKey:webView].scheme isEqualToString:@DEV_SCHEME] != guest)
            [expected_pages removeObjectForKey:webView];
    }
    post_changed();
}

BOOL dev_frontend_load(WKWebView *webView, NSURL *bundledURL) {
    struct dev_mode_state state = current_state();
    enum dev_page choice = dev_page_choice(dev_mode_active(&state), state.frontend_setting, snapshot_state,
            page_failed);
    if (choice == DEV_PAGE_FALLBACK && !page_failed) {
        // The folder could not be read: say so once.
        page_failed = YES;
        set_notice([NSString stringWithFormat:@"The terminal page from the guest did not load (%@); the bundled page "
                "is used. termios dev frontend reload tries again.", page_failure ?: @"unknown reason"]);
    }
    if (choice != DEV_PAGE_GUEST) {
        expect_page(webView, bundledURL);
        return NO;
    }
    NSURL *url = guest_page_url();
    expect_page(webView, url);
    [webView loadRequest:[NSURLRequest requestWithURL:url]];
    return YES;
}

BOOL dev_frontend_showing_guest(WKWebView *webView) {
    return [[expected_pages objectForKey:webView].scheme isEqualToString:@DEV_SCHEME];
}

void dev_frontend_failed(NSString *reason) {
    if (page_failed)
        return;
    page_failed = YES;
    page_failure = reason;
    set_notice([NSString stringWithFormat:@"The terminal page from the guest did not load (%@); the bundled page "
            "is used. termios dev frontend reload tries again.", reason]);
}

BOOL dev_frontend_navigation_allowed(WKWebView *webView, WKNavigationAction *action) {
    NSURL *target = action.request.URL;
    NSURL *expected = [expected_pages objectForKey:webView];
    bool main_frame = action.targetFrame == nil || action.targetFrame.isMainFrame;
    bool app_load = main_frame && expected != nil && [target isEqual:expected];
    NSString *source = action.sourceFrame.securityOrigin.protocol;
    // A navigation started from a page that was itself loaded from the guest
    // counts as one from the guest, whatever frame it comes from.
    if (source.length == 0 && dev_frontend_showing_guest(webView))
        source = @DEV_SCHEME;
    return dev_navigation_allowed(app_load, source.UTF8String, target.scheme.lowercaseString.UTF8String,
            target.host.lowercaseString.UTF8String);
}

static void reload_pages(void) {
    [Terminal reloadTerminalPages];
}

// --- termios dev ---

static void usage(int fd, const char *name) {
    dprintf(fd, "usage: %s status\n"
            "       %s diff FILE\n"
            "       %s reset FILE... | --all\n"
            "       %s export DIRECTORY\n"
            "       %s bundled FILE\n"
            "       %s frontend [status | init | reload | off | on]\n"
            "Developer mode keeps edits to the app's own guest files and can load the terminal page from\n"
            "%s. It is turned on in Settings > Permissions > Developer Mode; while it\n"
            "is off, status prints \"off\" and the other actions do nothing. FILE is a guest path or a\n"
            "file name; termios dev status lists them.\n",
            name, name, name, name, name, name, DEV_FRONTEND_DIR);
}

static int write_all(int fd, NSData *data) {
    const char *bytes = data.bytes;
    size_t remaining = data.length;
    while (remaining > 0) {
        ssize_t n = write(fd, bytes, remaining);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return 1;
        bytes += n;
        remaining -= (size_t) n;
    }
    return 0;
}

static const char *state_word(enum dev_file_state state) {
    switch (state) {
        case DEV_FILE_SAME: return "same";
        case DEV_FILE_DIFFERENT: return "edited";
        case DEV_FILE_MISSING: return "deleted";
        case DEV_FILE_OTHER: return "replaced";
        case DEV_FILE_STALE: return "older";
    }
    return "?";
}

// The tracked file an argument names, or nil after a message.
static DevTrackedFile *find_file(NSArray<DevTrackedFile *> *files, const char *argument, int stderr_fd,
        const char *name) {
    const char *paths[files.count > 0 ? files.count : 1];
    for (NSUInteger i = 0; i < files.count; i++)
        paths[i] = files[i].path.UTF8String;
    int index = dev_match_file(argument, paths, files.count);
    if (index == -2)
        dprintf(stderr_fd, "%s: more than one file is called %s; give its full path\n", name, argument);
    else if (index < 0)
        dprintf(stderr_fd, "%s: %s is not one of the app's guest files (termios dev status lists them)\n", name,
                argument);
    return index >= 0 ? files[(NSUInteger) index] : nil;
}

// The front-end files in the guest folder that differ from the bundled ones
// or are new, name -> state.
static NSDictionary<NSString *, NSString *> *frontend_edits(NSString **error) {
    NSDictionary<NSString *, NSData *> *files = read_frontend(error);
    if (files == nil)
        return nil;
    NSMutableDictionary<NSString *, NSString *> *edits = [NSMutableDictionary dictionary];
    for (NSString *name in files) {
        NSData *bundled = dev_frontend_bundled(name.UTF8String, DEV_XTERM) ?
                [NSData dataWithContentsOfURL:bundled_frontend_url(name)] : nil;
        if (bundled == nil)
            edits[name] = @"new";
        else if (![bundled isEqualToData:files[name]])
            edits[name] = @"edited";
    }
    return edits;
}

static NSString *page_description(void) {
    __block NSString *text = nil;
    guest_on_main(5, ^{
        struct dev_mode_state state = current_state();
        enum dev_page choice = dev_page_choice(dev_mode_active(&state), state.frontend_setting, snapshot_state,
                page_failed);
        text = choice == DEV_PAGE_BUNDLED ? @"bundled" : choice == DEV_PAGE_GUEST ?
                [NSString stringWithFormat:@"from %s", DEV_FRONTEND_DIR] :
                [NSString stringWithFormat:@"bundled, because the page from %s did not load: %@", DEV_FRONTEND_DIR,
                    page_failure ?: @"unknown reason"];
    });
    return text ?: @"unknown";
}

static int status_main(int stdout_fd) {
    dprintf(stdout_fd, "developer mode: on\nterminal page: %s\n", page_description().UTF8String);
    NSArray<DevTrackedFile *> *files = tracked_files();
    unsigned edited = 0;
    for (DevTrackedFile *file in files) {
        enum dev_file_state state = file_state(file.path.UTF8String, bundled_copy(file), NULL);
        if (!dev_file_edited(state))
            continue;
        if (edited++ == 0)
            dprintf(stdout_fd, "edited files (the next launch keeps them; turning developer mode off restores them):\n");
        dprintf(stdout_fd, "  %-8s %s\n", state_word(state), file.path.UTF8String);
    }
    if (edited == 0)
        dprintf(stdout_fd, "edited files: none of %lu\n", (unsigned long) files.count);
    NSString *error = nil;
    NSDictionary<NSString *, NSString *> *page = frontend_edits(&error);
    if (page.count > 0) {
        dprintf(stdout_fd, "terminal page files in %s:\n", DEV_FRONTEND_DIR);
        for (NSString *name in [page.allKeys sortedArrayUsingSelector:@selector(compare:)])
            dprintf(stdout_fd, "  %-8s %s\n", page[name].UTF8String, name.UTF8String);
    }
    return 0;
}

static int reset_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    NSArray<DevTrackedFile *> *files = tracked_files();
    NSMutableArray<DevTrackedFile *> *chosen = [NSMutableArray array];
    if (argc == 3 && strcmp(argv[2], "--all") == 0) {
        [chosen addObjectsFromArray:files];
    } else {
        for (int i = 2; i < argc; i++) {
            DevTrackedFile *file = find_file(files, argv[i], stderr_fd, name);
            if (file == nil)
                return GUEST_EXIT_USAGE;
            [chosen addObject:file];
        }
    }
    if (chosen.count == 0) {
        dprintf(stderr_fd, "usage: %s reset FILE... | --all\n", name);
        return GUEST_EXIT_USAGE;
    }
    int status = 0;
    for (DevTrackedFile *file in chosen) {
        NSData *data = bundled_copy(file);
        if (data == nil || file_state(file.path.UTF8String, data, NULL) == DEV_FILE_SAME)
            continue;
        int err = put_guest_file(file.path.UTF8String, data, file.mode);
        if (err < 0) {
            dprintf(stderr_fd, "%s: cannot restore %s (error %d)\n", name, file.path.UTF8String, err);
            status = 1;
        } else {
            note_installed(file.path.UTF8String, data);
            dprintf(stdout_fd, "restored %s\n", file.path.UTF8String);
        }
    }
    return status;
}

// Writes data at DIRECTORY/relative through the guest VFS (guest permissions
// and links apply: the directory is the caller's own).
static bool export_one(const char *directory, NSString *relative, NSData *data, unsigned mode, int stdout_fd,
        int stderr_fd, const char *name) {
    NSString *path = [NSString stringWithFormat:@"%s/%@", directory, relative];
    char parent[MAX_PATH];
    snprintf(parent, sizeof(parent), "%s", path.UTF8String);
    for (char *slash = strchr(parent + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        generic_mkdirat(AT_PWD, parent, 0755);
        *slash = '/';
    }
    NSString *error = nil;
    if (!guest_write_file(path.UTF8String, data, &error)) {
        dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        return false;
    }
    if (mode & 0111)
        generic_setattrat(AT_PWD, path.UTF8String, make_attr(mode, (mode_t_) 0755), true);
    dprintf(stdout_fd, "wrote %s\n", path.UTF8String);
    return true;
}

static int export_main(const char *directory, int stdout_fd, int stderr_fd, const char *name) {
    if (!guest_is_directory(directory)) {
        dprintf(stderr_fd, "%s: %s is not a directory\n", name, directory);
        return GUEST_EXIT_USAGE;
    }
    int status = 0;
    unsigned written = 0;
    for (DevTrackedFile *file in tracked_files()) {
        NSData *content = nil;
        enum dev_file_state state = file_state(file.path.UTF8String, bundled_copy(file), &content);
        if (!dev_file_edited(state))
            continue;
        if (state != DEV_FILE_DIFFERENT || content == nil) {
            dprintf(stderr_fd, "%s: %s is %s; not exported\n", name, file.path.UTF8String, state_word(state));
            continue;
        }
        char source[512];
        bool has_source = dev_repo_source(file.path.UTF8String, source, sizeof(source));
        if (has_source) {
            if (!export_one(directory, @(source), content, file.mode, stdout_fd, stderr_fd, name))
                status = 1;
            written++;
        }
        if (file.bundlePath != nil) {
            if (!export_one(directory, [@"app/RootfsPatch.bundle/" stringByAppendingString:file.bundlePath], content,
                    file.mode, stdout_fd, stderr_fd, name))
                status = 1;
            written++;
        } else if (!has_source) {
            // The termios command is generated from app/TermiosDispatch.h.
            if (!export_one(directory, [@"generated" stringByAppendingString:file.path], content, file.mode, stdout_fd,
                    stderr_fd, name))
                status = 1;
            dprintf(stdout_fd, "  %s is generated from app/TermiosDispatch.h: carry the change over by hand\n",
                    file.path.UTF8String);
            written++;
        }
    }
    NSString *error = nil;
    NSDictionary<NSString *, NSData *> *page = read_frontend(&error);
    for (NSString *pageName in [page.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSData *bundled = dev_frontend_bundled(pageName.UTF8String, DEV_XTERM) ?
                [NSData dataWithContentsOfURL:bundled_frontend_url(pageName)] : nil;
        if (bundled != nil && [bundled isEqualToData:page[pageName]])
            continue;
        if (!export_one(directory, [@"app/terminal/" stringByAppendingString:pageName], page[pageName], 0644,
                stdout_fd, stderr_fd, name))
            status = 1;
        written++;
    }
    if (written == 0)
        dprintf(stdout_fd, "nothing to export: no file differs from the bundled copy\n");
    return status;
}

static int frontend_init(int stdout_fd, int stderr_fd, const char *name) {
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (const char *const *file = DEV_XTERM ? dev_frontend_xterm_files : dev_frontend_ghostty_files; *file != NULL;
            file++)
        [names addObject:@(*file)];
    if (DEV_XTERM) {
        NSArray *vendor = [NSFileManager.defaultManager contentsOfDirectoryAtPath:
                bundled_frontend_url(@DEV_FRONTEND_VENDOR).path error:nil];
        for (NSString *file in [vendor sortedArrayUsingSelector:@selector(compare:)]) {
            NSString *full = [@DEV_FRONTEND_VENDOR stringByAppendingString:file];
            if (dev_frontend_bundled(full.UTF8String, true))
                [names addObject:full];
        }
    }
    unsigned copied = 0, present = 0;
    for (NSString *file in names) {
        NSString *path = [NSString stringWithFormat:@"%s/%@", DEV_FRONTEND_DIR, file];
        if (guest_exists(path.UTF8String)) {
            present++;
            continue;
        }
        NSData *data = [NSData dataWithContentsOfURL:bundled_frontend_url(file)];
        int err = data != nil ? put_guest_file(path.UTF8String, data, 0644) : _ENOENT;
        if (err < 0) {
            dprintf(stderr_fd, "%s: cannot write %s (error %d)\n", name, path.UTF8String, err);
            return 1;
        }
        copied++;
    }
    dprintf(stdout_fd, "%u files copied to %s, %u already there (the fonts come from the app)\n", copied,
            DEV_FRONTEND_DIR, present);
    return 0;
}

static int frontend_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    const char *action = argc >= 3 ? argv[2] : "status";
    if (argc > 3) {
        dprintf(stderr_fd, "usage: %s frontend [status | init | reload | off | on]\n", name);
        return GUEST_EXIT_USAGE;
    }
    if (strcmp(action, "status") == 0) {
        dprintf(stdout_fd, "terminal page: %s\n", page_description().UTF8String);
        return 0;
    }
    if (strcmp(action, "init") == 0)
        return frontend_init(stdout_fd, stderr_fd, name);
    if (strcmp(action, "on") == 0) {
        dprintf(stderr_fd, "%s: a program cannot turn this on; turn on Settings > Permissions > Terminal Page from "
                "the Guest, which asks for Face ID, Touch ID or the passcode\n", name);
        return 1;
    }
    if (strcmp(action, "off") == 0) {
        guest_on_main(5, ^{
            dev_mode_use_bundled_page();
        });
        dprintf(stdout_fd, "terminal page: bundled\n");
        return 0;
    }
    if (strcmp(action, "reload") == 0) {
        NSString *error = nil;
        NSDictionary *files = read_frontend(&error);
        __block bool on = false;
        guest_on_main(5, ^{
            on = dev_mode_frontend_setting();
            page_failed = files == nil;
            page_failure = error;
            snapshot = files;
            snapshot_state = files != nil ? DEV_SNAPSHOT_READY : DEV_SNAPSHOT_MISSING;
            if (files == nil && on)
                set_notice([NSString stringWithFormat:@"The terminal page from the guest did not load (%@); the "
                        "bundled page is used.", error]);
            reload_pages();
            post_changed();
        });
        if (files == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
        dprintf(stdout_fd, on ? "terminal pages reloaded from %s (%lu files)\n" :
                "%s read (%lu files); turn on Settings > Permissions > Terminal Page from the Guest to use it\n",
                DEV_FRONTEND_DIR, (unsigned long) files.count);
        return 0;
    }
    dprintf(stderr_fd, "usage: %s frontend [status | init | reload | off | on]\n", name);
    return GUEST_EXIT_USAGE;
}

int dev_mode_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        usage(stdout_fd, name);
        return 0;
    }
    if (argc < 2) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    const char *action = argv[1];
    bool active = dev_mode_is_active();
    // The same answer whatever turned it off, and nothing else happens.
    if (!active) {
        if (strcmp(action, "status") == 0 && argc == 2) {
            dprintf(stdout_fd, "developer mode: off\n");
            return 0;
        }
        dprintf(stderr_fd, "%s: developer mode is off (Settings > Permissions > Developer Mode)\n", name);
        return 1;
    }
    @autoreleasepool {
        if (strcmp(action, "status") == 0 && argc == 2)
            return status_main(stdout_fd);
        if ((strcmp(action, "bundled") == 0 || strcmp(action, "path") == 0) && argc == 3) {
            DevTrackedFile *file = find_file(tracked_files(), argv[2], stderr_fd, name);
            if (file == nil)
                return GUEST_EXIT_USAGE;
            if (strcmp(action, "path") == 0) {
                dprintf(stdout_fd, "%s\n", file.path.UTF8String);
                return 0;
            }
            NSData *data = bundled_copy(file);
            return data != nil ? write_all(stdout_fd, data) : 1;
        }
        if (strcmp(action, "diff") == 0) {
            dprintf(stderr_fd, "%s: run termios dev diff FILE (it compares termios dev bundled FILE with the file)\n",
                    name);
            return GUEST_EXIT_USAGE;
        }
        if (strcmp(action, "reset") == 0)
            return reset_main(argc, argv, stdout_fd, stderr_fd, name);
        if (strcmp(action, "export") == 0 && argc == 3)
            return export_main(argv[2], stdout_fd, stderr_fd, name);
        if (strcmp(action, "frontend") == 0)
            return frontend_main(argc, argv, stdout_fd, stderr_fd, name);
    }
    usage(stderr_fd, name);
    return GUEST_EXIT_USAGE;
}

// --- The marker and the notice line ---

@interface DevModeMarker : NSObject
@property (weak) UIViewController *controller;
@property UIButton *badge;
@property UIView *line;
@property UILabel *lineLabel;
@end

@implementation DevModeMarker

- (void)update {
    BOOL on = dev_mode_is_active();
    // What is loaded, not what the setting asks for.
    BOOL page = on && any_guest_page();
    self.badge.hidden = !on;
    [self.badge setTitle:page ? @" DEV \u00B7 PAGE FROM GUEST " : @" DEV " forState:UIControlStateNormal];
    self.badge.accessibilityLabel = page ? @"Developer mode is on; the terminal page is loaded from the guest" :
            @"Developer mode is on";
    self.lineLabel.text = notice;
    self.line.hidden = notice.length == 0;
}

- (void)closeNotice {
    notice = nil;
    post_changed();
}

- (void)showMenu {
    UIViewController *controller = self.controller;
    if (controller == nil || controller.presentedViewController != nil)
        return;
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:@"Developer Mode"
            message:any_guest_page() ? @"The terminal page is loaded from the guest." :
                @"Edits to the app's guest files are kept." preferredStyle:UIAlertControllerStyleActionSheet];
    if (dev_mode_frontend_setting()) {
        [menu addAction:[UIAlertAction actionWithTitle:@"Use the Bundled Terminal Page" style:UIAlertActionStyleDefault
                handler:^(UIAlertAction *action) {
            dev_mode_use_bundled_page();
        }]];
    }
    [menu addAction:[UIAlertAction actionWithTitle:@"Permissions and Developer Mode" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) {
        [controller presentViewController:guest_policy_settings_controller(NO, NO, nil) animated:YES completion:nil];
    }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    menu.popoverPresentationController.sourceView = self.badge;
    menu.popoverPresentationController.sourceRect = self.badge.bounds;
    [controller presentViewController:menu animated:YES completion:nil];
}

@end

void dev_mode_attach(UIViewController *controller, UIView *terminalView) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        [NSNotificationCenter.defaultCenter addObserverForName:GuestPolicyChangedNotification object:nil
                queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            pages_follow_policy();
        }];
    });
    DevModeMarker *marker = [DevModeMarker new];
    marker.controller = controller;
    UIButton *badge = [UIButton buttonWithType:UIButtonTypeSystem];
    badge.translatesAutoresizingMaskIntoConstraints = NO;
    badge.titleLabel.font = [UIFont monospacedSystemFontOfSize:10 weight:UIFontWeightBold];
    badge.backgroundColor = UIColor.systemOrangeColor;
    [badge setTitleColor:UIColor.blackColor forState:UIControlStateNormal];
    badge.layer.cornerRadius = 4;
    badge.clipsToBounds = YES;
    [badge addTarget:marker action:@selector(showMenu) forControlEvents:UIControlEventPrimaryActionTriggered];
    marker.badge = badge;

    UIView *line = [UIView new];
    line.translatesAutoresizingMaskIntoConstraints = NO;
    line.backgroundColor = UIColor.secondarySystemBackgroundColor;
    UILabel *label = [UILabel new];
    label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    label.adjustsFontForContentSizeCategory = YES;
    label.numberOfLines = 0;
    label.textColor = UIColor.labelColor;
    UIButton *close = [UIButton buttonWithType:UIButtonTypeSystem];
    [close setImage:[UIImage systemImageNamed:@"xmark"] forState:UIControlStateNormal];
    close.accessibilityLabel = @"Dismiss";
    [close addTarget:marker action:@selector(closeNotice) forControlEvents:UIControlEventPrimaryActionTriggered];
    [close setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [close.widthAnchor constraintGreaterThanOrEqualToConstant:44].active = YES;
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[label, close]];
    row.spacing = 8;
    row.alignment = UIStackViewAlignmentCenter;
    row.translatesAutoresizingMaskIntoConstraints = NO;
    [line addSubview:row];
    marker.line = line;
    marker.lineLabel = label;

    // The notice line, when there is one, covers the marker: it says the same
    // and more.
    UIView *view = controller.view;
    [view addSubview:badge];
    [view addSubview:line];
    [NSLayoutConstraint activateConstraints:@[
        [row.leadingAnchor constraintEqualToAnchor:line.safeAreaLayoutGuide.leadingAnchor constant:12],
        [row.trailingAnchor constraintEqualToAnchor:line.safeAreaLayoutGuide.trailingAnchor constant:-4],
        [row.topAnchor constraintEqualToAnchor:line.topAnchor constant:6],
        [row.bottomAnchor constraintEqualToAnchor:line.bottomAnchor constant:-6],
        [line.leadingAnchor constraintEqualToAnchor:view.leadingAnchor],
        [line.trailingAnchor constraintEqualToAnchor:view.trailingAnchor],
        [line.topAnchor constraintEqualToAnchor:terminalView.topAnchor],
        [badge.topAnchor constraintEqualToAnchor:terminalView.topAnchor constant:2],
        [badge.trailingAnchor constraintEqualToAnchor:terminalView.safeAreaLayoutGuide.trailingAnchor constant:-2],
        [badge.heightAnchor constraintGreaterThanOrEqualToConstant:18],
    ]];
    // The controller keeps the marker alive through the observer block.
    __weak DevModeMarker *weakMarker = marker;
    id observer = [NSNotificationCenter.defaultCenter addObserverForName:DevModeChangedNotification object:nil
            queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        [weakMarker update];
    }];
    id policyObserver = [NSNotificationCenter.defaultCenter addObserverForName:GuestPolicyChangedNotification
            object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        [weakMarker update];
    }];
    static char key;
    objc_setAssociatedObject(controller, &key, @[marker, observer, policyObserver], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [marker update];
}

#endif
