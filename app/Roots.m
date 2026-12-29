//
//  Roots.m
//  iSH
//
//  Created by Theodore Dubois on 6/7/20.
//

#import <FileProvider/FileProvider.h>
#import "Roots.h"
#import "RootsImport.h"
#import "AppGroup.h"
#import "NSObject+SaneKVO.h"
#import "RootsBackup.h"
#import "LinuxUserSetup.h"
#include "tools/fakefs.h"

static NSURL *RootsDir(void) {
    static NSURL *rootsDir;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        rootsDir = [ContainerURL() URLByAppendingPathComponent:@"roots"];
        NSFileManager *manager = [NSFileManager defaultManager];
        [manager createDirectoryAtURL:rootsDir
          withIntermediateDirectories:YES
                           attributes:@{}
                                error:nil];
    });
    return rootsDir;
}

static NSString *kDefaultRoot = @"Default Root";
// The name of the file system unpacked from the app's root.tar.gz.
static NSString *const kBundledRoot = @"default";

@interface Roots ()
@property NSMutableOrderedSet<NSString *> *roots;
@property BOOL updatingDomains;
@property BOOL domainsNeedUpdate;
@property (atomic, nullable, copy) NSString *startupFailure;
@end

// Both parts of a file system: its metadata database and its data folder.
static BOOL root_complete(NSURL *root) {
    BOOL directory = NO;
    NSFileManager *manager = NSFileManager.defaultManager;
    return [manager fileExistsAtPath:[root URLByAppendingPathComponent:@"meta.db"].path] &&
            [manager fileExistsAtPath:[root URLByAppendingPathComponent:@"data"].path isDirectory:&directory] &&
            directory;
}

static void on_main_thread(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

@implementation Roots

- (instancetype)init {
    if (self = [super init]) {
        self.roots = [NSMutableOrderedSet orderedSet];
        self.startupFailure = [self prepareRoots];
        if (self.startupFailure != nil)
            NSLog(@"roots: %@", self.startupFailure);
        [self observe:@[@"roots"] options:0 owner:self usingBlock:^(typeof(self) self) {
            if (self.defaultRoot == nil && self.roots.count)
                self.defaultRoot = self.roots[0];
            [self syncFileProviderDomains];
        }];
        [self syncFileProviderDomains];

        [self chooseDefaultRoot];
        [self applyBackupSetting];
    }
    return self;
}

- (void)chooseDefaultRoot {
    if ((!self.defaultRoot || ![self.roots containsObject:self.defaultRoot]) && self.roots.count)
        self.defaultRoot = self.roots.firstObject;
}

// Lists the file systems and, when there is none, unpacks the one that comes
// with the app. Returns what failed, for the start-up screen, or nil. The
// failures are never assertions: a release build drops those and would go on
// without a file system to boot.
- (NSString *)prepareRoots {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSError *error = nil;
    NSArray<NSString *> *names = [manager contentsOfDirectoryAtPath:RootsDir().path error:&error];
    if (names == nil)
        return [NSString stringWithFormat:@"The folder of Linux file systems could not be read: %@",
                error.localizedDescription ?: @"unknown error"];
    // An unpacking that stopped half way can leave a "default" folder
    // without its database or data. When it is the only file system it is
    // removed and unpacked again; other file systems are never touched.
    if (names.count == 1 && [names[0] isEqualToString:kBundledRoot] && !root_complete([self rootUrl:kBundledRoot])) {
        NSLog(@"roots: removing the incomplete file system %@", kBundledRoot);
        if (![manager removeItemAtURL:[self rootUrl:kBundledRoot] error:&error])
            return [NSString stringWithFormat:@"An incomplete Linux file system could not be removed: %@",
                    error.localizedDescription ?: @"unknown error"];
        names = @[];
    }
    on_main_thread(^{
        self.roots = [NSMutableOrderedSet orderedSetWithArray:names];
    });
    if (names.count > 0)
        return nil;
    NSURL *archive = [NSBundle.mainBundle URLForResource:@"root" withExtension:@"tar.gz"];
    if (archive == nil)
        return @"This copy of Termios holds no Linux system to unpack (root.tar.gz is missing). Install Termios again.";
    error = nil;
    if (![self importRootFromArchive:archive name:kBundledRoot error:&error progressReporter:nil])
        return [NSString stringWithFormat:@"The Linux system that comes with Termios could not be unpacked: %@",
                error.localizedDescription ?: @"unknown error"];
    // A new system: the setup screen comes up before its first session.
    on_main_thread(^{
        linux_setup_mark_new(kBundledRoot);
    });
    return nil;
}

- (BOOL)retryDefaultRoot:(NSError **)error {
    NSString *failure = [self prepareRoots];
    on_main_thread(^{
        self.startupFailure = failure;
        [self chooseDefaultRoot];
    });
    if (failure == nil)
        return YES;
    NSLog(@"roots: %@", failure);
    if (error != NULL)
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: failure}];
    return NO;
}

- (void)applyBackupSetting {
    if (!roots_apply_backup_mark(RootsDir(), roots_include_in_backups()))
        NSLog(@"roots: the backup setting could not be applied to every file system");
}

- (NSString *)defaultRoot {
    return [NSUserDefaults.standardUserDefaults stringForKey:kDefaultRoot];
}
- (void)setDefaultRoot:(NSString *)defaultRoot {
    [NSUserDefaults.standardUserDefaults setObject:defaultRoot forKey:kDefaultRoot];
}

- (NSURL *)rootUrl:(NSString *)name {
    // Without a file system (see startupFailure) there is no default root:
    // a folder that does not exist, so that mounting it fails.
    if (name.length == 0)
        return [RootsDir() URLByAppendingPathComponent:@".no-root" isDirectory:YES];
    return [RootsDir() URLByAppendingPathComponent:name];
}

