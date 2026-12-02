//
//  iOSFS.h
//  iSH
//
//  Created by Noah Peeters on 26.10.19.
//

#import <Foundation/Foundation.h>

extern const struct fs_ops iosfs;
extern const struct fs_ops iosfs_unsafe;

void iosfs_init(void);
void iosfs_clear_all_bookmarks(void); // for recovery

// External mounts: folders or files picked in the Files app, kept as
// security-scoped bookmarks and bind-mounted into the guest. Main thread only.
//
// Each description has the keys name, displayName, path (host path),
// mountPoint (guest path), kind ("folder" or "file") and the NSNumbers
// readOnly, mounted and renewed (the bookmark was stale and was replaced in
// this launch), plus error (NSString) when the mount is not available.
//
// The first description is always the shared folder: the app's Documents
// directory, shown in the Files app as On My iPhone > Termios and mounted at
// SHARED_MOUNT_POINT at every launch. Its description also has builtin
// (@YES); it cannot be removed, and only its read-only flag can change.
#define SHARED_MOUNT_NAME @"Termios"
#define SHARED_MOUNT_POINT @"/mnt/Termios"
NSArray<NSDictionary<NSString *, id> *> *iosfs_external_folder_mounts(void);
BOOL iosfs_add_external_folder_mount_url(NSURL *url, NSError **error);
// mountPoint nil mounts at /mnt/NAME, with NAME made unique. A given mount
// point must be a normalized absolute guest path that does not exist or is an
// empty directory, outside every other mount, and allowed by
// MountPointPolicy.h; pointConfirmed says the user confirmed a mount point
// that needs it. Returns the new description.
NSDictionary<NSString *, id> *iosfs_add_external_mount(NSURL *url, NSString *mountPoint, BOOL readOnly,
        BOOL pointConfirmed, NSError **error);
// Why nothing can be mounted at that guest path, or nil when it can.
NSString *iosfs_external_mount_point_problem(NSString *mountPoint);
// Returns NO when no mount has that name.
BOOL iosfs_remove_external_folder_mount(NSString *name);
// Changes whether a mount is read-only, at once when it is mounted. Returns
// NO when there is no such mount or it cannot be changed.
BOOL iosfs_set_external_mount_read_only(NSString *name, BOOL readOnly, NSError **error);
// Resolves every bookmark again, renews stale ones and binds mounts that are
// not bound or whose folder moved. Returns the descriptions afterwards.
NSArray<NSDictionary<NSString *, id> *> *iosfs_refresh_external_mounts(void);
