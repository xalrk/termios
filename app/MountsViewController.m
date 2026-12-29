//
//  MountsViewController.m
//  iSH
//

#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import "MountsViewController.h"
#import "iOSFS.h"

static void show_error(UIViewController *controller, NSString *title, NSError *error) {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                                                                   message:error.localizedDescription
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [controller presentViewController:alert animated:YES completion:nil];
}

static NSDictionary<NSString *, id> *find_mount(NSString *name) {
    for (NSDictionary<NSString *, id> *mount in iosfs_external_folder_mounts()) {
        if ([mount[@"name"] isEqualToString:name])
            return mount;
    }
    return nil;
}

// --- One mount ---

typedef NS_ENUM(NSInteger, MountSection) {
    MountSectionInfo,
    MountSectionOptions,
    MountSectionActions,
    MountSectionCount,
};

static NSString *const kMountInfoRows[] = {@"Linux path", @"Folder", @"Location", @"Status"};

@interface MountDetailViewController : UITableViewController
@property NSString *name;
@property NSDictionary<NSString *, id> *mount;
@end

@implementation MountDetailViewController

- (instancetype)initWithName:(NSString *)name {
    if (self = [super initWithStyle:UITableViewStyleInsetGrouped])
        self.name = name;
    return self;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = self.name;
    [self reload];
}

- (void)reload {
    self.mount = find_mount(self.name);
    if (self.mount == nil) {
        [self.navigationController popViewControllerAnimated:YES];
        return;
    }
    [self.tableView reloadData];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return MountSectionCount;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    switch (section) {
        case MountSectionInfo: return sizeof(kMountInfoRows) / sizeof(kMountInfoRows[0]);
        case MountSectionOptions: return 1;
        default: return self.builtin ? 2 : 3; // the shared folder cannot be removed
    }
}

- (BOOL)builtin {
    return [self.mount[@"builtin"] boolValue];
}

- (NSString *)status {
    if (self.mount[@"error"] != nil)
        return [@"Unavailable: " stringByAppendingString:self.mount[@"error"]];
    NSString *status = [self.mount[@"mounted"] boolValue] ? @"Mounted" : @"Not mounted";
    if ([self.mount[@"renewed"] boolValue])
        status = [status stringByAppendingString:@" (access renewed in this session)"];
    return status;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    cell.detailTextLabel.numberOfLines = 0;
    if (indexPath.section == MountSectionInfo) {
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        cell.textLabel.text = kMountInfoRows[indexPath.row];
        NSArray<NSString *> *values = @[self.mount[@"mountPoint"], self.mount[@"displayName"],
                self.mount[@"path"], [self status]];
        cell.detailTextLabel.text = values[(NSUInteger) indexPath.row];
        if (indexPath.row == 3 && self.mount[@"error"] != nil)
            cell.detailTextLabel.textColor = UIColor.systemRedColor;
    } else if (indexPath.section == MountSectionOptions) {
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        cell.textLabel.text = @"Read-only";
        UISwitch *toggle = [UISwitch new];
        toggle.on = [self.mount[@"readOnly"] boolValue];
        [toggle addTarget:self action:@selector(readOnlyChanged:) forControlEvents:UIControlEventValueChanged];
        cell.accessoryView = toggle;
    } else {
        NSArray<NSString *> *titles = @[@"Copy Linux Path", @"Refresh", @"Remove"];
        cell.textLabel.text = titles[(NSUInteger) indexPath.row];
        cell.textLabel.textColor = indexPath.row == 2 ? UIColor.systemRedColor : self.view.tintColor;
    }
    return cell;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == MountSectionOptions)
        return @"Linux programs cannot change the files in a read-only folder.";
    if (section == MountSectionActions && self.builtin)
        return @"This is Termios's own folder, shown in the Files app under On My iPhone > Termios. It is mounted at every launch and cannot be removed.";
    if (section == MountSectionActions)
        return @"Refresh asks iOS for access to every mounted folder again, for example after a drive was reconnected. Removing a mount does not change the folder.";
    return nil;
}

