//
//  RootsImport.h
//
//  The last step of a root import, and the name check before it. Header
//  only, so the unit tests can run them (tests/guest-commands/unit.m).
//

#ifndef ROOTS_IMPORT_H
#define ROOTS_IMPORT_H

#import <Foundation/Foundation.h>
#include <errno.h>
#include <sys/stat.h>

// Whether name is taken by one of roots. APFS does not tell names apart
// that differ only in Unicode normalization ("Café" composed or with a
// combining accent), so neither does this.
static inline BOOL roots_name_taken(NSArray<NSString *> *roots, NSString *name) {
    NSString *canonical = name.precomposedStringWithCanonicalMapping;
    for (NSString *root in roots) {
        if ([root.precomposedStringWithCanonicalMapping isEqualToString:canonical])
            return YES;
    }
    return NO;
}

// Moves the unpacked root at temporary to destination. Anything already at
// destination, a root among them, is left as it is and the import refused;
// after a failed move only what the move itself may have left there is
// removed. temporary is gone either way.
static inline BOOL roots_import_move(NSFileManager *manager, NSURL *temporary, NSURL *destination, NSError **error) {
    struct stat existing;
    if (lstat(destination.fileSystemRepresentation, &existing) == 0 || errno != ENOENT) {
        [manager removeItemAtURL:temporary error:nil];
        if (error != NULL)
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EEXIST userInfo:@{
                NSLocalizedDescriptionKey: @"A Linux system with this name is already there. Choose another name.",
            }];
        return NO;
    }
    NSError *failure = nil;
    if ([manager moveItemAtURL:temporary toURL:destination error:&failure])
        return YES;
    [manager removeItemAtURL:temporary error:nil];
    // Something that appeared at the destination since the check is not
    // the move's to remove.
    BOOL exists = [failure.domain isEqualToString:NSCocoaErrorDomain] && failure.code == NSFileWriteFileExistsError;
    if (!exists)
        [manager removeItemAtURL:destination error:nil];
    if (error != NULL)
        *error = failure;
    return NO;
}

#endif
