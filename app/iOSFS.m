//
//  iOSFS.m
//  iSH
//
//  Created by Noah Peeters on 26.10.19.
//

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "SceneDelegate.h"
#include "iOSFS.h"
#include "kernel/fs.h"
#include "kernel/errno.h"
#include "fs/path.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestPolicy.h"
#import "InboundFiles.h"
#import "LinuxUserSetup.h"
#import "Theme.h"
#include "kernel/task.h"
#endif
#include "fs/real.h"
#include "MountPointPolicy.h"

int fakefs_bind_mount(const char *linux_path, const char *host_path, bool read_only);
int fakefs_bind_unmount(const char *linux_path);
int fakefs_bind_set_owner(uid_t_ uid, uid_t_ gid, const char *home);

const NSFileCoordinatorWritingOptions NSFileCoordinatorWritingForCreating = NSFileCoordinatorWritingForMerging;

@interface DirectoryPicker : NSObject <UIDocumentPickerDelegate, UIAdaptivePresentationControllerDelegate>

@property NSArray<NSURL *> *urls;
@property lock_t lock;
@property cond_t cond;

@end

@implementation DirectoryPicker

- (instancetype)init {
    if (self = [super init]) {
        lock_init(&_lock);
        cond_init(&_cond);
    }
    return self;
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    [self documentPicker:controller didPickDocumentsAtURLs:@[]];
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    [self documentPickerWasCancelled:(UIDocumentPickerViewController *)presentationController];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    lock(&_lock);
    self.urls = urls;
    notify(&_cond);
    unlock(&_lock);
}

- (int)askForURL:(NSURL **)url {
    TerminalViewController *terminalViewController = currentTerminalViewController;
    if (!terminalViewController)
        return _ENODEV;

    dispatch_async(dispatch_get_main_queue(), ^(void) {
        UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ UTTypeFolder ]];
        picker.delegate = self;
        if (@available(iOS 13, *)) {
        } else {
            picker.allowsMultipleSelection = YES;
        }
        picker.presentationController.delegate = self;
        [terminalViewController presentViewController:picker animated:true completion:nil];
    });

    lock(&_lock);
    while (_urls == nil) {
        int err = wait_for(&_cond, &_lock, NULL);
        if (err < 0) {
            unlock(&_lock);
            return err;
        }
    }
    NSArray<NSURL *> *urls = _urls;
    _urls = nil;
    unlock(&_lock);
    
    if (@available(iOS 13, *)) {
        assert(urls.count <= 1);
    }
    if (urls.count == 0)
        return _ECANCELED;
    *url = urls[0];
    return 0;
}

- (void)dealloc {
    cond_destroy(&_cond);
}

@end

static NSURL *url_for_mount(struct mount *mount) {
    return (__bridge NSURL *) mount->data;
}

static NSString *const kMountBookmarks = @"iOS Mount Bookmarks";
static NSString *const kExternalFolderMounts = @"iOS External Folder Mounts";
static NSString *const kExternalFolderMountBookmarkKey = @"bookmark";
static NSString *const kExternalFolderMountPathKey = @"path";
static NSString *const kExternalFolderMountDisplayNameKey = @"displayName";
static NSString *const kExternalFolderMountReadOnlyKey = @"readOnly";
static NSString *const kExternalFolderMountPointKey = @"mountPoint";
static NSString *const kExternalFolderMountKindKey = @"kind";
static NSString *const kExternalFolderMountConfirmedKey = @"pointConfirmed";
#define BOOKMARK_PATH_ENCODING NSISOLatin1StringEncoding
#define EXTERNAL_MOUNT_NAME_ATTEMPTS 1000
// To avoid locking issues, only access from the main thread
static NSMutableDictionary<NSString *, NSData *> *ios_mount_bookmarks;
static NSMutableDictionary<NSString *, NSDictionary<NSString *, id> *> *external_folder_mounts;
static NSMutableDictionary<NSString *, NSURL *> *external_folder_mount_urls;
// Why a mount is not available in this launch, and which bookmarks were renewed.
static NSMutableDictionary<NSString *, NSString *> *external_folder_mount_errors;
static NSMutableSet<NSString *> *external_folder_mounts_renewed;
static bool mount_from_bookmarks = false; // This is a hack because I am bad at parameter passing

static bool safe_mode_on(void) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    return guest_policy_safe_mode();
#else
    return false;
#endif
}


extern struct mount *g_fakefs_mount;
bool fakefs_bind_mount_translate_path(const char *path, char *out_path, size_t out_size);

static void ensure_ios_mount_bookmarks_loaded(void) {
    if (ios_mount_bookmarks != nil)
        return;

    ios_mount_bookmarks = [NSUserDefaults.standardUserDefaults dictionaryForKey:kMountBookmarks].mutableCopy;
    if (ios_mount_bookmarks == nil)
        ios_mount_bookmarks = [NSMutableDictionary new];
}
static void sync_bookmarks(void) {
    ensure_ios_mount_bookmarks_loaded();
    [NSUserDefaults.standardUserDefaults setObject:ios_mount_bookmarks forKey:kMountBookmarks];
}
static NSString *mount_point_for_external_mount(NSString *name, NSDictionary<NSString *, id> *entry);
static BOOL is_shared_mount_name(NSString *name) {
    return [name isEqualToString:SHARED_MOUNT_NAME];
}
static void ensure_external_folder_mounts_loaded(void) {
    if (external_folder_mounts != nil)
        return;

    external_folder_mounts = [NSUserDefaults.standardUserDefaults dictionaryForKey:kExternalFolderMounts].mutableCopy;
    if (external_folder_mounts == nil)
        external_folder_mounts = [NSMutableDictionary new];
    external_folder_mount_urls = [NSMutableDictionary new];
    external_folder_mount_errors = [NSMutableDictionary new];
    external_folder_mounts_renewed = [NSMutableSet new];
    // The shared folder's name is reserved: a mount picked under that name
    // before it existed is renamed, and keeps its mount point.
    NSDictionary<NSString *, id> *taken = external_folder_mounts[SHARED_MOUNT_NAME];
    if (taken != nil) {
        NSString *name = SHARED_MOUNT_NAME;
        for (NSUInteger suffix = 2; suffix < EXTERNAL_MOUNT_NAME_ATTEMPTS && external_folder_mounts[name] != nil; suffix++)
            name = [NSString stringWithFormat:@"%@-%lu", SHARED_MOUNT_NAME, (unsigned long) suffix];
        NSMutableDictionary<NSString *, id> *entry = taken.mutableCopy;
        entry[kExternalFolderMountPointKey] = mount_point_for_external_mount(SHARED_MOUNT_NAME, taken);
        [external_folder_mounts removeObjectForKey:SHARED_MOUNT_NAME];
        external_folder_mounts[name] = entry;
        [NSUserDefaults.standardUserDefaults setObject:external_folder_mounts forKey:kExternalFolderMounts];
    }
}
static void sync_external_folder_mounts(void) {
    ensure_external_folder_mounts_loaded();
    [NSUserDefaults.standardUserDefaults setObject:external_folder_mounts forKey:kExternalFolderMounts];
}
static NSString *mount_point_for_external_folder_name(NSString *name) {
    return [@"/mnt" stringByAppendingPathComponent:name];
}
static NSString *mount_point_for_external_mount(NSString *name, NSDictionary<NSString *, id> *entry) {
    NSString *point = entry[kExternalFolderMountPointKey];
    if ([point isKindOfClass:NSString.class] && [point hasPrefix:@"/"] && point.length > 1)
        return point;
    return mount_point_for_external_folder_name(name);
}
static BOOL external_mount_read_only(NSDictionary<NSString *, id> *entry) {
    id value = entry[kExternalFolderMountReadOnlyKey];
    return [value isKindOfClass:NSNumber.class] && [value boolValue];
}
static NSError *external_folder_mount_error(NSInteger code, NSString *message) {
    return [NSError errorWithDomain:@"io.carmo.ios-linuxkit.mounts"
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey: message}];
}
static NSString *sanitized_external_folder_name(NSString *name) {
    if (name.length == 0)
        name = @"folder";

    NSMutableString *result = [NSMutableString new];
    BOOL lastWasSeparator = NO;
    for (NSUInteger i = 0; i < name.length; i++) {
        unichar c = [name characterAtIndex:i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.') {
            [result appendFormat:@"%C", c];
            lastWasSeparator = NO;
        } else if (c == '-' || !lastWasSeparator) {
            [result appendString:@"-"];
            lastWasSeparator = YES;
        }
    }

    NSCharacterSet *trimCharacters = [NSCharacterSet characterSetWithCharactersInString:@"-."];
    NSString *trimmed = [result stringByTrimmingCharactersInSet:trimCharacters];
    if (trimmed.length == 0 || [trimmed isEqualToString:@"."] || [trimmed isEqualToString:@".."])
        return @"folder";
    return trimmed;
}

