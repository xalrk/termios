//
//  AboutViewController.m
//  iSH
//
//  Created by Theodore Dubois on 9/23/18.
//

#include <errno.h>
#include <string.h>
#include <unistd.h>
#import "AboutViewController.h"
#import "LinuxUserSetup.h"
#import "AppDelegate.h"
#import "AppGroup.h"
#import "Roots.h"
#import "UserPreferences.h"
#import "iOSFS.h"
#import "MountsViewController.h"
#import "TerminalKeyBar.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestPolicyViewController.h"
#import "GuestPure.h"
// The row for the host fault log, after Send Feedback.
#define FAULT_ROW 1
#endif
#import "UIApplication+OpenURL.h"
#import "KeptWidgets.h"
#import "NSObject+SaneKVO.h"
#include "SigningExpiry.h"

@interface AboutViewController () <UIDocumentPickerDelegate>
@property (weak, nonatomic) IBOutlet UITableViewCell *capsLockMappingCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *themeCell;
@property (weak, nonatomic) IBOutlet UISwitch *disableDimmingSwitch;
@property (weak, nonatomic) IBOutlet UISwitch *sharedPhotosJPEGSwitch;
@property (weak, nonatomic) IBOutlet UISwitch *sharedPhotosLocationSwitch;
@property (weak, nonatomic) IBOutlet UISwitch *inboxHookSwitch;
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
#ifdef FAULT_ROW
// The last line of host-faults.log, or nil, and its row.
@property (nonatomic, copy) NSString *faultLine;
@property (nonatomic) NSDate *faultDate;
@property (nonatomic) UITableViewCell *faultCell;
@property (nonatomic) NSInteger feedbackSection;
#endif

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
    [self showProfileExpiry];

    [UserPreferences.shared observe:@[@"capsLockMapping", @"fontSize", @"launchCommand", @"bootCommand"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateUI];
        });
    }];
}

// A sideloaded build stops opening when its provisioning profile expires;
// the date goes under the version. Nothing without a profile (simulator and
// App Store builds) or when its date cannot be read.
- (void)showProfileExpiry {
    NSString *path = [NSBundle.mainBundle pathForResource:@"embedded" ofType:@"mobileprovision"];
    int64_t expiry = 0;
    if (path == nil || !signing_expiry_read(path.fileSystemRepresentation, &expiry))
        return;
    NSDate *date = [NSDate dateWithTimeIntervalSince1970:(NSTimeInterval) expiry];
    NSString *when = [NSDateFormatter localizedStringFromDate:date dateStyle:NSDateFormatterMediumStyle
                                                    timeStyle:NSDateFormatterShortStyle];
    NSString *line = date.timeIntervalSinceNow > 0 ? [NSString stringWithFormat:@"Signing expires %@", when] :
            [NSString stringWithFormat:@"Signing expired %@", when];
    self.versionLabel.numberOfLines = 2;
    self.versionLabel.text = [NSString stringWithFormat:@"%@\n%@", self.versionLabel.text, line];
    UIView *footer = self.tableView.tableFooterView;
    if (footer != nil) {
        CGRect frame = footer.frame;
        frame.size.height = MAX(frame.size.height, 64);
        footer.frame = frame;
        self.versionLabel.frame = footer.bounds;
        self.tableView.tableFooterView = footer;
    }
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
    kept_widgets_app_will_exit(NO);
    exit(0);
}

- (void)_updateUI {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    self.disableDimmingSwitch.on = UserPreferences.shared.shouldDisableDimming;
    self.sharedPhotosJPEGSwitch.on = UserPreferences.shared.convertSharedPhotosToJPEG;
    self.sharedPhotosLocationSwitch.on = UserPreferences.shared.removeLocationFromSharedPhotos;
    self.inboxHookSwitch.on = UserPreferences.shared.runInboxHook;
    self.launchCommandField.text = [UserPreferences.shared.launchCommand componentsJoinedByString:@" "];
    self.bootCommandField.text = [UserPreferences.shared.bootCommand componentsJoinedByString:@" "];
#ifdef FAULT_ROW
    [self loadFault];
#endif

    [self.tableView reloadData];
}

#ifdef FAULT_ROW
// --- Last fault ---
//
// An unrecovered host fault ends the app; its line is appended to
// host-faults.log in Library/Caches (platform/native_fault_app.c, opened in
// AppDelegate.m), which neither the guest nor the Files app can see: the line
// holds addresses of the app's own code. Only this row shows it, to the
// owner, and only while the file holds a line. It is never part of termios
// info or anything else a guest program can read.

static NSString *fault_log_path(void) {
    NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    return [caches stringByAppendingPathComponent:@"host-faults.log"];
}

- (void)loadFault {
    NSString *path = fault_log_path();
    NSFileHandle *file = path != nil ? [NSFileHandle fileHandleForReadingAtPath:path] : nil;
    NSData *tail = nil;
    if (file != nil) {
        // The last line is all that is shown; the file is kept small anyway.
        unsigned long long size = [file seekToEndOfFile];
        [file seekToFileOffset:size > 4096 ? size - 4096 : 0];
        tail = [file readDataToEndOfFile];
        [file closeFile];
    }
    NSDate *date = nil;
    self.faultLine = tail != nil ? guest_fault_log_last(tail, &date) : nil;
    self.faultDate = date;
    self.faultCell = nil;
    if (self.faultLine != nil && self.feedbackSection == 0)
        self.feedbackSection = [self sectionOfCell:self.sendFeedback];
}

