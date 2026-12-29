//
//  CurrentRoot.m
//  iSH
//
//  Created by Theodore Dubois on 11/4/21.
//

#import "CurrentRoot.h"
#include "kernel/calls.h"
#include "fs/path.h"

#ifdef ISH_LINUX
#import "LinuxInterop.h"
#endif
#import "DevMode.h"

#if !ISH_LINUX
#include "GuestRegularFile.h"
#include "GuestFileReplace.h"

// The overlay runs on the main thread at launch, so a FIFO, a link or a
// device that a guest program put at one of its paths must neither stop the
// launch nor redirect a write (GuestRegularFile.h). Its own records are made
// new when something else is in their place; a destination that is not a
// regular file is refused and counts as failed. Each file is written beside
// its place and renamed when it is complete (GuestFileReplace.h): with full
// storage the old one stays, and login-as still opens sessions.
static ssize_t read_file(const char *path, char *buf, size_t size) {
    return guest_regular_read(path, buf, size);
}

static ssize_t write_file(const char *path, const char *buf, size_t size, unsigned mode) {
    return guest_update_file_whole(path, buf, size, mode);
}
#else
#define read_file linux_read_file
// The mode of a file is not set there.
#define write_file(path, buf, size, mode) linux_write_file(path, buf, size)
#define write_record linux_write_record
#define create_directory(path, mode) linux_create_directory(path, mode)
#endif

#ifndef create_directory
#define create_directory(path, mode) generic_mkdirat(AT_PWD, path, mode)
#endif

// Upstream iSH kept /ish/version and /ish/apk-version in its own root images
// and rewrote /etc/apk/repositories from the app at every boot. Termios ships
// the stock Alpine minirootfs, which has no /ish directory and already lists
// the matching repositories, so only the overlay is applied.
void FsInitialize(void) {
#if TERMIOS_DEV_MODE
    // While developer mode keeps or restores edits it applies the overlay
    // itself (app/DevMode.m).
    if (dev_mode_boot())
        return;
#endif
    FsApplyOverlay();
}

// Files of the overlay that could not be written at the last attempt (see
// FsRecordOverlayResult). Empty when there are none: the guest file layer of the
// Linux build has no unlink.
#define OVERLAY_PENDING "/ish/overlay-pending"