static BOOL guest_path_is_normalized(NSString *path) {
    if (![path hasPrefix:@"/"] || path.length < 2 || [path hasSuffix:@"/"])
        return NO;
    NSArray<NSString *> *components = [path componentsSeparatedByString:@"/"];
    for (NSUInteger i = 1; i < components.count; i++) {
        NSString *component = components[i];
        if (component.length == 0 || [component isEqualToString:@"."] || [component isEqualToString:@".."])
            return NO;
    }
    return YES;
}

static BOOL host_directory_is_empty(int dir_fd, const char *path) {
    int fd = openat(dir_fd, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return NO;
    DIR *dir = fdopendir(fd);
    if (dir == NULL) {
        close(fd);
        return NO;
    }
    BOOL empty = YES;
    struct dirent *entry;
    while (empty && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            empty = NO;
    }
    closedir(dir);
    return empty;
}

// Mounting replaces whatever is at the mount point in the root filesystem, so
// a new mount point must be absent (with a directory as parent) or an empty
// directory, and must not be inside or around another mount: there it would
// change the host folder of that mount. Returns 0 or a negative errno.
// The rules of MountPointPolicy.h: system locations never, places outside
// /mnt, /media and the home directories only when the user confirmed the
// exact path. Returns 0, _EPERM or _EACCES.
static int external_mount_point_policy(NSString *point, BOOL confirmed) {
    if (!mount_point_normalized(point.fileSystemRepresentation))
        return _EINVAL;
    switch (mount_point_classify(point.fileSystemRepresentation, NULL)) {
        case MOUNT_POINT_ALLOWED: return 0;
        case MOUNT_POINT_NEEDS_WARNING: return confirmed ? 0 : _EACCES;
        default: return _EPERM;
    }
}

static int external_mount_point_check(NSString *point) {
    if (!guest_path_is_normalized(point))
        return _EINVAL;
    if (g_fakefs_mount == NULL)
        return _ENODEV;
    // The shared folder's place is reserved, mounted or not.
    if ([point isEqualToString:SHARED_MOUNT_POINT] || [point hasPrefix:[SHARED_MOUNT_POINT stringByAppendingString:@"/"]] ||
            [SHARED_MOUNT_POINT hasPrefix:[point stringByAppendingString:@"/"]])
        return _EBUSY;
    for (NSString *name in external_folder_mounts) {
        NSString *other = mount_point_for_external_mount(name, external_folder_mounts[name]);
        if ([point isEqualToString:other] || [point hasPrefix:[other stringByAppendingString:@"/"]] ||
                [other hasPrefix:[point stringByAppendingString:@"/"]])
            return _EBUSY;
    }
    char translated[PATH_MAX];
    if (fakefs_bind_mount_translate_path(point.fileSystemRepresentation, translated, sizeof(translated)))
        return _EBUSY;

    const char *relative = fix_path(point.fileSystemRepresentation);
    NSString *parent = point.stringByDeletingLastPathComponent;
    const char *parent_relative = [parent isEqualToString:@"/"] ? "." : fix_path(parent.fileSystemRepresentation);
    struct stat st;
    if (fstatat(g_fakefs_mount->root_fd, parent_relative, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return _ENOENT;
    if (!S_ISDIR(st.st_mode))
        return _ENOTDIR;
    if (fstatat(g_fakefs_mount->root_fd, relative, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : _EEXIST;
    if (S_ISDIR(st.st_mode) && host_directory_is_empty(g_fakefs_mount->root_fd, relative))
        return 0;
    return _EEXIST;
}

static NSString *external_mount_point_failure(int err, NSString *point) {
    switch (err) {
        case _EEXIST:
            return [NSString stringWithFormat:@"%@ already exists and is not an empty folder.", point];
        case _EBUSY:
            return [NSString stringWithFormat:@"%@ is inside another mount or contains one.", point];
        case _EINVAL:
            return [NSString stringWithFormat:@"%@ is not an absolute ASCII path without \".\" or \"..\".", point];
        case _EPERM:
            return [NSString stringWithFormat:@"%@ is a system location; folders are never mounted there.", point];
        case _EACCES:
            return [NSString stringWithFormat:@"%@ is outside /mnt, /media and the home directories, so the user has to confirm it.", point];
        case _ENOENT:
        case _ENOTDIR:
            return [NSString stringWithFormat:@"The folder that would contain %@ does not exist.", point];
        default:
            return [NSString stringWithFormat:@"Nothing can be mounted at %@ (error %d).", point, err];
    }
}

static NSString *external_mount_bind_failure(int err, NSString *point) {
    if (err == _ENOMEM)
        return @"No more mounts can be added; remove one first.";
    if (err == _ENOENT)
        return @"The item no longer exists.";
    return [NSString stringWithFormat:@"The item could not be mounted at %@ (error %d).", point, err];
}

// A unique mount name. For mounts at the default point, the name also has to
// be free in /mnt.
static NSString *unique_external_folder_name(NSString *baseName, BOOL defaultPoint) {
    ensure_external_folder_mounts_loaded();

    NSString *candidate = baseName;
    for (NSUInteger suffix = 2; suffix < EXTERNAL_MOUNT_NAME_ATTEMPTS; suffix++) {
        int err = defaultPoint ? external_mount_point_check(mount_point_for_external_folder_name(candidate)) : 0;
        if (external_folder_mounts[candidate] == nil && !is_shared_mount_name(candidate) && err != _EEXIST && err != _EBUSY)
            break;
        candidate = [NSString stringWithFormat:@"%@-%lu", baseName, (unsigned long) suffix];
    }
    return candidate;
}

static NSDictionary<NSString *, id> *describe_external_mount(NSString *name) {
    NSDictionary<NSString *, id> *entry = external_folder_mounts[name];
    NSString *displayName = [entry[kExternalFolderMountDisplayNameKey] isKindOfClass:NSString.class] ? entry[kExternalFolderMountDisplayNameKey] : name;
    NSString *path = [entry[kExternalFolderMountPathKey] isKindOfClass:NSString.class] ? entry[kExternalFolderMountPathKey] : @"";
    NSString *kind = [entry[kExternalFolderMountKindKey] isEqual:@"file"] ? @"file" : @"folder";
    NSString *error = external_folder_mount_errors[name];
    NSMutableDictionary<NSString *, id> *description = [@{
        @"name": name,
        @"displayName": displayName,
        @"path": path,
        @"mountPoint": mount_point_for_external_mount(name, entry),
        @"kind": kind,
        @"readOnly": @(external_mount_read_only(entry)),
        @"mounted": @(external_folder_mount_urls[name] != nil && error == nil),
        @"renewed": @([external_folder_mounts_renewed containsObject:name]),
    } mutableCopy];
    if (error != nil)
        description[@"error"] = error;
    return description;
}

// A mount that is not bound in this launch must not leave the link of an
// earlier launch in the root filesystem: paths below it would reach the
// folder without the bind table, its read-only flag included. The link is
// replaced by an empty directory until the mount is bound again.
static void park_unbound_mount_point(NSString *point) {
    char translated[PATH_MAX];
    if (g_fakefs_mount == NULL || fakefs_bind_mount_translate_path(point.fileSystemRepresentation, translated, sizeof(translated)))
        return;
    const char *relative = fix_path(point.fileSystemRepresentation);
    struct stat st;
    if (fstatat(g_fakefs_mount->root_fd, relative, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode) &&
            unlinkat(g_fakefs_mount->root_fd, relative, 0) == 0)
        mkdirat(g_fakefs_mount->root_fd, relative, 0755);
}

// --- Restoring mounts ---
//
// A bookmark is resolved, opened and checked off the main thread: a slow or
// offline provider (an SMB server out of reach, a third-party provider that
// has to start) can take long, and at launch the main thread must not wait
// for it, or the launch watchdog ends the app. A launch or refresh waits at
// most MOUNT_RESOLVE_WAIT seconds for all bookmarks together; a mount that is
// not ready by then is listed as unavailable, its mount point stays parked,
// and it is bound when its bookmark resolves. Binding and every table here
// stay on the main thread.

#define MOUNT_RESOLVE_WAIT 1.5

@interface TermiosMountResolution : NSObject
@property NSString *name;
@property NSData *bookmark;
@property NSUInteger generation;
// Set by the resolving thread; url is nil when it failed, with error set.
@property NSURL *url;
@property BOOL stale;
@property NSString *error;
// Guarded by @synchronized (self): finished resolving, and finished after
// the bounded wait (the main thread then binds it when it arrives).
@property BOOL done;
@property BOOL late;
@end

@implementation TermiosMountResolution
@end

// The latest resolution started for each mount; older ones are discarded.
static NSMutableDictionary<NSString *, NSNumber *> *external_folder_mount_generations;

static void resolve_bookmark(TermiosMountResolution *job) {
    BOOL stale = NO;
    NSError *error = nil;
    NSURL *url = [NSURL URLByResolvingBookmarkData:job.bookmark
                                           options:0
                                     relativeToURL:nil
                               bookmarkDataIsStale:&stale
                                             error:&error];
    if (url == nil) {
        NSLog(@"restoring external folder mount %@ failed: %@", job.name, error);
        job.error = error.localizedDescription ?: @"The bookmark could not be resolved.";
        return;
    }
    if (![url startAccessingSecurityScopedResource]) {
        NSLog(@"restoring external folder mount %@ failed: permission denied", job.name);
        job.error = @"Permission to access the item was denied.";
        return;
    }
    if (![url checkResourceIsReachableAndReturnError:&error]) {
        [url stopAccessingSecurityScopedResource];
        job.error = error.localizedDescription ?: @"The item cannot be reached.";
        return;
    }
    job.url = url;
    job.stale = stale;
}

// Binds a mount whose bookmark was resolved (main thread), keeping
// security-scoped access for as long as it stays mounted. Returns YES when
// the stored entry changed.
static BOOL finish_external_mount(TermiosMountResolution *job) {
    NSString *name = job.name;
    NSDictionary<NSString *, id> *entry = external_folder_mounts[name];
    // Removed, picked again or resolved again since: give the access back.
    if (entry == nil || ![entry[kExternalFolderMountBookmarkKey] isEqual:job.bookmark] ||
            external_folder_mount_generations[name].unsignedIntegerValue != job.generation) {
        [job.url stopAccessingSecurityScopedResource];
        return NO;
    }
    NSString *point = mount_point_for_external_mount(name, entry);
    NSURL *url = job.url;
    NSURL *bound = external_folder_mount_urls[name];
    BOOL same = url != nil && bound != nil && [bound.path isEqualToString:url.path];
    if (same) {
        [url stopAccessingSecurityScopedResource];
        url = bound;
    }
    NSString *failure = job.error;
    enum mount_source_state state = url != nil ? MOUNT_SOURCE_READY : MOUNT_SOURCE_FAILED;
    if (state == MOUNT_SOURCE_READY) {
        // Mounts made before the mount point rules are held to them as well.
        int err = external_mount_point_policy(point, [entry[kExternalFolderMountConfirmedKey] isEqual:@YES]);
        if (err < 0) {
            failure = external_mount_point_failure(err, point);
            state = MOUNT_SOURCE_FAILED;
        }
    }
    if (state == MOUNT_SOURCE_READY && mount_point_launch_action(safe_mode_on(), state) == MOUNT_POINT_BIND) {
        int err = fakefs_bind_mount(point.fileSystemRepresentation, url.path.fileSystemRepresentation,
                external_mount_read_only(entry));
        if (err < 0) {
            NSLog(@"binding external folder mount %@ failed with error %d", name, err);
            failure = external_mount_bind_failure(err, point);
            state = MOUNT_SOURCE_FAILED;
        }
    } else if (state == MOUNT_SOURCE_READY) {
        failure = @"Safe mode is on.";
        state = MOUNT_SOURCE_FAILED;
    }
    if (state != MOUNT_SOURCE_READY) {
        if (!same)
            [url stopAccessingSecurityScopedResource];
        external_folder_mount_errors[name] = failure ?: @"The item cannot be reached.";
        park_unbound_mount_point(point);
        return NO;
    }
    if (!same) {
        [bound stopAccessingSecurityScopedResource];
        external_folder_mount_urls[name] = url;
    }
    [external_folder_mount_errors removeObjectForKey:name];

    NSMutableDictionary<NSString *, id> *updatedEntry = entry.mutableCopy;
    if (job.stale) {
        NSData *renewed = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil];
        if (renewed != nil) {
            updatedEntry[kExternalFolderMountBookmarkKey] = renewed;
            [external_folder_mounts_renewed addObject:name];
        }
    }
    updatedEntry[kExternalFolderMountPathKey] = url.path ?: @"";
    if ([updatedEntry isEqualToDictionary:entry])
        return NO;
    external_folder_mounts[name] = updatedEntry;
    return YES;
}

static void apply_external_folder_mounts(void) {
    ensure_external_folder_mounts_loaded();
    if (external_folder_mount_generations == nil)
        external_folder_mount_generations = [NSMutableDictionary new];

    BOOL updated = NO;
    NSMutableArray<TermiosMountResolution *> *jobs = [NSMutableArray array];
    dispatch_group_t group = dispatch_group_create();
    for (NSString *name in external_folder_mounts.allKeys.copy) {
        NSDictionary<NSString *, id> *entry = external_folder_mounts[name];
        NSData *bookmark = entry[kExternalFolderMountBookmarkKey];
        if (![bookmark isKindOfClass:NSData.class]) {
            park_unbound_mount_point(mount_point_for_external_mount(name, entry));
            [external_folder_mounts removeObjectForKey:name];
            [external_folder_mount_errors removeObjectForKey:name];
            updated = YES;
            continue;
        }
        TermiosMountResolution *job = [TermiosMountResolution new];
        job.name = name;
        job.bookmark = bookmark;
        job.generation = external_folder_mount_generations[name].unsignedIntegerValue + 1;
        external_folder_mount_generations[name] = @(job.generation);
        [jobs addObject:job];
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            resolve_bookmark(job);
            @synchronized (job) {
                job.done = YES;
                if (job.late) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (finish_external_mount(job))
                            sync_external_folder_mounts();
                    });
                }
            }
        });
    }
    dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (MOUNT_RESOLVE_WAIT * NSEC_PER_SEC)));
    for (TermiosMountResolution *job in jobs) {
        BOOL done;
        @synchronized (job) {
            done = job.done;
            job.late = !done;
        }
        if (done) {
            updated |= finish_external_mount(job);
        } else if (external_folder_mount_urls[job.name] == nil) {
            // Not ready yet: unavailable and parked until it resolves.
            NSString *point = mount_point_for_external_mount(job.name, external_folder_mounts[job.name]);
            if (mount_point_launch_action(safe_mode_on(), MOUNT_SOURCE_PENDING) == MOUNT_POINT_PARK)
                park_unbound_mount_point(point);
            external_folder_mount_errors[job.name] = @"Waiting for the provider of this folder to answer; it is "
                    "mounted when it does.";
        }
    }
    if (updated)
        sync_external_folder_mounts();
}

