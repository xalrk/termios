// Tests the backup mark of the guest root file systems (app/RootsBackup.h):
// by default the roots folder and each root are excluded from backups, and
// the setting "Include Linux Files in Device Backups" clears the mark.
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/xattr.h>
#import "RootsBackup.h"

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

// What the backup reads: the attribute on disk (resource values are cached
// in the process and can lag behind it).
static BOOL excluded(NSURL *url) {
    return getxattr(url.fileSystemRepresentation, ROOTS_BACKUP_XATTR, NULL, 0, 0, 0) >= 0;
}

int main(void) {
    @autoreleasepool {
        NSFileManager *manager = NSFileManager.defaultManager;
        NSURL *roots = [manager.temporaryDirectory URLByAppendingPathComponent:
                [@"roots-backup-" stringByAppendingString:NSUUID.UUID.UUIDString]];
        NSURL *first = [roots URLByAppendingPathComponent:@"default"];
        NSURL *second = [roots URLByAppendingPathComponent:@"imported"];
        CHECK([manager createDirectoryAtURL:[first URLByAppendingPathComponent:@"data"]
                withIntermediateDirectories:YES attributes:nil error:nil]);
        CHECK([manager createDirectoryAtURL:second withIntermediateDirectories:YES attributes:nil error:nil]);
        CHECK(!excluded(roots) && !excluded(first));

        // The default: the setting is off.
        [NSUserDefaults.standardUserDefaults removeObjectForKey:RootsIncludeInBackupsKey];
        CHECK(!roots_include_in_backups());
        CHECK(roots_apply_backup_mark(roots, roots_include_in_backups()));
        CHECK(excluded(roots) && excluded(first) && excluded(second));

        // A root added later is covered by the next application.
        NSURL *third = [roots URLByAppendingPathComponent:@"later"];
        CHECK([manager createDirectoryAtURL:third withIntermediateDirectories:YES attributes:nil error:nil]);
        CHECK(roots_apply_backup_mark(roots, NO));
        CHECK(excluded(third));

        // Turned on: every mark is cleared; off again: set again.
        CHECK(roots_apply_backup_mark(roots, YES));
        CHECK(!excluded(roots) && !excluded(first) && !excluded(second) && !excluded(third));
        CHECK(roots_apply_backup_mark(roots, NO));
        CHECK(excluded(roots) && excluded(first) && excluded(second) && excluded(third));

        // Clearing reads nothing from a cache: the attribute goes even when it
        // was written outside Foundation, after a URL had read the value.
        CHECK(roots_apply_backup_mark(roots, YES));
        NSURL *held = [NSURL fileURLWithPath:second.path isDirectory:YES];
        NSNumber *value = nil;
        // Only that the URL has read the value matters here, not which one
        // it got: the cache can still hold the mark cleared just above.
        CHECK([held getResourceValue:&value forKey:NSURLIsExcludedFromBackupKey error:nil]);
        CHECK(setxattr(second.fileSystemRepresentation, ROOTS_BACKUP_XATTR, "x", 1, 0, 0) == 0 && excluded(second));
        CHECK(roots_apply_backup_mark(roots, YES));
        CHECK(!excluded(roots) && !excluded(first) && !excluded(second) && !excluded(third));

        // Applying the same state twice keeps it.
        CHECK(roots_apply_backup_mark(roots, NO) && roots_apply_backup_mark(roots, NO));
        CHECK(excluded(roots) && excluded(first) && excluded(second) && excluded(third));
        CHECK(roots_apply_backup_mark(roots, YES) && roots_apply_backup_mark(roots, YES));
        CHECK(!excluded(roots) && !excluded(first) && !excluded(second) && !excluded(third));

        // A mark that cannot be set is reported.
        NSURL *missing = [roots URLByAppendingPathComponent:@"missing"];
        CHECK(!roots_apply_backup_mark(missing, NO));

        [manager removeItemAtURL:roots error:nil];
        printf("roots-backup-ok %u checks\n", checks);
    }
    return 0;
}
