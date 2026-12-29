//
//  ThemeViewController.m
//  iSH
//
//  Created by Charlie Melbye on 11/12/18.
//

#import "AboutAppearanceViewController.h"
#import "FontPickerViewController.h"
#import "TerminalView.h"
#import "ThemesViewController.h"
#import "UserPreferences.h"
#import "NSObject+SaneKVO.h"
#if !ISH_LINUX
#include "fs/tty.h"
#endif

@interface AboutAppearanceViewController ()
@property (strong, nonatomic) IBOutlet UISwitch *blinkCursor;
@property (strong, nonatomic) IBOutlet UISegmentedControl *cursorStyle;
@property (strong, nonatomic) IBOutlet UISwitch *hideStatusBar;
@end

char *previewString = "# cat /proc/ish/colors\r\n"
"\x1B[30m" "Termios" "\x1B[39m "
"\x1B[31m" "Termios" "\x1B[39m "
"\x1B[32m" "Termios" "\x1B[39m "
"\x1B[33m" "Termios" "\x1B[39m "
"\x1B[34m" "Termios" "\x1B[39m "
"\x1B[35m" "Termios" "\x1B[39m "
"\x1B[36m" "Termios" "\x1B[39m "
"\x1B[37m" "Termios" "\x1B[39m" "\r\n\x1B[7m"
"\x1B[40m" "Termios" "\x1B[39m "
"\x1B[41m" "Termios" "\x1B[39m "
"\x1B[42m" "Termios" "\x1B[39m "
"\x1B[43m" "Termios" "\x1B[39m "
"\x1B[44m" "Termios" "\x1B[39m "
"\x1B[45m" "Termios" "\x1B[39m "
"\x1B[46m" "Termios" "\x1B[39m "
"\x1B[47m" "Termios" "\x1B[39m" "\x1B[0m\x1B[1m\r\n"
"\x1B[90m" "Termios" "\x1B[39m "
"\x1B[91m" "Termios" "\x1B[39m "
"\x1B[92m" "Termios" "\x1B[39m "
"\x1B[93m" "Termios" "\x1B[39m "
"\x1B[94m" "Termios" "\x1B[39m "
"\x1B[95m" "Termios" "\x1B[39m "
"\x1B[96m" "Termios" "\x1B[39m "
"\x1B[97m" "Termios" "\x1B[39m" "\r\n\x1B[7m"
"\x1B[100m" "Termios" "\x1B[39m "
"\x1B[101m" "Termios" "\x1B[39m "
"\x1B[102m" "Termios" "\x1B[39m "
"\x1B[103m" "Termios" "\x1B[39m "
"\x1B[104m" "Termios" "\x1B[39m "
"\x1B[105m" "Termios" "\x1B[39m "
"\x1B[106m" "Termios" "\x1B[39m "
"\x1B[107m" "Termios" "\x1B[39m" "\x1B[0m\r\n"
"# ";

@implementation AboutAppearanceViewController {
    TerminalView *_terminalView;
    Terminal *_terminal;
    struct tty *_tty;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self updateTableAppearance];
    [UserPreferences.shared observe:@[@"theme", @"fontSize", @"fontFamily", @"colorScheme", @"accent"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self updateTableAppearance];
            [self.tableView reloadData];
        });
    }];
    
    [UserPreferences.shared observe:@[@"cursorStyle", @"blinkCursor", @"hideStatusBar"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self updateOtherControls];
        });
    }];
    [self updateOtherControls];
    
#if !ISH_LINUX
    if (![NSUserDefaults.standardUserDefaults boolForKey:@"recovery"]) {
        _terminal = [Terminal createPseudoTerminal:&_tty];
        if (_terminal == nil)
            _tty = NULL; // it held an error
        [_terminal sendOutput:previewString length:(int)strlen(previewString)];
        // Select "/proc/ish/colors" and draw the cursor solid, so the preview
        // shows both in the theme and accent.
        [_terminal observe:@[@"loaded"] options:NSKeyValueObservingOptionInitial owner:self usingBlock:^(typeof(self) self) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (self->_terminal.loaded)
                    [self->_terminal.webView evaluateJavaScript:@"exports.showPreviewMarks?.(6, 0, 16)" completionHandler:nil];
            });
        }];
    }