// Unbinds a mount and gives up its security-scoped access; the stored entry
// is left to the caller.
static void unbind_external_mount(NSString *name) {
    NSString *point = mount_point_for_external_mount(name, external_folder_mounts[name]);
    if (fakefs_bind_unmount(point.fileSystemRepresentation) < 0 && g_fakefs_mount != NULL) {
        // A mount that was never bound in this launch leaves its link behind.
        // Only bind mounts create host symbolic links in the root filesystem.
        const char *relative = fix_path(point.fileSystemRepresentation);
        struct stat st;
        if (fstatat(g_fakefs_mount->root_fd, relative, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
            unlinkat(g_fakefs_mount->root_fd, relative, 0);
    }
    [external_folder_mount_urls[name] stopAccessingSecurityScopedResource];
    [external_folder_mount_urls removeObjectForKey:name];
    [external_folder_mount_errors removeObjectForKey:name];
    [external_folder_mounts_renewed removeObject:name];
}

// --- The shared folder ---
//
// The app's Documents directory, which the Files app shows as On My iPhone >
// Termios, is bound at SHARED_MOUNT_POINT at every launch through the same
// mount point rules and fakefs bind mount as a picked folder. It has no
// bookmark: the container path can change with every app update, so the
// path is looked up at each launch. It is listed with the picked mounts under
// SHARED_MOUNT_NAME, which picked mounts never get, and cannot be removed;
// only its read-only flag can change.

static NSString *const kSharedReadOnlyKey = @"Shared Folder Read-only";
static NSString *const kSharedReadmeKey = @"Shared Folder Readme Written";
static NSString *const kSharedLinkKey = @"Shared Folder Link Offered";
// Why the shared folder is not mounted in this launch; nil once it is.
static NSString *shared_mount_error = @"Not mounted yet.";
static BOOL shared_mount_bound;

static NSString *shared_folder_path(void) {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

static BOOL shared_mount_read_only(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:kSharedReadOnlyKey];
}

// Where the shared folder would collide with a picked mount, or nil.
static NSString *shared_mount_conflict(void) {
    NSString *point = SHARED_MOUNT_POINT;
    for (NSString *name in external_folder_mounts) {
        NSString *other = mount_point_for_external_mount(name, external_folder_mounts[name]);
        if ([point isEqualToString:other] || [point hasPrefix:[other stringByAppendingString:@"/"]] ||
                [other hasPrefix:[point stringByAppendingString:@"/"]])
            return name;
    }
    return nil;
}

// The mount point may be missing, an empty directory, or the host link a
// bind mount of an earlier launch left; anything else is guest files, and a
// mount is never placed over those.
static int shared_mount_point_check(void) {
    if (g_fakefs_mount == NULL)
        return _ENODEV;
    if (shared_mount_conflict() != nil)
        return _EBUSY;
    const char *relative = fix_path(SHARED_MOUNT_POINT.fileSystemRepresentation);
    struct stat st;
    if (fstatat(g_fakefs_mount->root_fd, "mnt", &st, AT_SYMLINK_NOFOLLOW) < 0 || !S_ISDIR(st.st_mode))
        return _ENOENT;
    if (fstatat(g_fakefs_mount->root_fd, relative, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : _EEXIST;
    if (S_ISLNK(st.st_mode))
        return 0;
    if (S_ISDIR(st.st_mode) && host_directory_is_empty(g_fakefs_mount->root_fd, relative))
        return 0;
    return _EEXIST;
}

static NSString *shared_mount_failure(int err) {
    switch (err) {
        case _EEXIST:
            return [NSString stringWithFormat:@"%@ already holds files in Linux, so the shared folder is not "
                    "mounted over them. Move them away and run termios mounts refresh.", SHARED_MOUNT_POINT];
        case _EBUSY:
            return [NSString stringWithFormat:@"The mount %@ uses %@; remove it and run termios mounts refresh.",
                    shared_mount_conflict() ?: @"", SHARED_MOUNT_POINT];
        default:
            return external_mount_point_failure(err, SHARED_MOUNT_POINT);
    }
}

// Files the app reads back must not live in a folder Linux programs and
// other apps can write: themes move to Application Support (app/Theme.m), and
// a short note explains the folder on a fresh install.
static void prepare_shared_folder(NSString *documents) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    (void) Theme.themesDirectory;
#endif
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if ([defaults boolForKey:kSharedReadmeKey])
        return;
    [defaults setBool:YES forKey:kSharedReadmeKey];
    NSString *readme = [documents stringByAppendingPathComponent:@"README.txt"];
    NSString *text = [NSString stringWithFormat:
            @"This folder is shared between the Files app and Linux in Termios.\n\n"
            "In Linux it is %@, and ~/Termios links to it. Files put here in the Files app or by other apps "
            "appear there at once, and files written there in Linux appear here.\n\n"
            "Modes, owners and symbolic links made in Linux exist only for Linux. Settings > Mounts in Termios "
            "can make the folder read-only for Linux programs.\n\n"
            "This note can be deleted; it is not created again.\n", SHARED_MOUNT_POINT];
    [[text dataUsingEncoding:NSUTF8StringEncoding] writeToFile:readme options:NSDataWritingWithoutOverwriting error:nil];
}

// ~/Termios for the user the terminal logs in as, once: a link the user
// removes stays removed. Needs init as the current task (at boot).
static void offer_shared_link(void) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if ([defaults boolForKey:kSharedLinkKey] || current == NULL)
        return;
    [defaults setBool:YES forKey:kSharedLinkKey];
    int uid, gid;
    NSString *home;
    inbound_default_user(&uid, &gid, &home, NULL);
    struct statbuf info;
    if (generic_statat(AT_PWD, home.fileSystemRepresentation, &info, true) < 0 || (info.mode & S_IFMT) != S_IFDIR)
        return;
    NSString *link = [home stringByAppendingPathComponent:SHARED_MOUNT_NAME];
    if (generic_statat(AT_PWD, link.fileSystemRepresentation, &info, false) == 0)
        return; // never replace what is there
    // The link stays root's: giving it to the user by path afterwards could
    // give them whatever a program of theirs put at the name meanwhile. In
    // their own home the user can remove it all the same.
    generic_symlinkat(SHARED_MOUNT_POINT.fileSystemRepresentation, AT_PWD, link.fileSystemRepresentation);
#endif
}

// Binds the shared folder, or rebinds it with a new read-only flag.
static void apply_shared_mount(void) {
    ensure_external_folder_mounts_loaded();
    NSString *documents = shared_folder_path();
    if (documents == nil) {
        shared_mount_error = @"The app has no Documents folder.";
        return;
    }
    prepare_shared_folder(documents);
    // A picked folder's rules: /mnt/NAME is allowed without confirmation.
    int err = external_mount_point_policy(SHARED_MOUNT_POINT, NO);
    if (err == 0 && !shared_mount_bound)
        err = shared_mount_point_check();
    if (err == 0)
        err = fakefs_bind_mount(SHARED_MOUNT_POINT.fileSystemRepresentation, documents.fileSystemRepresentation,
                shared_mount_read_only());
    if (err < 0) {
        NSLog(@"mounting the shared folder failed with error %d", err);
        shared_mount_error = err == _ENOMEM ? external_mount_bind_failure(err, SHARED_MOUNT_POINT) :
                shared_mount_failure(err);
        if (!shared_mount_bound)
            park_unbound_mount_point(SHARED_MOUNT_POINT);
        return;
    }
    shared_mount_bound = YES;
    shared_mount_error = nil;
}

static NSDictionary<NSString *, id> *describe_shared_mount(void) {
    NSMutableDictionary<NSString *, id> *description = [@{
        @"name": SHARED_MOUNT_NAME,
        @"displayName": @"Termios (On My iPhone)",
        @"path": shared_folder_path() ?: @"",
        @"mountPoint": SHARED_MOUNT_POINT,
        @"kind": @"folder",
        @"readOnly": @(shared_mount_read_only()),
        @"mounted": @(shared_mount_bound && shared_mount_error == nil),
        @"renewed": @NO,
        @"builtin": @YES,
    } mutableCopy];
    if (shared_mount_error != nil)
        description[@"error"] = shared_mount_error;
    return description;
}

// Safe mode mounts no Files folder and not the shared folder. Their mount
// points still hold the host links of the last normal launch, which lead to
// the folders without the bind table, so they are parked; nothing is bound.
static void park_all_mount_points_for_safe_mode(void) {
    ensure_external_folder_mounts_loaded();
    if (!shared_mount_bound)
        park_unbound_mount_point(SHARED_MOUNT_POINT);
    shared_mount_error = @"Safe mode is on.";
    for (NSString *name in external_folder_mounts) {
        park_unbound_mount_point(mount_point_for_external_mount(name, external_folder_mounts[name]));
        if (external_folder_mount_urls[name] == nil)
            external_folder_mount_errors[name] = @"Safe mode is on.";
    }
}

// --- The user mounted folders are for ---
//
// Files of a mounted folder that Linux has not seen before, and the folder
// itself, belong to the user the terminal logs in as, so that this user can
// change them. This holds below /mnt, /media, and the user's home
// (fakefs_bind_set_owner); elsewhere, and without such a user, they are
// root's.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#define MOUNT_OWNER_LOGIN @"/usr/local/libexec/termios/login-as"
#define MOUNT_OWNER_POLL 0.25 // seconds
#define MOUNT_OWNER_TRIES 480 // two minutes

static BOOL mount_owner_known;
static BOOL mount_owner_waiting;

static BOOL set_mount_owner(int uid, int gid, NSString *home) {
    // Ids that do not fit their type read as negative or as INT_MAX.
    if (uid <= 0 || gid < 0 || uid == INT_MAX || gid == INT_MAX)
        return NO;
    mount_owner_known = fakefs_bind_set_owner((uid_t_) uid, (uid_t_) gid, home.UTF8String) == 0;
    return mount_owner_known;
}

// The user of the setup screen, once login-as has made it: from the host's
// side, as the main thread is no guest program then.
static BOOL find_made_user(void) {
    NSArray<NSString *> *command = linux_setup_launch_command();
    if (g_fakefs_mount == NULL || command.count != 2 || ![command[0] isEqualToString:MOUNT_OWNER_LOGIN])
        return NO;
    int fd = openat(g_fakefs_mount->root_fd, "etc/passwd", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return NO;
    NSMutableData *data = [NSMutableData data];
    struct stat info;
    char buffer[4096];
    ssize_t n;
    while (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && data.length < 1 << 20 &&
            (n = read(fd, buffer, sizeof(buffer))) > 0)
        [data appendBytes:buffer length:(NSUInteger) n];
    close(fd);
    NSString *passwd = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    for (NSString *line in [passwd componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count >= 7 && [fields[0] isEqualToString:command[1]])
            return set_mount_owner(fields[2].intValue, fields[3].intValue, fields[5]);
    }
    return NO;
}

static void wait_for_made_user(int tries) {
    if (mount_owner_known || find_made_user() || tries == 0) {
        mount_owner_waiting = NO;
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (MOUNT_OWNER_POLL * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        wait_for_made_user(tries - 1);
    });
}

// At boot, with init as the current task and before anything is mounted. On
// a new system the user comes later: Set Up notes it in the defaults, and
// the first session makes it before it starts the user's shell.
static void find_mount_owner(void) {
    int uid, gid;
    NSString *home;
    inbound_default_user(&uid, &gid, &home, NULL);
    if (set_mount_owner(uid, gid, home))
        return;
    [NSNotificationCenter.defaultCenter addObserverForName:NSUserDefaultsDidChangeNotification object:nil
            queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        if (mount_owner_known || mount_owner_waiting ||
                ![linux_setup_launch_command().firstObject isEqualToString:MOUNT_OWNER_LOGIN])
            return;
        mount_owner_waiting = YES;
        wait_for_made_user(MOUNT_OWNER_TRIES);
    }];
}
#endif

void iosfs_init(void) {
    if (safe_mode_on()) {
        park_all_mount_points_for_safe_mode();
        return;
    }
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    find_mount_owner();
#endif
    ensure_ios_mount_bookmarks_loaded();

    mount_from_bookmarks = true;
    for (NSString *path in ios_mount_bookmarks.allKeys) {
        const char *point = [path cStringUsingEncoding:BOOKMARK_PATH_ENCODING];
        int err = do_mount(&iosfs, point, point, "", 0);
        if (err < 0) {
            NSLog(@"restoring bookmark %@ failed with error %d", path, err);
            [ios_mount_bookmarks removeObjectForKey:path];
        }
    }
    mount_from_bookmarks = false;
    sync_bookmarks();
    apply_external_folder_mounts();
    apply_shared_mount();
    if (shared_mount_bound)
        offer_shared_link();
}

void iosfs_clear_all_bookmarks(void) {
    ensure_ios_mount_bookmarks_loaded();
    [ios_mount_bookmarks removeAllObjects];
    sync_bookmarks();
    ensure_external_folder_mounts_loaded();
    for (NSString *name in external_folder_mounts.allKeys.copy)
        unbind_external_mount(name);
    [external_folder_mounts removeAllObjects];
    sync_external_folder_mounts();
}

NSArray<NSDictionary<NSString *, id> *> *iosfs_external_folder_mounts(void) {
    ensure_external_folder_mounts_loaded();

    NSMutableArray<NSDictionary<NSString *, id> *> *mounts = [NSMutableArray arrayWithObject:describe_shared_mount()];
    NSArray<NSString *> *names = [external_folder_mounts.allKeys sortedArrayUsingSelector:@selector(localizedStandardCompare:)];
    for (NSString *name in names)
        [mounts addObject:describe_external_mount(name)];
    return mounts;
}

NSDictionary<NSString *, id> *iosfs_add_external_mount(NSURL *url, NSString *mountPoint, BOOL readOnly,
        BOOL pointConfirmed, NSError **error) {
    ensure_external_folder_mounts_loaded();

    if (![url startAccessingSecurityScopedResource]) {
        if (error != NULL)
            *error = external_folder_mount_error(_EPERM, @"Termios does not have permission to access that item.");
        return nil;
    }

    NSError *bookmarkError = nil;
    NSData *bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:&bookmarkError];
    if (bookmark == nil) {
        [url stopAccessingSecurityScopedResource];
        if (error != NULL)
            *error = bookmarkError ?: external_folder_mount_error(_EINVAL, @"The item could not be saved.");
        return nil;
    }
    NSNumber *isDirectory = nil;
    [url getResourceValue:&isDirectory forKey:NSURLIsDirectoryKey error:nil];

    NSString *name;
    if (mountPoint != nil) {
        name = unique_external_folder_name(sanitized_external_folder_name(mountPoint.lastPathComponent), NO);
    } else {
        name = unique_external_folder_name(sanitized_external_folder_name(url.lastPathComponent), YES);
        mountPoint = mount_point_for_external_folder_name(name);
    }
    int err = external_mount_point_policy(mountPoint, pointConfirmed);
    if (err == 0)
        err = external_mount_point_check(mountPoint);
    NSString *message = err < 0 ? external_mount_point_failure(err, mountPoint) : nil;
    if (err == 0) {
        err = fakefs_bind_mount(mountPoint.fileSystemRepresentation, url.path.fileSystemRepresentation, readOnly);
        if (err < 0)
            message = external_mount_bind_failure(err, mountPoint);
    }
    if (err < 0) {
        [url stopAccessingSecurityScopedResource];
        if (error != NULL)
            *error = external_folder_mount_error(err, message);
        return nil;
    }

    external_folder_mounts[name] = @{
        kExternalFolderMountBookmarkKey: bookmark,
        kExternalFolderMountPathKey: url.path ?: @"",
        kExternalFolderMountDisplayNameKey: url.lastPathComponent ?: name,
        kExternalFolderMountReadOnlyKey: @(readOnly),
        kExternalFolderMountPointKey: mountPoint,
        kExternalFolderMountKindKey: isDirectory != nil && !isDirectory.boolValue ? @"file" : @"folder",
        kExternalFolderMountConfirmedKey: @(pointConfirmed),
    };
    external_folder_mount_urls[name] = url;
    [external_folder_mount_errors removeObjectForKey:name];
    sync_external_folder_mounts();
    return describe_external_mount(name);
}

NSString *iosfs_external_mount_point_problem(NSString *mountPoint) {
    ensure_external_folder_mounts_loaded();

    int err = external_mount_point_policy(mountPoint, YES);
    if (err == 0)
        err = external_mount_point_check(mountPoint);
    return err < 0 ? external_mount_point_failure(err, mountPoint) : nil;
}

BOOL iosfs_add_external_folder_mount_url(NSURL *url, NSError **error) {
    return iosfs_add_external_mount(url, nil, NO, NO, error) != nil;
}

BOOL iosfs_remove_external_folder_mount(NSString *name) {
    ensure_external_folder_mounts_loaded();

    if (external_folder_mounts[name] == nil)
        return NO;
    unbind_external_mount(name);
    [external_folder_mounts removeObjectForKey:name];
    sync_external_folder_mounts();
    return YES;
}

BOOL iosfs_set_external_mount_read_only(NSString *name, BOOL readOnly, NSError **error) {
    ensure_external_folder_mounts_loaded();
    if (is_shared_mount_name(name)) {
        BOOL was = shared_mount_read_only();
        [NSUserDefaults.standardUserDefaults setBool:readOnly forKey:kSharedReadOnlyKey];
        if (shared_mount_bound) {
            int err = fakefs_bind_mount(SHARED_MOUNT_POINT.fileSystemRepresentation,
                    shared_folder_path().fileSystemRepresentation, readOnly);
            if (err < 0) {
                [NSUserDefaults.standardUserDefaults setBool:was forKey:kSharedReadOnlyKey];
                if (error != NULL)
                    *error = external_folder_mount_error(err, external_mount_bind_failure(err, SHARED_MOUNT_POINT));
                return NO;
            }
        }
        return YES;
    }

    NSDictionary<NSString *, id> *entry = external_folder_mounts[name];
    if (entry == nil)
        return NO;
    NSURL *url = external_folder_mount_urls[name];
    if (url != nil && external_folder_mount_errors[name] == nil) {
        NSString *point = mount_point_for_external_mount(name, entry);
        int err = fakefs_bind_mount(point.fileSystemRepresentation, url.path.fileSystemRepresentation, readOnly);
        if (err < 0) {
            if (error != NULL)
                *error = external_folder_mount_error(err, external_mount_bind_failure(err, point));
            return NO;
        }
    }
    NSMutableDictionary<NSString *, id> *updated = entry.mutableCopy;
    updated[kExternalFolderMountReadOnlyKey] = @(readOnly);
    external_folder_mounts[name] = updated;
    sync_external_folder_mounts();
    return YES;
}

NSArray<NSDictionary<NSString *, id> *> *iosfs_refresh_external_mounts(void) {
    // A refresh (termios mounts refresh, or the button in Settings) must not
    // mount in safe mode what the launch left unmounted.
    if (safe_mode_on()) {
        park_all_mount_points_for_safe_mode();
        return iosfs_external_folder_mounts();
    }
    apply_external_folder_mounts();
    apply_shared_mount();
    return iosfs_external_folder_mounts();
}

static int iosfs_mount(struct mount *mount) {
    NSURL *url = nil;
    if (mount_from_bookmarks) {
        NSString *bookmarkName = [NSString stringWithCString:mount->source encoding:BOOKMARK_PATH_ENCODING];
        url = [NSURL URLByResolvingBookmarkData:ios_mount_bookmarks[bookmarkName]
                                        options:0
                                  relativeToURL:nil
                            bookmarkDataIsStale:NULL
                                          error:nil];
        if (url != nil && ![url startAccessingSecurityScopedResource]) {
            return _EPERM;
        }
    }

    if (url == nil) {
        DirectoryPicker *picker = [DirectoryPicker new];
        int err = [picker askForURL:&url];
        if (err)
            return err;
        if (![url startAccessingSecurityScopedResource])
            return _EPERM;
    }

    // Overwrite url & base path
    mount->data = (void *) CFBridgingRetain(url);
    free((void *) mount->source);
    mount->source = strdup([[url path] UTF8String]);

    if (mount_param_flag(mount->info, "unsafe")) {
        mount->fs = &iosfs_unsafe;
    }

    if (!mount_from_bookmarks) {
        NSData *bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil];
        NSString *path = [NSString stringWithCString:mount->point encoding:BOOKMARK_PATH_ENCODING];
        if (bookmark != nil) {
            dispatch_async(dispatch_get_main_queue(), ^{
                ios_mount_bookmarks[path] = bookmark;
                sync_bookmarks();
            });
        }
    }

    return realfs.mount(mount);
}

