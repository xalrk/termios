#ifndef ROOTS_BACKUP_H
#define ROOTS_BACKUP_H

#import <Foundation/Foundation.h>

// The guest root file systems hold everything a Linux program keeps (keys,
// tokens, sign-ins), so they stay out of iCloud and computer backups unless
// the setting below is on. The mark is set on the roots folder, which covers
// everything in it, and on each root, at launch and whenever a root is added.

// NSUserDefaults Boolean, default NO: "Include Linux Files in Device Backups".
static NSString *const RootsIncludeInBackupsKey = @"Include Linux Files in Device Backups";

static inline BOOL roots_include_in_backups(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:RootsIncludeInBackupsKey];
}

// Marks rootsDir and every item directly in it as excluded from backups, or
// clears the mark when include is YES. Returns NO when a mark could not be
// set (the rest are still set).
static inline BOOL roots_set_backup_mark(NSURL *url, NSNumber *excluded) {
    // A new URL object each time: an NSURL caches resource values, and a
    // cached value would hide what is on disk.
    NSURL *fresh = [NSURL fileURLWithPath:url.path isDirectory:YES];
    NSError *error = nil;
    if (![fresh setResourceValue:excluded forKey:NSURLIsExcludedFromBackupKey error:&error]) {
        NSLog(@"roots: cannot set the backup mark of %@: %@", url.lastPathComponent, error);
        return NO;
    }
    return YES;
}

static inline BOOL roots_apply_backup_mark(NSURL *rootsDir, BOOL include) {
    NSNumber *excluded = include ? @NO : @YES;
    BOOL ok = roots_set_backup_mark(rootsDir, excluded);
    NSArray<NSURL *> *roots = [NSFileManager.defaultManager contentsOfDirectoryAtURL:rootsDir
            includingPropertiesForKeys:nil options:0 error:nil];
    for (NSURL *root in roots)
        ok = roots_set_backup_mark(root, excluded) && ok;
    return ok;
}

#endif
