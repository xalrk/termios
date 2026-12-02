//
//  AboutViewController.m
//  iSH
//
//  Created by Theodore Dubois on 9/23/18.
//

#include <unistd.h>
#import "AboutViewController.h"
#import "AppDelegate.h"
#import "AppGroup.h"
#import "Roots.h"
#import "UserPreferences.h"
#import "iOSFS.h"
#import "MountsViewController.h"
#import "TerminalKeyBar.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestPolicyViewController.h"
#endif
#import "UIApplication+OpenURL.h"
#import "NSObject+SaneKVO.h"

@interface AboutViewController () <UIDocumentPickerDelegate>
@property (weak, nonatomic) IBOutlet UITableViewCell *capsLockMappingCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *themeCell;
@property (weak, nonatomic) IBOutlet UISwitch *disableDimmingSwitch;
@property (weak, nonatomic) IBOutlet UISwitch *sharedPhotosJPEGSwitch;
@property (weak, nonatomic) IBOutlet UISwitch *sharedPhotosLocationSwitch;
@property (weak, nonatomic) IBOutlet UITextField *launchCommandField;
@property (weak, nonatomic) IBOutlet UITextField *bootCommandField;

@property (weak, nonatomic) IBOutlet UITableViewCell *sendFeedback;
@property (weak, nonatomic) IBOutlet UITableViewCell *builtOnLinuxKitCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *builtOnISHCell;

@property (weak, nonatomic) IBOutlet UITableViewCell *mountsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *keyBarCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *permissionsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *exportContainerCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *resetMountsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *resetRootfsCell;

@property (weak, nonatomic) IBOutlet UILabel *versionLabel;
// The temporary folder that holds the copy Export container hands over.
@property (nonatomic) NSURL *exportFolder;

@end

@implementation AboutViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    [self _updateUI];
    if (self.recoveryMode) {
        self.includeDebugPanel = YES;
        self.navigationItem.title = @"Recovery Mode";
        self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Exit"
                                                                                  style:UIBarButtonItemStyleDone
                                                                                 target:self
                                                                                 action:@selector(exitRecovery:)];
        self.navigationItem.leftBarButtonItem = nil;
    }
    _versionLabel.text = [NSString stringWithFormat:@"Termios %@ (Build %@)",
                          [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                          [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"]];

    [UserPreferences.shared observe:@[@"capsLockMapping", @"fontSize", @"launchCommand", @"bootCommand"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateUI];
        });
    }];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self _updateUI];
}

- (IBAction)dismiss:(id)sender {
    [self dismissViewControllerAnimated:self completion:nil];
}

- (void)exitRecovery:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:NO forKey:@"recovery"];
    exit(0);
}

- (void)_updateUI {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    self.disableDimmingSwitch.on = UserPreferences.shared.shouldDisableDimming;
    self.sharedPhotosJPEGSwitch.on = UserPreferences.shared.convertSharedPhotosToJPEG;
    self.sharedPhotosLocationSwitch.on = UserPreferences.shared.removeLocationFromSharedPhotos;
    self.launchCommandField.text = [UserPreferences.shared.launchCommand componentsJoinedByString:@" "];
    self.bootCommandField.text = [UserPreferences.shared.bootCommand componentsJoinedByString:@" "];

    [self.tableView reloadData];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView cellForRowAtIndexPath:indexPath];
    if (cell == self.sendFeedback) {
        [UIApplication openURL:@"https://github.com/xalrk/termios/issues"];
    } else if (cell == self.builtOnLinuxKitCell) {
        [UIApplication openURL:@"https://github.com/rcarmo/ios-linuxkit"];
    } else if (cell == self.builtOnISHCell) {
        [UIApplication openURL:@"https://github.com/ish-app/ish"];
    } else if (cell == self.mountsCell) {
        [self.navigationController pushViewController:[MountsViewController new] animated:YES];
    } else if (cell == self.keyBarCell) {
        [self.navigationController pushViewController:[TerminalSettingsViewController new] animated:YES];
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    } else if (cell == self.permissionsCell) {
        [self.navigationController pushViewController:[GuestPolicyViewController new] animated:YES];
#endif
    } else if (cell == self.exportContainerCell) {
        [self exportContainer];
    } else if (cell == self.resetMountsCell) {
        [self confirmResetMounts];
    } else if (cell == self.resetRootfsCell) {
        [self confirmResetRootfs];
    }
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    NSInteger sections = [super numberOfSectionsInTableView:tableView];
    if (!self.includeDebugPanel)
        sections--;
    return sections;
}

- (IBAction)disableDimmingChanged:(id)sender {
    UserPreferences.shared.shouldDisableDimming = self.disableDimmingSwitch.on;
}

- (IBAction)sharedPhotosJPEGChanged:(id)sender {
    UserPreferences.shared.convertSharedPhotosToJPEG = self.sharedPhotosJPEGSwitch.on;
}

- (IBAction)sharedPhotosLocationChanged:(id)sender {
    UserPreferences.shared.removeLocationFromSharedPhotos = self.sharedPhotosLocationSwitch.on;
}

- (IBAction)textBoxSubmit:(id)sender {
    [sender resignFirstResponder];
}

- (IBAction)launchCommandChanged:(id)sender {
    UserPreferences.shared.launchCommand = [self.launchCommandField.text componentsSeparatedByString:@" "];
}

- (IBAction)bootCommandChanged:(id)sender {
    UserPreferences.shared.bootCommand = [self.bootCommandField.text componentsSeparatedByString:@" "];
}