static int iosfs_umount(struct mount *mount) {
    NSString *path = [NSString stringWithCString:mount->point encoding:BOOKMARK_PATH_ENCODING];
    dispatch_async(dispatch_get_main_queue(), ^{
        [ios_mount_bookmarks removeObjectForKey:path];
        sync_bookmarks();
    });
    NSURL *url = url_for_mount(mount);
    [url stopAccessingSecurityScopedResource];
    CFBridgingRelease(mount->data);
    return 0;
}

static NSURL *url_for_path_in_mount(struct mount *mount, const char *path) {
    if (path[0] == '/')
        path++;
    return [url_for_mount(mount) URLByAppendingPathComponent:[NSString stringWithUTF8String:path] isDirectory:NO];
}

const char *path_for_url_in_mount(struct mount *mount, NSURL *url, const char *fallback) {
    NSString *mount_path = url_for_mount(mount).path;
    NSString *url_path = url.path;

    // The `/private` prefix is a special case as described in the documentation of `URLByStandardizingPath`.
    if ([mount_path hasPrefix:@"/private/"]) mount_path = [mount_path substringFromIndex:8];
    if ([url_path   hasPrefix:@"/private/"]) url_path   = [url_path   substringFromIndex:8];

    if (![url_path hasPrefix:mount_path])
        return fallback;

    return [url_path substringFromIndex:[mount_path length]].UTF8String;
}

