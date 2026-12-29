//
//  CurrentRoot.h
//  iSH
//
//  Created by Theodore Dubois on 11/4/21.
//

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// Prepares the root filesystem at boot: applies the overlay below.
void FsInitialize(void);

/// Apply rootfs patches from RootfsPatch.bundle on boot.
/// The bundle contains a manifest.plist with a version number and file list.
/// Files are written to guest fs when the bundle version exceeds /ish/overlay-version.
void FsApplyOverlay(void);

/// Records how applying overlay version `version` went, for FsApplyOverlay and
/// developer mode alike: with no failed file the version goes to
/// /ish/overlay-version and /ish/overlay-pending is emptied; otherwise the
/// installed version stays as it was and /ish/overlay-pending lists the failed
/// files (guest paths), so the next launch tries again.
void FsRecordOverlayResult(int version, NSArray<NSString *> *failedFiles);

NS_ASSUME_NONNULL_END