#if ISH_LINUX
static void write_guest_text(const char *path, NSString *text) {
    write_record(path, text.UTF8String, [text lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
}
#endif

// The files OVERLAY_PENDING lists for version, or nil when it lists none for
// that version (an older version's list is replaced by a full application).
static NSSet<NSString *> *OverlayPendingFiles(int version) {
    size_t size = 64 * 1024;
    char *buf = malloc(size);
    if (buf == NULL)
        return nil;
    ssize_t n = read_file(OVERLAY_PENDING, buf, size - 1);
    NSString *text = n > 0 ? [[NSString alloc] initWithBytes:buf length:(NSUInteger) n encoding:NSUTF8StringEncoding] : nil;
    free(buf);
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    if (lines.count == 0 || ![lines[0] isEqualToString:[NSString stringWithFormat:@"version %d", version]])
        return nil;
    NSMutableSet<NSString *> *files = [NSMutableSet new];
    for (NSUInteger i = 1; i < lines.count; i++) {
        if (lines[i].length > 0)
            [files addObject:lines[i]];
    }
    return files;
}

void FsApplyOverlay(void) {
    // Locate RootfsPatch.bundle inside the app bundle
    NSURL *patchBundleURL = [NSBundle.mainBundle URLForResource:@"RootfsPatch" withExtension:@"bundle"];
    if (patchBundleURL == nil) {
        NSLog(@"[RootfsPatch] bundle not found in app, skipping overlay");
        return;
    }
    NSBundle *patchBundle = [NSBundle bundleWithURL:patchBundleURL];
    if (patchBundle == nil) {
        NSLog(@"[RootfsPatch] failed to load bundle at %@", patchBundleURL);
        return;
    }

    // Read manifest
    NSURL *manifestURL = [patchBundle URLForResource:@"manifest" withExtension:@"plist"];
    if (manifestURL == nil) {
        NSLog(@"[RootfsPatch] manifest.plist not found in bundle");
        return;
    }
    NSDictionary *manifest = [NSDictionary dictionaryWithContentsOfURL:manifestURL];
    if (manifest == nil) {
        NSLog(@"[RootfsPatch] failed to parse manifest.plist");
        return;
    }

    int patchVersion = [manifest[@"version"] intValue];
    if (patchVersion <= 0)
        return;

    // Check installed overlay version in guest fs
    char buf[100];
    int installedVersion = 0;
    ssize_t n = read_file("/ish/overlay-version", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        installedVersion = atoi(buf);
    }
    if (installedVersion >= patchVersion) {
        NSLog(@"[RootfsPatch] v%d already installed (bundle v%d), skipping", installedVersion, patchVersion);
        return;
    }

    // Apply each file from the manifest
    NSArray *files = manifest[@"files"];
    if (files == nil)
        return;

    // The version is recorded only when every file was written. After a
    // partial failure OVERLAY_PENDING names the version and the files that
    // failed, and the next launch writes only those again: one attempt per
    // launch, and a file written before (and perhaps edited since) is left
    // as the version rule would leave it.
    NSSet<NSString *> *retry = OverlayPendingFiles(patchVersion);
    if (retry != nil)
        NSLog(@"[RootfsPatch] retrying the %lu files that failed for v%d (installed v%d)",
              (unsigned long) retry.count, patchVersion, installedVersion);
    else
        NSLog(@"[RootfsPatch] applying v%d (installed v%d)", patchVersion, installedVersion);

    int applied = 0, failed = 0;
    NSMutableArray<NSString *> *failedFiles = [NSMutableArray new];
    for (NSDictionary *entry in files) {
        NSString *src = entry[@"src"];
        NSString *dst = entry[@"dst"];
        if (src == nil || dst == nil)
            continue;
        if (retry != nil && ![retry containsObject:dst])
            continue;

        // Create every missing parent directory in the guest fs, outermost
        // first: /usr/local/share/termios/setup/profiles needs four levels on
        // a fresh system.
        NSString *parentDir = @"/";
        for (NSString *component in [dst stringByDeletingLastPathComponent].pathComponents) {
            if ([component isEqualToString:@"/"])
                continue;
            parentDir = [parentDir stringByAppendingPathComponent:component];
            create_directory(parentDir.UTF8String, 0755);
        }

        // Read file from patch bundle
        NSURL *srcURL = [patchBundle.bundleURL URLByAppendingPathComponent:src];
        NSData *data = [NSData dataWithContentsOfURL:srcURL];
        if (data == nil) {
            NSLog(@"[RootfsPatch] SKIP %@ (not found in bundle)", src);
            failed++;
            [failedFiles addObject:dst];
            continue;
        }

        // Optional permissions, e.g. 493 (0755) for scripts.
        unsigned mode = [entry[@"mode"] isKindOfClass:NSNumber.class] ? [entry[@"mode"] unsignedIntValue] & 07777 : 0644;
        ssize_t written = write_file(dst.UTF8String, data.bytes, data.length, mode);
        if (written < 0) {
            NSLog(@"[RootfsPatch] FAIL %@ -> %@ (error %zd)", src, dst, written);
            failed++;
            [failedFiles addObject:dst];
        } else {
            NSLog(@"[RootfsPatch] OK %@ -> %@ (%lu bytes)", src, dst, (unsigned long)data.length);
            applied++;
        }
    }

    FsRecordOverlayResult(patchVersion, failedFiles);
    if (failed > 0)
        NSLog(@"[RootfsPatch] done: %d applied, %d failed, still at v%d; the failed files are tried again at the next launch",
              applied, failed, installedVersion);
    else
        NSLog(@"[RootfsPatch] done: %d applied, %d failed, now at v%d", applied, failed, patchVersion);
}

void FsRecordOverlayResult(int version, NSArray<NSString *> *failedFiles) {
    create_directory("/ish", 0755);
    NSMutableString *pending = nil;
    if (failedFiles.count > 0) {
        pending = [NSMutableString stringWithFormat:@"version %d\n", version];
        for (NSString *dst in failedFiles)
            [pending appendFormat:@"%@\n", dst];
    }
#if !ISH_LINUX
    int err = guest_overlay_record(version, pending.UTF8String);
    if (err < 0)
        NSLog(@"[RootfsPatch] the result for v%d could not be recorded (error %d)", version, err);
#else
    if (pending != nil) {
        write_guest_text(OVERLAY_PENDING, pending);
        return;
    }
    write_guest_text("/ish/overlay-version", [NSString stringWithFormat:@"%d\n", version]);
    // Empty the list, also one left by an earlier version, and put a file
    // in place of anything else found there.
    char probe[2];
    ssize_t left = read_file(OVERLAY_PENDING, probe, sizeof(probe));
    if (left != 0 && left != _ENOENT)
        write_guest_text(OVERLAY_PENDING, @"");
#endif
}

