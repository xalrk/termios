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
static ssize_t read_file(const char *path, char *buf, size_t size) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = fd->ops->read(fd, buf, size);
    fd_close(fd);
    if (n == size)
        return _ENAMETOOLONG;
    return n;
}

static ssize_t write_file(const char *path, const char *buf, size_t size) {
    struct fd *fd = generic_open(path, O_WRONLY_|O_CREAT_|O_TRUNC_, 0644);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = fd->ops->write(fd, buf, size);
    fd_close(fd);
    return n;
}
#else
#define read_file linux_read_file
#define write_file linux_write_file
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
    ssize_t n = read_file("/ish/overlay-version", buf, sizeof(buf));
    if (n > 0) {
        buf[n] = '\0';
        installedVersion = atoi(buf);
    }
    if (installedVersion >= patchVersion) {
        NSLog(@"[RootfsPatch] v%d already installed (bundle v%d), skipping", installedVersion, patchVersion);
        return;
    }

    NSLog(@"[RootfsPatch] applying v%d (installed v%d)", patchVersion, installedVersion);

    // Apply each file from the manifest
    NSArray *files = manifest[@"files"];
    if (files == nil)
        return;

    int applied = 0, failed = 0;
    for (NSDictionary *entry in files) {
        NSString *src = entry[@"src"];
        NSString *dst = entry[@"dst"];
        if (src == nil || dst == nil)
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
            continue;
        }

        ssize_t written = write_file(dst.UTF8String, data.bytes, data.length);
        if (written < 0) {
            NSLog(@"[RootfsPatch] FAIL %@ -> %@ (error %zd)", src, dst, written);
            failed++;
        } else {
            NSLog(@"[RootfsPatch] OK %@ -> %@ (%lu bytes)", src, dst, (unsigned long)data.length);
            applied++;
#if !ISH_LINUX
            // Optional permissions, e.g. 493 (0755) for scripts.
            if ([entry[@"mode"] isKindOfClass:NSNumber.class])
                generic_setattrat(AT_PWD, dst.UTF8String, make_attr(mode, (mode_t_) ([entry[@"mode"] unsignedIntValue] & 07777)), true);
#endif
        }
    }

    // Record installed version
    create_directory("/ish", 0755);
    NSString *versionStr = [NSString stringWithFormat:@"%d\n", patchVersion];
    write_file("/ish/overlay-version", versionStr.UTF8String,
               [versionStr lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);

    NSLog(@"[RootfsPatch] done: %d applied, %d failed, now at v%d", applied, failed, patchVersion);
}

