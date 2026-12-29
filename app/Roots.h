//
//  Roots.h
//  iSH
//
//  Created by Theodore Dubois on 6/7/20.
//

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@protocol ProgressReporter

- (void)updateProgress:(double)progressFraction message:(NSString *)progressMessage;
- (BOOL)shouldCancel;

@end

@interface Roots : NSObject

+ (instancetype)instance;

@property (readonly) NSOrderedSet<NSString *> *roots;
@property NSString *defaultRoot;
- (NSURL *)rootUrl:(NSString *)name;
- (BOOL)importRootFromArchive:(NSURL *)archive name:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress;
- (BOOL)exportRootNamed:(NSString *)name toArchive:(NSURL *)archive error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress;
- (BOOL)destroyRootNamed:(NSString *)name error:(NSError **)error;
- (BOOL)renameRoot:(NSString *)name toName:(NSString *)newName error:(NSError **)error;
// Applies "Include Linux Files in Device Backups" (RootsBackup.h) to the
// roots folder and every root in it.
- (void)applyBackupSetting;

// What failed when the file systems were prepared at launch (the folder of
// file systems could not be read, or the Linux system that comes with the app
// could not be unpacked), or nil. Linux then cannot boot, and the app shows
// this with Try Again (RootSetupViewController) instead of a terminal.
@property (readonly, atomic, nullable, copy) NSString *startupFailure;
// Try Again: prepares the file systems once more, after removing what a
// failed attempt left. YES once there is a default file system; Linux boots
// at the next launch of the app. Takes a while: call it off the main thread.
- (BOOL)retryDefaultRoot:(NSError **)error;

@end

NS_ASSUME_NONNULL_END