- (NSInteger)sectionOfCell:(UITableViewCell *)cell {
    NSInteger sections = [super numberOfSectionsInTableView:self.tableView];
    for (NSInteger section = 0; section < sections; section++) {
        NSInteger rows = [super tableView:self.tableView numberOfRowsInSection:section];
        for (NSInteger row = 0; row < rows; row++) {
            if ([super tableView:self.tableView cellForRowAtIndexPath:[NSIndexPath indexPathForRow:row
                    inSection:section]] == cell)
                return section;
        }
    }
    return -1;
}

- (NSString *)faultText {
    NSString *when = self.faultDate != nil ? [NSDateFormatter localizedStringFromDate:self.faultDate
            dateStyle:NSDateFormatterMediumStyle timeStyle:NSDateFormatterMediumStyle] : @"unknown time";
    return [NSString stringWithFormat:@"%@\n%@", when, self.faultLine];
}

- (BOOL)isFaultRow:(NSIndexPath *)indexPath {
    return self.faultLine != nil && indexPath.section == self.feedbackSection && self.feedbackSection >= 0 &&
            indexPath.row == [super tableView:self.tableView numberOfRowsInSection:indexPath.section];
}

- (UITableViewCell *)makeFaultCell {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    UILabel *title = [UILabel new];
    title.text = @"Last Fault";
    title.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    UILabel *detail = [UILabel new];
    detail.text = self.faultText;
    detail.numberOfLines = 0;
    detail.lineBreakMode = NSLineBreakByCharWrapping;
    detail.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote]
            scaledFontForFont:[UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular]];
    detail.textColor = UIColor.secondaryLabelColor;
    UIButton *copy = [UIButton buttonWithType:UIButtonTypeSystem];
    [copy setTitle:@"Copy" forState:UIControlStateNormal];
    [copy addTarget:self action:@selector(copyFault) forControlEvents:UIControlEventTouchUpInside];
    UIButton *clear = [UIButton buttonWithType:UIButtonTypeSystem];
    [clear setTitle:@"Clear" forState:UIControlStateNormal];
    [clear setTitleColor:UIColor.systemRedColor forState:UIControlStateNormal];
    [clear addTarget:self action:@selector(clearFault) forControlEvents:UIControlEventTouchUpInside];
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:@[copy, clear]];
    buttons.spacing = 24;
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[title, detail, buttons]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.alignment = UIStackViewAlignmentLeading;
    stack.spacing = 4;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [cell.contentView addSubview:stack];
    UILayoutGuide *margins = cell.contentView.layoutMarginsGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:margins.leadingAnchor],
        [stack.trailingAnchor constraintEqualToAnchor:margins.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:margins.topAnchor],
        [stack.bottomAnchor constraintEqualToAnchor:margins.bottomAnchor],
        [detail.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
    ]];
    return cell;
}

- (void)copyFault {
    if (self.faultLine != nil)
        UIPasteboard.generalPasteboard.string = self.faultText;
}

// Emptied, not removed: the fault handler keeps the file open for appending.
- (void)clearFault {
    NSString *path = fault_log_path();
    if (path != nil && truncate(path.fileSystemRepresentation, 0) != 0 && errno != ENOENT)
        NSLog(@"cannot clear the host fault log: %s", strerror(errno));
    [self loadFault];
    [self.tableView reloadData];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    NSInteger rows = [super tableView:tableView numberOfRowsInSection:section];
    return rows + (self.faultLine != nil && section == self.feedbackSection ? 1 : 0);
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    if (![self isFaultRow:indexPath])
        return [super tableView:tableView cellForRowAtIndexPath:indexPath];
    if (self.faultCell == nil)
        self.faultCell = [self makeFaultCell];
    return self.faultCell;
}

- (CGFloat)tableView:(UITableView *)tableView heightForRowAtIndexPath:(NSIndexPath *)indexPath {
    if ([self isFaultRow:indexPath])
        return UITableViewAutomaticDimension;
    return [super tableView:tableView heightForRowAtIndexPath:indexPath];
}

- (NSInteger)tableView:(UITableView *)tableView indentationLevelForRowAtIndexPath:(NSIndexPath *)indexPath {
    if ([self isFaultRow:indexPath])
        return 0;
    return [super tableView:tableView indentationLevelForRowAtIndexPath:indexPath];
}
#endif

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

- (IBAction)inboxHookChanged:(id)sender {
    UserPreferences.shared.runInboxHook = self.inboxHookSwitch.on;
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
                                                                   message:@"This removes every folder mounted from the Files app. The files in those folders are not changed."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Remove All"
                                              style:UIAlertActionStyleDestructive
                                            handler:^(UIAlertAction *action) {
#if !ISH_LINUX
        iosfs_clear_all_bookmarks();
        [self showAlertWithTitle:@"Mounts Removed"
                         message:@"The folders mounted from the Files app were removed and are not restored at the next launch."];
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
        linux_setup_mark_new(defaultRoot);
    }

    roots.defaultRoot = defaultRoot;

    // Exit the app so it restarts with the fresh rootfs
    kept_widgets_app_will_exit(YES);
    exit(0);
}

@end