static int iosfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat);
extern const struct fd_ops iosfs_fdops;

static int posixErrorFromNSError(NSError *error) {
    if (error == nil)
        return 0;
    while (error != nil) {
        if ([error.domain isEqualToString:NSPOSIXErrorDomain]) {
            return err_map((int) error.code);
        }
        error = error.userInfo[NSUnderlyingErrorKey];
    }
    return _EINVAL;
}

static int combine_error(NSError *coordinatorError, int err) {
    int posix_error = posixErrorFromNSError(coordinatorError);
    return posix_error ? posix_error : err;
}

static struct fd *iosfs_open(struct mount *mount, const char *path, int flags, int mode) {
    NSURL *url = url_for_path_in_mount(mount, path);

    // FIXME: this does a redundant file coordination operation
    struct statbuf stats;
    int err = iosfs_stat(mount, path, &stats);

    if (err == 0 && S_ISREG(stats.mode)) {
        NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];

        __block NSError *error = nil;
        __block struct fd *fd;
        __block dispatch_semaphore_t file_opened = dispatch_semaphore_create(0);

        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^(void){
            void (^operation)(NSURL *url) = ^(NSURL *url) {
                fd = realfs_open(mount, path_for_url_in_mount(mount, url, path), flags, mode);

                if (IS_ERR(fd)) {
                    dispatch_semaphore_signal(file_opened);
                } else {
                    fd->ops = &iosfs_fdops;
                    dispatch_semaphore_t file_closed = dispatch_semaphore_create(0);
                    fd->data = (__bridge void *) file_closed;
                    dispatch_semaphore_signal(file_opened);
                    dispatch_semaphore_wait(file_closed, DISPATCH_TIME_FOREVER);
                }
            };

            int options;
            if (!(flags & O_WRONLY_) && !(flags & O_RDWR_)) {
                options = NSFileCoordinatorReadingWithoutChanges;
            } else if (flags & O_CREAT_) {
                options = NSFileCoordinatorWritingForCreating;
            } else {
                options = NSFileCoordinatorWritingForMerging;
            }
            [coordinator coordinateReadingItemAtURL:url options:options error:&error byAccessor:operation];
        });
        
        dispatch_semaphore_wait(file_opened, DISPATCH_TIME_FOREVER);

        int posix_error = posixErrorFromNSError(error);
        return posix_error ? ERR_PTR(posix_error) : fd;
    }
        
    struct fd *fd = realfs_open(mount, path, flags, mode);
    if (!IS_ERR(fd))
        fd->ops = &iosfs_fdops;
    return fd;
}

