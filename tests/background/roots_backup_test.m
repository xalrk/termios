// Tests the backup mark of the guest root file systems (app/RootsBackup.h):
// by default the roots folder and each root are excluded from backups, and
// the setting "Include Linux Files in Device Backups" clears the mark.
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/xattr.h>
#import "RootsBackup.h"

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static BOOL excluded(NSURL *url) {
    NSNumber *value = nil;
    // A fresh URL each time: resource values are cached per URL object.
    NSURL *fresh = [NSURL fileURLWithPath:url.path];
    CHECK([fresh getResourceValue:&value forKey:NSURLIsExcludedFromBackupKey error:nil]);
    char names[1024] = {0};
    ssize_t n = listxattr(url.fileSystemRepresentation, names, sizeof(names), 0);
    printf("  %s excluded=%d xattrs:", url.lastPathComponent.UTF8String, value.boolValue);
    for (ssize_t i = 0; i < n; i += (ssize_t) strlen(names + i) + 1)
        printf(" %s", names + i);
    printf("\n");
    return value.boolValue;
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

        [manager removeItemAtURL:roots error:nil];
        printf("roots-backup-ok %u checks\n", checks);
    }
    return 0;
}
