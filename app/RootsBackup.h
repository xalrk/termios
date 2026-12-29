#ifndef ROOTS_BACKUP_H
#define ROOTS_BACKUP_H

#import <Foundation/Foundation.h>
#include <errno.h>
#include <string.h>
#include <sys/xattr.h>

// The guest root file systems hold everything a Linux program keeps (keys,
// tokens, sign-ins), so they stay out of iCloud and computer backups unless
// the setting below is on. The mark is set on the roots folder, which covers
// everything in it, and on each root, at launch and whenever a root is added.

// NSUserDefaults Boolean, default NO: "Include Linux Files in Device Backups".
static NSString *const RootsIncludeInBackupsKey = @"Include Linux Files in Device Backups";

static inline BOOL roots_include_in_backups(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:RootsIncludeInBackupsKey];
}

// The extended attribute in which Darwin keeps the mark: what
// NSURLIsExcludedFromBackupKey writes and what the backup reads.
#define ROOTS_BACKUP_XATTR "com.apple.metadata:com_apple_backup_excludeItem"

static inline BOOL roots_backup_xattr_present(NSURL *url) {
    return getxattr(url.fileSystemRepresentation, ROOTS_BACKUP_XATTR, NULL, 0, 0, 0) >= 0;
}

// Sets the resource value through a new URL object with no cached values: an
// NSURL caches resource values, and a cached value equal to the new one can
// turn the set into nothing while the file says otherwise.
static inline BOOL roots_set_backup_value(NSURL *url, NSNumber *excluded) {
    NSURL *fresh = [NSURL fileURLWithPath:url.path isDirectory:YES];
    [fresh removeAllCachedResourceValues];
    NSError *error = nil;
    if (![fresh setResourceValue:excluded forKey:NSURLIsExcludedFromBackupKey error:&error]) {
        NSLog(@"roots: cannot %@ the backup mark of %@: %@", excluded.boolValue ? @"set" : @"clear",
                url.lastPathComponent, error);
        return NO;
    }
    return YES;
}

// Excludes url from backups, checked afterwards and tried once more when the
// check fails. The check accepts the attribute on disk, or a fresh read of
// the resource value where the attribute is not how the system keeps it.
// Returns NO, after logging, when the mark could not be set.
static inline BOOL roots_mark_excluded(NSURL *url) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!roots_set_backup_value(url, @YES))
            continue;
        if (roots_backup_xattr_present(url))
            return YES;
        NSURL *fresh = [NSURL fileURLWithPath:url.path isDirectory:YES];
        NSNumber *value = nil;
        if ([fresh getResourceValue:&value forKey:NSURLIsExcludedFromBackupKey error:nil] && value.boolValue)
            return YES;
    }
    NSLog(@"roots: %@ could not be excluded from backups", url.lastPathComponent);
    return NO;
}

// Includes url in backups: clears the resource value and removes the
// attribute itself, then checks the attribute on disk and tries once more
// when it is still there. Returns NO, after logging, when the mark stays;
// the item then stays out of backups, the safe side.
static inline BOOL roots_mark_included(NSURL *url) {
    for (int attempt = 0; attempt < 2; attempt++) {
        roots_set_backup_value(url, @NO);
        if (removexattr(url.fileSystemRepresentation, ROOTS_BACKUP_XATTR, 0) != 0 && errno != ENOATTR)
            NSLog(@"roots: cannot remove the backup attribute of %@: %s", url.lastPathComponent, strerror(errno));
        if (!roots_backup_xattr_present(url))
            return YES;
    }
    NSLog(@"roots: %@ is still excluded from backups", url.lastPathComponent);
    return NO;
}

// Marks rootsDir and every item directly in it as excluded from backups, or
// clears the mark when include is YES. Returns NO when a mark could not be
// set or cleared (the rest are still applied).
static inline BOOL roots_apply_backup_mark(NSURL *rootsDir, BOOL include) {
    BOOL (*apply)(NSURL *) = include ? roots_mark_included : roots_mark_excluded;
    BOOL ok = apply(rootsDir);
    NSArray<NSURL *> *roots = [NSFileManager.defaultManager contentsOfDirectoryAtURL:rootsDir
            includingPropertiesForKeys:nil options:0 error:nil];
    for (NSURL *root in roots)
        ok = apply(root) && ok;
    return ok;
}

#endif