- (void)syncFileProviderDomains {
    if (self.updatingDomains) {
        self.domainsNeedUpdate = YES;
        return;
    }
    self.updatingDomains = YES;
    self.domainsNeedUpdate = NO;

    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
        void (^onError)(NSError *error) = ^(NSError *error) {
            if (error != nil)
                NSLog(@"error adjusting domains: %@", error);
        };
        onError(error);
        NSMutableOrderedSet<NSString *> *missingRoots = [self.roots mutableCopy];
        for (NSFileProviderDomain *domain in domains) {
            if ([missingRoots containsObject:domain.identifier]) {
                [missingRoots removeObject:domain.identifier];
            } else {
                [NSFileManager.defaultManager removeItemAtURL:
                 [NSFileProviderManager.defaultManager.documentStorageURL
                  URLByAppendingPathComponent:domain.pathRelativeToDocumentStorage]
                                                        error:nil];
                [NSFileProviderManager removeDomain:domain completionHandler:onError];
            }
        }
        for (NSString *rootId in missingRoots) {
            [NSFileProviderManager addDomain:[[NSFileProviderDomain alloc] initWithIdentifier:rootId
                                                                                  displayName:rootId
                                                                pathRelativeToDocumentStorage:rootId]
                           completionHandler:onError];
        }
        if (self.domainsNeedUpdate)
            [self syncFileProviderDomains];
        self.updatingDomains = NO;
    }];
}

- (BOOL)accessInstanceVariablesDirectly {
    return YES;
}

void root_progress_callback(void *cookie, double progress, const char *message, bool *should_cancel) {
    id <ProgressReporter> reporter = (__bridge id<ProgressReporter>) cookie;
    [reporter updateProgress:progress message:[NSString stringWithUTF8String:message]];
    if ([reporter shouldCancel])
        *should_cancel = true;
}

- (BOOL)importRootFromArchive:(NSURL *)archive name:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert(![self.roots containsObject:name], @"root already exists: %@", name);
    struct fakefsify_error fs_err;
    NSURL *destination = [self rootUrl:name];
    NSURL *tempDestination = [NSFileManager.defaultManager.temporaryDirectory
                              URLByAppendingPathComponent:[NSProcessInfo.processInfo globallyUniqueString]];
    if (tempDestination == nil)
        return NO;
    if (!fakefs_import(archive.fileSystemRepresentation,
                       tempDestination.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey:
                                                [NSString stringWithFormat:@"%s, line %d", fs_err.message, fs_err.line]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        [NSFileManager.defaultManager removeItemAtURL:tempDestination error:nil];
        return NO;
    }
    // Never over a root that is there: the name check before the import
    // compares names, and a release build has no assertion.
    if (!roots_import_move(NSFileManager.defaultManager, tempDestination, destination, error))
        return NO;
    [self applyBackupSetting];

    void (^addRoot)(void) = ^{
        [[self mutableOrderedSetValueForKey:@"roots"] addObject:name];
    };
    if (!NSThread.isMainThread)
        dispatch_sync(dispatch_get_main_queue(), addRoot);
    else
        addRoot();
    return YES;
}

- (BOOL)exportRootNamed:(NSString *)name toArchive:(NSURL *)archive error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert([self.roots containsObject:name], @"trying to export a root that doesn't exist: %@", name);
    struct fakefsify_error fs_err;
    if (!fakefs_export([self rootUrl:name].fileSystemRepresentation,
                       archive.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        // TODO: dedup with above method
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:fs_err.message]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        return NO;
    }
    return YES;
}

- (BOOL)destroyRootNamed:(NSString *)name error:(NSError **)error {
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot delete the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    if (![NSFileManager.defaultManager removeItemAtURL:[self rootUrl:name] error:error])
        return NO;
    linux_setup_forget(name);
    [[self mutableOrderedSetValueForKey:@"roots"] removeObject:name];
    return YES;
}

- (BOOL)renameRoot:(NSString *)name toName:(NSString *)newName error:(NSError **)error {
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot rename the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    if ([newName isEqualToString:name])
        return YES;
    NSString *problem = roots_rename_problem(self.roots.array, name, newName);
    if (problem != nil) {
        *error = [NSError errorWithDomain:@"ios-linuxkit" code:0 userInfo:@{NSLocalizedDescriptionKey: problem}];
        return NO;
    }
    // A move onto something already there fails; the file system does not
    // tell a name from its other normalization, so a rename to one is made
    // through a temporary name.
    NSURL *source = [self rootUrl:name], *destination = [self rootUrl:newName];
    if ([newName.precomposedStringWithCanonicalMapping isEqualToString:name.precomposedStringWithCanonicalMapping]) {
        NSURL *step = [self rootUrl:[@".rename-" stringByAppendingString:NSProcessInfo.processInfo.globallyUniqueString]];
        if (![NSFileManager.defaultManager moveItemAtURL:source toURL:step error:error])
            return NO;
        source = step;
        if (![NSFileManager.defaultManager moveItemAtURL:source toURL:destination error:error]) {
            [NSFileManager.defaultManager moveItemAtURL:source toURL:[self rootUrl:name] error:nil];
            return NO;
        }
    } else if (![NSFileManager.defaultManager moveItemAtURL:source toURL:destination error:error]) {
        return NO;
    }
    NSUInteger index = [self.roots indexOfObject:name];
    [[self mutableOrderedSetValueForKey:@"roots"] replaceObjectAtIndex:index withObject:newName];
    linux_setup_rename(name, newName);
    return YES;
}

+ (instancetype)instance {
    static Roots *instance;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        instance = [Roots new];
    });
    return instance;
}

@end
