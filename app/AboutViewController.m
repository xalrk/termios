//
//  AboutViewController.m
//  iSH
//
//  Created by Theodore Dubois on 9/23/18.
//

#import "AboutViewController.h"
#import "AppDelegate.h"
#import "CurrentRoot.h"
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

@interface AboutViewController ()
@property (weak, nonatomic) IBOutlet UITableViewCell *capsLockMappingCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *themeCell;
@property (weak, nonatomic) IBOutlet UISwitch *disableDimmingSwitch;
@property (weak, nonatomic) IBOutlet UITextField *launchCommandField;
@property (weak, nonatomic) IBOutlet UITextField *bootCommandField;

@property (weak, nonatomic) IBOutlet UITableViewCell *sendFeedback;

@property (weak, nonatomic) IBOutlet UITableViewCell *mountsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *keyBarCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *permissionsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *exportContainerCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *resetMountsCell;
@property (weak, nonatomic) IBOutlet UITableViewCell *resetRootfsCell;

@property (weak, nonatomic) IBOutlet UILabel *versionLabel;

@property (weak, nonatomic) IBOutlet NSLayoutConstraint *saddamHussein;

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
    _versionLabel.text = [NSString stringWithFormat:@"TermiOS %@ (Build %@)",
                          [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                          [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleVersion"]];

    [UserPreferences.shared observe:@[@"capsLockMapping", @"fontSize", @"launchCommand", @"bootCommand"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateUI];
        });
    }];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(_updateUI:) name:FsUpdatedNotification object:nil];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self _updateUI];
}

- (void)updateViewConstraints {
    self.saddamHussein.constant = UIEdgeInsetsInsetRect(self.tableView.frame, self.tableView.adjustedContentInset).size.height;
    [super updateViewConstraints];
}

- (IBAction)dismiss:(id)sender {
    [self dismissViewControllerAnimated:self completion:nil];
}

- (void)exitRecovery:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:NO forKey:@"recovery"];
    exit(0);
}

- (void)_updateUI:(NSNotification *)notification {
    [self _updateUI];
}

- (void)_updateUI {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    self.disableDimmingSwitch.on = UserPreferences.shared.shouldDisableDimming;
    self.launchCommandField.text = [UserPreferences.shared.launchCommand componentsJoinedByString:@" "];
    self.bootCommandField.text = [UserPreferences.shared.bootCommand componentsJoinedByString:@" "];

    [self.tableView reloadData];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView cellForRowAtIndexPath:indexPath];
    if (cell == self.sendFeedback) {
        [UIApplication openURL:@"https://github.com/xalrk/termios/issues"];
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

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == 1) { // filesystems
        if (!FsIsManaged()) {
            return @"The current filesystem is not managed by ios-linuxkit.";
        }
    }
    return [super tableView:tableView titleForFooterInSection:section];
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

// Copies the root filesystems to the Documents folder, from where they can be
// copied to a computer through file sharing. The copy can be large, so it runs
// off the main thread and reports its result.
- (void)exportContainer {
    UIAlertController *progress = [UIAlertController alertControllerWithTitle:@"Exporting Filesystems"
                                                                      message:@"Copying the filesystems to the Documents folder…"
                                                               preferredStyle:UIAlertControllerStyleAlert];
    [self presentViewController:progress animated:YES completion:^{
        NSURL *container = ContainerURL();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSFileManager *manager = NSFileManager.defaultManager;
            NSURL *documents = [manager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask][0];
            NSURL *copy = [documents URLByAppendingPathComponent:@"roots copy"];
            NSError *error = nil;
            [manager removeItemAtURL:copy error:nil];
            BOOL copied = [manager copyItemAtURL:[container URLByAppendingPathComponent:@"roots"] toURL:copy error:&error];
            dispatch_async(dispatch_get_main_queue(), ^{
                [progress dismissViewControllerAnimated:YES completion:^{
                    if (copied)
                        [self showAlertWithTitle:@"Filesystems Exported"
                                         message:@"They are in the folder \"roots copy\" in TermiOS's Documents folder. "
                                                 @"Copy them to a computer through file sharing in Finder or the Apple Devices app."];
                    else
                        [self showAlertWithTitle:@"Export Failed" message:error.localizedDescription ?: @"The copy failed."];
                }];
            });
        });
    }];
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