- (void)showAlertWithTitle:(NSString *)title message:(NSString *)message {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                                                                   message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

// Export container hands a copy of every root filesystem to a place the user
// picks in the Files app (a computer through file sharing, a drive, a cloud
// folder). The copy holds every root's files, its keys and stored tokens
// included, so it is made in the app's temporary folder, which neither the
// Files app nor the guest can see, never in Documents (the shared folder,
// mounted at /mnt/Termios), and deleted once the picker closes. The copy can
// be large, so it runs off the main thread.
- (void)exportContainer {
    UIAlertController *progress = [UIAlertController alertControllerWithTitle:@"Exporting Filesystems"
                                                                      message:@"Copying the filesystems…"
                                                               preferredStyle:UIAlertControllerStyleAlert];
    [self removeExportFolder];
    NSURL *folder = [NSFileManager.defaultManager.temporaryDirectory URLByAppendingPathComponent:
            [@"export-" stringByAppendingString:NSUUID.UUID.UUIDString] isDirectory:YES];
    self.exportFolder = folder;
    [self presentViewController:progress animated:YES completion:^{
        NSURL *container = ContainerURL();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSFileManager *manager = NSFileManager.defaultManager;
            NSURL *copy = [folder URLByAppendingPathComponent:@"Termios filesystems" isDirectory:YES];
            NSError *error = nil;
            BOOL copied = [manager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:&error] &&
                    [manager copyItemAtURL:[container URLByAppendingPathComponent:@"roots"] toURL:copy error:&error];
            // Host links in a root are the mount points of folders mounted
            // from the Files app and of the shared folder; they lead out of
            // the copy, so they are left out of it.
            if (copied) {
                NSDirectoryEnumerator<NSURL *> *items = [manager enumeratorAtURL:copy
                        includingPropertiesForKeys:@[NSURLIsSymbolicLinkKey] options:0 errorHandler:nil];
                for (NSURL *item in items) {
                    NSNumber *link = nil;
                    [item getResourceValue:&link forKey:NSURLIsSymbolicLinkKey error:nil];
                    if (link.boolValue)
                        unlink(item.fileSystemRepresentation);
                }
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                [progress dismissViewControllerAnimated:YES completion:^{
                    if (!copied) {
                        [self removeExportFolder];
                        [self showAlertWithTitle:@"Export Failed" message:error.localizedDescription ?: @"The copy failed."];
                        return;
                    }
                    UIDocumentPickerViewController *picker =
                            [[UIDocumentPickerViewController alloc] initForExportingURLs:@[copy] asCopy:YES];
                    picker.delegate = self;
                    picker.shouldShowFileExtensions = YES;
                    [self presentViewController:picker animated:YES completion:nil];
                }];
            });
        });
    }];
}

// Also the copies of an export the app was ended in.
- (void)removeExportFolder {
    NSFileManager *manager = NSFileManager.defaultManager;
    for (NSURL *item in [manager contentsOfDirectoryAtURL:manager.temporaryDirectory includingPropertiesForKeys:nil
            options:0 error:nil]) {
        if ([item.lastPathComponent hasPrefix:@"export-"])
            [manager removeItemAtURL:item error:nil];
    }
    self.exportFolder = nil;
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    [self removeExportFolder];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    [self removeExportFolder];
}

- (void)confirmResetMounts {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Reset Mounts"
                                                                   message:@"This removes every folder mounted from the Files app, and forgets the mount -t ios mounts. The files in those folders are not changed."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Remove All"
                                              style:UIAlertActionStyleDestructive
                                            handler:^(UIAlertAction *action) {
#if !ISH_LINUX
        iosfs_clear_all_bookmarks();
        [self showAlertWithTitle:@"Mounts Removed"
                         message:@"The folders mounted from the Files app were removed, and mount -t ios mounts are not restored at the next launch."];
#endif
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)confirmResetRootfs {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Reset Rootfs"
                                                                   message:@"This will delete the current filesystem and re-import from the built-in rootfs. All data in the current filesystem will be lost."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel"
                                              style:UIAlertActionStyleCancel
                                            handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Reset"
                                              style:UIAlertActionStyleDestructive
                                            handler:^(UIAlertAction *action) {
        [self performResetRootfs];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)performResetRootfs {
    Roots *roots = Roots.instance;
    NSString *defaultRoot = roots.defaultRoot;

    // Delete the current default root's data directory
    NSURL *rootUrl = [roots rootUrl:defaultRoot];
    NSError *error = nil;
    [NSFileManager.defaultManager removeItemAtURL:rootUrl error:&error];
    if (error) {
        NSLog(@"Failed to remove root: %@", error);
    }

    // Remove it from the roots list so importRoot won't assert
    [[roots mutableOrderedSetValueForKey:@"roots"] removeObject:defaultRoot];

    // Re-import from bundle
    NSURL *archive = [NSBundle.mainBundle URLForResource:@"root" withExtension:@"tar.gz"];
    if (archive) {
        NSError *importError = nil;
        if (![roots importRootFromArchive:archive name:defaultRoot error:&importError progressReporter:nil]) {
            NSLog(@"Failed to import root: %@", importError);
            UIAlertController *errAlert = [UIAlertController alertControllerWithTitle:@"Reset Failed"
                                                                              message:importError.localizedDescription
                                                                       preferredStyle:UIAlertControllerStyleAlert];
            [errAlert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
            [self presentViewController:errAlert animated:YES completion:nil];
            return;
        }
    }

    roots.defaultRoot = defaultRoot;

    // Exit the app so it restarts with the fresh rootfs
    exit(0);
}

@end