int iosfs_close(struct fd *fd) {
    int err = realfs.close(fd);
    if (fd->data != NULL) {
        dispatch_semaphore_t file_closed = (__bridge dispatch_semaphore_t) fd->data;
        dispatch_semaphore_signal(file_closed);
    }
    return err;
}

static int iosfs_rename(struct mount *mount, const char *src, const char *dst) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *src_url = url_for_path_in_mount(mount, src);
    NSURL *dst_url = url_for_path_in_mount(mount, dst);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:src_url options:NSFileCoordinatorWritingForMoving error:&error byAccessor:^(NSURL *url) {
        [coordinator itemAtURL:url willMoveToURL:dst_url];
        err = realfs.rename(mount, path_for_url_in_mount(mount, url, src), dst);
        [coordinator itemAtURL:url didMoveToURL:dst_url];
    }];

    return combine_error(error, err);
}

static int iosfs_symlink(struct mount *mount, const char *target, const char *link) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *dst_url = url_for_path_in_mount(mount, link);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:dst_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.symlink(mount, path_for_url_in_mount(mount, url, target), link);
    }];

    return combine_error(error, err);
}

static int iosfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.mknod(mount, path_for_url_in_mount(mount, url, path), mode, dev);
    }];

    return combine_error(error, err);
}