#endif
}

#if !ISH_LINUX
// The preview's terminal lives as long as its tty, with a web page of its
// own, so it is let go with this screen.
- (void)dealloc {
    if (_tty == NULL)
        return;
    lock(&ttys_lock);
    tty_release(_tty);
    unlock(&ttys_lock);
}
#endif

#pragma mark - Table view data source

enum {
    PreviewSection,
    MainSection,
    AccentSection,
    ColorSchemeSection,
    CursorSection,
    StatusBarSection,
    NumberOfSections,
};

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return NumberOfSections;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    switch (section) {
        case PreviewSection: return 2;
        case MainSection: return 3;
        case AccentSection: return 1;
        case ColorSchemeSection: return 3;
        case CursorSection: return 2;
        case StatusBarSection: return 1;
        default: NSAssert(NO, @"unhandled section"); return 0;
    }
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    switch (section) {
        case PreviewSection: return @"Preview";
        case AccentSection: return @"Accent";
        case ColorSchemeSection: return @"Color Scheme";
        case CursorSection: return @"Cursor";
        case StatusBarSection: return @"Status Bar";
        default: return nil;
    }
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    switch (section) {
        case PreviewSection: return @"Change the color scheme used for the preview.";
        case AccentSection: return @"Colors the cursor, the selection, buttons in Settings, latched keys on the key bar and the active tab. Programs' colors stay the theme's.";
        default: return nil;
    }
}

- (NSString *)reuseIdentifierForIndexPath:(NSIndexPath *)indexPath {
    switch (indexPath.section) {
        case PreviewSection: return @[@"Preview", @"Color Scheme Preview"][indexPath.row];
        case MainSection: return @[@"Theme Name", @"Font", @"Font Size"][indexPath.row];
        case ColorSchemeSection: return @"Color Scheme";
        case CursorSection: return @[@"Cursor Style", @"Blink Cursor"][indexPath.row];
        case StatusBarSection: return @"Status Bar";
        default: return nil;
    }
}

- (CGFloat)tableView:(UITableView *)tableView heightForRowAtIndexPath:(NSIndexPath *)indexPath {
    if (indexPath.section == PreviewSection && indexPath.row == 0) {
        // Try a best-effort guess as to how big the preview should be.
        return [@"\n\n\n\n\n\n" sizeWithAttributes:@{NSFontAttributeName: UserPreferences.shared.approximateFont}].height + 10;
    } else {
        return UITableViewAutomaticDimension;
    }
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    if (indexPath.section == AccentSection)
        return [self accentCell];
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:[self reuseIdentifierForIndexPath:indexPath] forIndexPath:indexPath];
    cell.selectionStyle = UITableViewCellSelectionStyleDefault;
    
    switch (indexPath.section) {
        case PreviewSection:
            switch (indexPath.row) {
                case 0:
                    _terminalView = [cell viewWithTag:1];
                    _terminalView.userInteractionEnabled = NO;
                    [self updatePreviewBackground];
                    _terminalView.terminal = _terminal;
                    break;
                case 1: {
                    UISegmentedControl *segmentedControl = [cell viewWithTag:1];
                    [segmentedControl addTarget:self action:@selector(changePreviewTheme:) forControlEvents:UIControlEventValueChanged];
                    [self changePreviewTheme:segmentedControl];
                    cell.selectionStyle = UITableViewCellSelectionStyleNone;
                    break;
                }
            }
            break;
            
        case MainSection:
            switch (indexPath.row) {
                case 0:
                    cell.detailTextLabel.text = UserPreferences.shared.theme.name;
                    break;
                case 1:
                    cell.detailTextLabel.text = UserPreferences.shared.fontFamilyUserFacingName;
                    cell.detailTextLabel.font = [UIFont fontWithDescriptor:UserPreferences.shared.approximateFont.fontDescriptor size:cell.detailTextLabel.font.pointSize];
                    break;
                case 2: {
                    UserPreferences *prefs = [UserPreferences shared];
                    UILabel *label = [cell viewWithTag:1];
                    UIStepper *stepper = [cell viewWithTag:2];
                    label.text = prefs.fontSize.stringValue;
                    stepper.value = prefs.fontSize.doubleValue;
                    cell.selectionStyle = UITableViewCellSelectionStyleNone;
                    break;
                }
            }
            break;
            
        case ColorSchemeSection:
            switch (indexPath.row) {
                case 0:
                    cell.textLabel.text = @"Match System";
                    break;
                case 1:
                    cell.textLabel.text = @"Light";
                    break;
                case 2:
                    cell.textLabel.text = @"Dark";
                    break;
            }
            cell.accessoryType = indexPath.row == UserPreferences.shared.colorScheme ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
            break;
            
        case CursorSection:
        case StatusBarSection:
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
            break;
    }
    
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    
    switch (indexPath.section) {
        case MainSection:
            switch (indexPath.row) {
                case 0: { // theme
                    ThemesViewController *themesViewController = [self.storyboard instantiateViewControllerWithIdentifier:@"Themes"];
                    [self.navigationController pushViewController:themesViewController animated:YES];
                    break;
                }
                case 1: // font family
                    [self selectFont:nil];
                    break;
            }
            break;
        case ColorSchemeSection:
            [UserPreferences.shared setColorScheme:indexPath.row];
    }
}