- (void)readOnlyChanged:(UISwitch *)toggle {
    NSError *error = nil;
    if (!iosfs_set_external_mount_read_only(self.name, toggle.on, &error) && error != nil)
        show_error(self, @"Could Not Change the Mount", error);
    [self reload];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    if (indexPath.section != MountSectionActions)
        return;
    if (indexPath.row == 0) {
        UIPasteboard.generalPasteboard.string = self.mount[@"mountPoint"];
    } else if (indexPath.row == 1) {
        iosfs_refresh_external_mounts();
        [self reload];
    } else {
        UIAlertController *confirm = [UIAlertController alertControllerWithTitle:@"Remove Mount?"
                message:[NSString stringWithFormat:@"%@ disappears from Linux. The folder itself is not changed.", self.mount[@"mountPoint"]]
                preferredStyle:UIAlertControllerStyleAlert];
        [confirm addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        [confirm addAction:[UIAlertAction actionWithTitle:@"Remove" style:UIAlertActionStyleDestructive
                handler:^(UIAlertAction *action) {
            iosfs_remove_external_folder_mount(self.name);
            [self.navigationController popViewControllerAnimated:YES];
        }]];
        [self presentViewController:confirm animated:YES completion:nil];
    }
}

@end

// --- All mounts ---

@interface MountsViewController () <UIDocumentPickerDelegate>

@property NSArray<NSDictionary<NSString *, id> *> *mounts;

@end

@implementation MountsViewController

- (void)viewDidLoad {
    [super viewDidLoad];

    self.title = @"Mounts";
    UIBarButtonItem *add = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd
                                                                         target:self
                                                                         action:@selector(addMount:)];
    UIBarButtonItem *refresh = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemRefresh
                                                                             target:self
                                                                             action:@selector(refreshMounts:)];
    refresh.accessibilityLabel = @"Refresh mounts";
    self.navigationItem.rightBarButtonItems = @[add, refresh];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self reloadMounts];
}

- (void)reloadMounts {
    self.mounts = iosfs_external_folder_mounts();
    [self.tableView reloadData];
}

- (void)refreshMounts:(id)sender {
    iosfs_refresh_external_mounts();
    [self reloadMounts];
}

- (void)addMount:(id)sender {
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ UTTypeFolder ]];
    picker.delegate = self;
    picker.allowsMultipleSelection = NO;
    [self presentViewController:picker animated:YES completion:nil];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return self.mounts.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Mount"];
    if (cell == nil) {
        cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"Mount"];
    }
    NSDictionary<NSString *, id> *mount = self.mounts[indexPath.row];
    cell.textLabel.text = mount[@"name"];
    NSString *detail = mount[@"mountPoint"];
    if ([mount[@"readOnly"] boolValue])
        detail = [detail stringByAppendingString:@" (read-only)"];
    if (mount[@"error"] != nil)
        detail = [detail stringByAppendingFormat:@" - unavailable: %@", mount[@"error"]];
    cell.detailTextLabel.text = detail;
    cell.detailTextLabel.numberOfLines = 0;
    cell.detailTextLabel.textColor = mount[@"error"] != nil ? UIColor.systemRedColor : UIColor.secondaryLabelColor;
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    MountDetailViewController *detail = [[MountDetailViewController alloc] initWithName:self.mounts[indexPath.row][@"name"]];
    [self.navigationController pushViewController:detail animated:YES];
}

- (BOOL)tableView:(UITableView *)tableView canEditRowAtIndexPath:(NSIndexPath *)indexPath {
    return ![self.mounts[indexPath.row][@"builtin"] boolValue];
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)editingStyle forRowAtIndexPath:(NSIndexPath *)indexPath {
    if (editingStyle != UITableViewCellEditingStyleDelete)
        return;

    iosfs_remove_external_folder_mount(self.mounts[indexPath.row][@"name"]);
    [self reloadMounts];
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    return @"Termios's own folder, On My iPhone > Termios in the Files app, is always at /mnt/Termios. Other folders are mounted under /mnt/<short name>. Select one to make it read-only, refresh it or copy its path.";
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    if (urls.count == 0)
        return;

    NSError *error = nil;
    if (!iosfs_add_external_folder_mount_url(urls[0], &error)) {
        show_error(self, @"Mount Failed", error);
        return;
    }

    [self reloadMounts];
}

@end