static int iosfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingContentIndependentMetadataOnly error:&error byAccessor:^(NSURL *url) {
        err = realfs.setattr(mount, path_for_url_in_mount(mount, url, path), attr);
    }];

    return combine_error(error, err);
}

static int iosfs_fsetattr(struct fd *fd, struct attr attr) {
    return realfs.fsetattr(fd, attr);
}

static ssize_t iosfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block ssize_t size;

    [coordinator coordinateReadingItemAtURL:in_url options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:^(NSURL *url) {
        size = realfs.readlink(mount, path_for_url_in_mount(mount, url, path), buf, bufsize);
    }];

    int posix_error = posixErrorFromNSError(error);
    return posix_error ? posix_error : size;
}

static int iosfs_getpath(struct fd *fd, char *buf) {
    return realfs.getpath(fd, buf);
}

static int iosfs_link(struct mount *mount, const char *src, const char *dst) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *dst_url = url_for_path_in_mount(mount, dst);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:dst_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.link(mount, src, path_for_url_in_mount(mount, url, dst));
    }];

    return combine_error(error, err);
}

static int iosfs_unlink(struct mount *mount, const char *path) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForDeleting error:&error byAccessor:^(NSURL *url) {
        err = realfs.unlink(mount, path_for_url_in_mount(mount, url, path));
    }];

    return combine_error(error, err);
}