// Five round swatches and the name of the chosen accent. The swatches grow
// with Dynamic Type and stay at least 44 points wide.
- (UITableViewCell *)accentCell {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    UserPreferences *prefs = UserPreferences.shared;
    UITraitCollection *traits = self.traitCollection;
    CGFloat size = MIN(60, MAX(44, [[UIFontMetrics metricsForTextStyle:UIFontTextStyleBody] scaledValueForValue:44
                                                                       compatibleWithTraitCollection:traits]));
    UIStackView *swatches = [UIStackView new];
    swatches.axis = UILayoutConstraintAxisHorizontal;
    swatches.distribution = UIStackViewDistributionEqualSpacing;
    swatches.alignment = UIStackViewAlignmentCenter;
    NSArray<NSString *> *names = UserPreferences.accentNames;
    for (NSUInteger i = 0; i < names.count; i++) {
        BOOL chosen = [names[i] isEqualToString:prefs.accent];
        UIButton *swatch = [UIButton buttonWithType:UIButtonTypeCustom];
        swatch.tag = (NSInteger) i;
        swatch.backgroundColor = [UserPreferences tintColorForAccent:names[i]];
        swatch.layer.cornerRadius = size / 2;
        swatch.layer.borderWidth = chosen ? 3 : 1;
        swatch.layer.borderColor = [(chosen ? UIColor.labelColor : UIColor.separatorColor) resolvedColorWithTraitCollection:traits].CGColor;
        if (chosen) {
            UIImageSymbolConfiguration *config = [UIImageSymbolConfiguration configurationWithPointSize:size * 0.4 weight:UIImageSymbolWeightBold];
            [swatch setImage:[UIImage systemImageNamed:@"checkmark" withConfiguration:config] forState:UIControlStateNormal];
            swatch.tintColor = [prefs inkOnAccentOnDarkBackground:traits.userInterfaceStyle == UIUserInterfaceStyleDark];
        }
        swatch.accessibilityLabel = [UserPreferences labelForAccent:names[i]];
        swatch.accessibilityTraits = UIAccessibilityTraitButton | (chosen ? UIAccessibilityTraitSelected : 0);
        [swatch addTarget:self action:@selector(accentChanged:) forControlEvents:UIControlEventPrimaryActionTriggered];
        [swatch.widthAnchor constraintEqualToConstant:size].active = YES;
        [swatch.heightAnchor constraintEqualToConstant:size].active = YES;
        [swatches addArrangedSubview:swatch];
    }
    UILabel *name = [UILabel new];
    name.text = [UserPreferences labelForAccent:prefs.accent];
    name.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    name.adjustsFontForContentSizeCategory = YES;
    name.textAlignment = NSTextAlignmentCenter;
    name.numberOfLines = 0;
    // The selected swatch already says its name to VoiceOver.
    name.isAccessibilityElement = NO;
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[swatches, name]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 8;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [cell.contentView addSubview:stack];
    UILayoutGuide *margins = cell.contentView.layoutMarginsGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:margins.leadingAnchor],
        [stack.trailingAnchor constraintEqualToAnchor:margins.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:margins.topAnchor],
        [stack.bottomAnchor constraintEqualToAnchor:margins.bottomAnchor],
    ]];
    return cell;
}

