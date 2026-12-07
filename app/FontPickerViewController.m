//
//  FontPickerViewController.m
//  iSH
//
//  Created by Theodore Dubois on 10/26/19.
//

#import "FontPickerViewController.h"
#import "UserPreferences.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import "ImportedFonts.h"
// Import Font…: fonts copied into the app's storage (ImportedFonts.h),
// listed after the built-in ones and removed with a swipe.
#define HAVE_IMPORTED_FONTS 1
#endif

@interface FontPickerViewController ()
#ifdef HAVE_IMPORTED_FONTS
    <UIDocumentPickerDelegate>
#endif

@property NSArray<NSDictionary<NSString *, NSString *> *> *fontOptions;
@property NSUInteger builtInCount;

@end

@implementation FontPickerViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    [self loadFontOptions];
}

- (void)loadFontOptions {
    NSMutableArray<NSDictionary<NSString *, NSString *> *> *options = [@[
        @{
            @"name": @"Webterm Default",
            @"family": @"\"JetBrainsMono Nerd Font Mono\", \"FiraCode Nerd Font Mono\", ui-monospace, \"SFMono-Regular\", Menlo, Monaco, monospace",
            @"previewFamily": @"JetBrainsMonoNFM-Regular",
        },
        @{
            @"name": @"JetBrains Mono Nerd Font",
            @"family": @"JetBrainsMono Nerd Font Mono",
            @"previewFamily": @"JetBrainsMonoNFM-Regular",
        },
        @{
            @"name": @"FiraCode Nerd Font Mono",
            @"family": @"FiraCode Nerd Font Mono",
            @"previewFamily": @"FiraCode Nerd Font Mono",
        },
        @{
            @"name": @"System Monospace",
            @"family": @"ui-monospace",
            @"previewFamily": @"Menlo",
        },
        @{
            @"name": @"Menlo",
            @"family": @"Menlo",
            @"previewFamily": @"Menlo",
        },
        @{
            @"name": @"Monaco",
            @"family": @"Monaco",
            @"previewFamily": @"Menlo",
        },
    ] mutableCopy];
    self.builtInCount = options.count;
#ifdef HAVE_IMPORTED_FONTS
    for (TermiosImportedFont *font in imported_fonts()) {
        [options addObject:@{
            @"name": font.family,
            @"family": font.cssFamily,
            @"previewFamily": font.postScriptName,
        }];
    }
#endif
    self.fontOptions = options;
}

- (BOOL)isImportRow:(NSIndexPath *)indexPath {
    return indexPath.section == 1;
}

- (BOOL)isImportedFontRow:(NSIndexPath *)indexPath {
    return indexPath.section == 0 && (NSUInteger) indexPath.row >= self.builtInCount;
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
#ifdef HAVE_IMPORTED_FONTS
    return 2;
#else
    return 1;
#endif
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return section == 0 ? (NSInteger) self.fontOptions.count : 1;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
#ifdef HAVE_IMPORTED_FONTS
    if (section == 1)
        return [NSString stringWithFormat:@"A TrueType or OpenType font (.ttf, .otf or .ttc, up to %d MB) from the Files "
                "app. Termios keeps its own copy; swipe an imported font to remove it.", IMPORTED_FONT_MAX_BYTES >> 20];
#endif
    return nil;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Font"];
    if ([self isImportRow:indexPath]) {
        cell.textLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
        cell.textLabel.adjustsFontForContentSizeCategory = YES;
        cell.textLabel.textColor = self.view.tintColor;
        cell.textLabel.text = @"Import Font…";
        cell.accessoryType = UITableViewCellAccessoryNone;
        return cell;
    }
    cell.textLabel.textColor = UIColor.labelColor;
    NSDictionary<NSString *, NSString *> *fontOption = self.fontOptions[indexPath.row];
    NSString *family = fontOption[@"family"];
    NSString *previewFamily = fontOption[@"previewFamily"];
    UIFont *font = [UIFont fontWithName:previewFamily size:18];
    if (font == nil) {
        if (@available(iOS 13.0, *)) {
            font = [UIFont monospacedSystemFontOfSize:18 weight:UIFontWeightRegular];
        }
    }
    if (font == nil) {
        font = [UIFont fontWithName:@"Menlo" size:18];
    }
    cell.textLabel.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleBody] scaledFontForFont:font];
    cell.textLabel.adjustsFontForContentSizeCategory = YES;
    cell.textLabel.text = fontOption[@"name"];
    if ([family isEqualToString:UserPreferences.shared.fontFamily])
        cell.accessoryType = UITableViewCellAccessoryCheckmark;
    else
        cell.accessoryType = UITableViewCellAccessoryNone;
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
#ifdef HAVE_IMPORTED_FONTS
    if ([self isImportRow:indexPath]) {
        [self pickFont];
        return;
    }
#endif
    UserPreferences.shared.fontFamily = self.fontOptions[indexPath.row][@"family"];
    [self.navigationController popViewControllerAnimated:YES];
}

#ifdef HAVE_IMPORTED_FONTS

- (void)pickFont {
    NSMutableArray<UTType *> *types = [NSMutableArray arrayWithObject:UTTypeFont];
    for (NSString *extension in @[@"ttf", @"otf", @"ttc"]) {
        UTType *type = [UTType typeWithFilenameExtension:extension];
        if (type != nil)
            [types addObject:type];
    }
    // A copy, in the app's temporary folder: no access to the original is
    // kept, and the copy is deleted once imported.
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types
                                                                                                         asCopy:YES];
    picker.delegate = self;
    picker.allowsMultipleSelection = NO;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    NSURL *url = urls.firstObject;
    if (url == nil)
        return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        TermiosImportedFont *font = imported_font_import(url, &error);
        [NSFileManager.defaultManager removeItemAtURL:url error:nil];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (font == nil) {
                [self showMessage:@"Font Not Imported" detail:error.localizedDescription];
                return;
            }
            [self loadFontOptions];
            [self.tableView reloadData];
        });
    });
}

- (void)showMessage:(NSString *)title detail:(NSString *)detail {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:detail
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView
        trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath {
    if (![self isImportedFontRow:indexPath])
        return [UISwipeActionsConfiguration configurationWithActions:@[]];
    NSString *family = self.fontOptions[indexPath.row][@"family"];
    UIContextualAction *remove = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleDestructive
            title:@"Remove" handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
        [self removeFontWithFamily:family];
        done(YES);
    }];
    return [UISwipeActionsConfiguration configurationWithActions:@[remove]];
}

- (void)removeFontWithFamily:(NSString *)cssFamily {
    TermiosImportedFont *font = imported_font_for_css_family(cssFamily);
    if (font == nil)
        return;
    // A terminal set to the removed font goes back to the default.
    if ([UserPreferences.shared.fontFamily isEqualToString:font.cssFamily])
        UserPreferences.shared.fontFamily = nil;
    NSError *error = nil;
    if (!imported_font_remove(font, &error))
        [self showMessage:@"Font Not Removed" detail:error.localizedDescription];
    [self loadFontOptions];
    [self.tableView reloadData];
}

#endif

@end