static int iosfs_rmdir(struct mount *mount, const char *path) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForDeleting error:&error byAccessor:^(NSURL *url) {
        err = realfs.rmdir(mount, path_for_url_in_mount(mount, url, path));
    }];

    return combine_error(error, err);
}

static int iosfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateReadingItemAtURL:in_url options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:^(NSURL *url) {
        err = realfs.stat(mount, path_for_url_in_mount(mount, url, path), fake_stat);
    }];

    return combine_error(error, err);
}

static int iosfs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    int err = realfs.fstat(fd, fake_stat);
    return err;
}

static int iosfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingContentIndependentMetadataOnly error:&error byAccessor:^(NSURL *url) {
        err = realfs.utime(mount, path_for_url_in_mount(mount, url, path), atime, mtime);
    }];

    return combine_error(error, err);
}

static int iosfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.mkdir(mount, path_for_url_in_mount(mount, url, path), mode);
    }];

    return combine_error(error, err);
}

static int iosfs_flock(struct fd *fd, int operation) {
    return realfs.flock(fd, operation);
}

const struct fs_ops iosfs = {
    .name = "ios", .magic = 0x694f5320,
    .mount = iosfs_mount,
    .umount = iosfs_umount,
    .statfs = realfs_statfs,

    .open = iosfs_open,
    .readlink = iosfs_readlink,
    .link = iosfs_link,
    .unlink = iosfs_unlink,
    .rmdir = iosfs_rmdir,
    .rename = iosfs_rename,
    .symlink = iosfs_symlink,
    .mknod = iosfs_mknod,

    .close = iosfs_close,
    .stat = iosfs_stat,
    .fstat = iosfs_fstat,
    .setattr = iosfs_setattr,
    .fsetattr = iosfs_fsetattr,
    .utime = iosfs_utime,
    .getpath = iosfs_getpath,
    .flock = iosfs_flock,

    .mkdir = iosfs_mkdir,
};

const struct fs_ops iosfs_unsafe = {
    .name = "ios-unsafe", .magic = 0x694f5321,
    .mount = iosfs_mount,
    .umount = iosfs_umount,
    .statfs = realfs_statfs,

    .open = realfs_open,
    .readlink = realfs_readlink,
    .link = realfs_link,
    .unlink = realfs_unlink,
    .rmdir = realfs_rmdir,
    .rename = realfs_rename,
    .symlink = realfs_symlink,
    .mknod = realfs_mknod,

    .close = realfs_close,
    .stat = realfs_stat,
    .fstat = realfs_fstat,
    .setattr = realfs_setattr,
    .fsetattr = realfs_fsetattr,
    .utime = realfs_utime,
    .getpath = realfs_getpath,
    .flock = realfs_flock,

    .mkdir = realfs_mkdir,
};

const struct fd_ops iosfs_fdops = {
    .read = realfs_read,
    .write = realfs_write,
    .readdir = realfs_readdir,
    .telldir = realfs_telldir,
    .seekdir = realfs_seekdir,
    .lseek = realfs_lseek,
    .mmap = realfs_mmap,
    .poll = realfs_poll,
    .fsync = realfs_fsync,
    .close = iosfs_close,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
};