- (void)accentChanged:(UIButton *)sender {
    NSArray<NSString *> *names = UserPreferences.accentNames;
    if (sender.tag >= 0 && sender.tag < (NSInteger) names.count)
        UserPreferences.shared.accent = names[(NSUInteger) sender.tag];
}

- (void)traitCollectionDidChange:(UITraitCollection *)previousTraitCollection {
    [super traitCollectionDidChange:previousTraitCollection];
    // The swatch borders and checkmark are resolved for one appearance.
    if (previousTraitCollection.userInterfaceStyle != self.traitCollection.userInterfaceStyle ||
        previousTraitCollection.preferredContentSizeCategory != self.traitCollection.preferredContentSizeCategory)
        [self.tableView reloadSections:[NSIndexSet indexSetWithIndex:AccentSection] withRowAnimation:UITableViewRowAnimationNone];
}

- (void)updateOtherControls {
    self.hideStatusBar.on = UserPreferences.shared.hideStatusBar;
    self.cursorStyle.selectedSegmentIndex = UserPreferences.shared.cursorStyle;
    self.blinkCursor.on = UserPreferences.shared.blinkCursor;
    [self setNeedsStatusBarAppearanceUpdate];
}

- (void)updateTableAppearance {
    if (@available(iOS 13, *)) {
        self.overrideUserInterfaceStyle = UserPreferences.shared.userInterfaceStyle;
        self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
        self.tableView.backgroundColor = UIColor.systemGroupedBackgroundColor;
    }
    [self updatePreviewBackground];
}

- (void)updatePreviewBackground {
    if (!_terminalView) {
        return;
    }
    Palette *palette = UserPreferences.shared.palette;
    if (_terminalView.overrideAppearance == OverrideAppearanceLight) {
        palette = UserPreferences.shared.theme.lightPalette;
    } else if (_terminalView.overrideAppearance == OverrideAppearanceDark) {
        palette = UserPreferences.shared.theme.darkPalette;
    }
    _terminalView.backgroundColor = [[UIColor alloc] ish_initWithHexString:palette.backgroundColor];
}

- (void)changePreviewTheme:(UISegmentedControl *)sender {
    _terminalView.overrideAppearance = sender.selectedSegmentIndex ? OverrideAppearanceDark : OverrideAppearanceLight;
    [self updatePreviewBackground];
}

- (void)selectFont:(id)sender {
    FontPickerViewController *fontPicker = [self.storyboard instantiateViewControllerWithIdentifier:@"FontPicker"];
    [self.navigationController pushViewController:fontPicker animated:YES];
}

- (IBAction)fontSizeChanged:(UIStepper *)sender {
    UserPreferences.shared.fontSize = @((int) sender.value);
}

- (IBAction)hideStatusBarChanged:(UISwitch *)sender {
    UserPreferences.shared.hideStatusBar = sender.on;
    [self setNeedsStatusBarAppearanceUpdate];
}

- (IBAction)cursorStyleChanged:(UISegmentedControl *)sender {
    [UserPreferences.shared setCursorStyle:sender.selectedSegmentIndex];
}

- (IBAction)blinkCursorChanged:(UISwitch *)sender {
    [UserPreferences.shared setBlinkCursor:sender.on];
}
@end
