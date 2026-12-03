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
static inline BOOL roots_apply_backup_mark(NSURL *rootsDir, BOOL include) {
    NSNumber *excluded = include ? @NO : @YES;
    BOOL ok = [rootsDir setResourceValue:excluded forKey:NSURLIsExcludedFromBackupKey error:nil];
    NSArray<NSURL *> *roots = [NSFileManager.defaultManager contentsOfDirectoryAtURL:rootsDir
            includingPropertiesForKeys:nil options:0 error:nil];
    for (NSURL *root in roots)
        ok = [root setResourceValue:excluded forKey:NSURLIsExcludedFromBackupKey error:nil] && ok;
    return ok;
}

#endif
