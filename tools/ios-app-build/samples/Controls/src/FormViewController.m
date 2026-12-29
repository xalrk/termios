#import "FormViewController.h"
#import "Marker.h"
#import "Options.h"

@implementation FormViewController {
    UIScrollView *_scroll;
    UILabel *_summary;
    UITextField *_field;
    UITextView *_notes;
    UISwitch *_switch;
    UISlider *_slider;
    UISegmentedControl *_segments;
    UIStepper *_stepper;
    UIPickerView *_picker;
    UIDatePicker *_date;
    UIView *_badge;
    UISelectionFeedbackGenerator *_haptics;
    NSTimer *_timer;
    NSInteger _ticks;
    NSArray *_fruits;
}

static UILabel *caption(NSString *text) {
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [label setText:text];
    [label setFont:[UIFont preferredFontForTextStyle:UIFontTextStyleCaption1]];
    [label setAdjustsFontForContentSizeCategory:YES];
    [label setTextColor:[UIColor secondaryLabelColor]];
    return label;
}

- (void)loadView {
    UIView *root = [[UIView alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
    [root setBackgroundColor:[UIColor systemBackgroundColor]];
    _scroll = [[UIScrollView alloc] initWithFrame:[root bounds]];
    [_scroll setTranslatesAutoresizingMaskIntoConstraints:NO];
    [_scroll setKeyboardDismissMode:UIScrollViewKeyboardDismissModeInteractive];
    [_scroll setAlwaysBounceVertical:YES];
    [root addSubview:_scroll];

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[]];
    [stack setAxis:UILayoutConstraintAxisVertical];
    [stack setSpacing:10];
    [stack setTranslatesAutoresizingMaskIntoConstraints:NO];
    [_scroll addSubview:stack];

    _summary = [[UILabel alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_summary setFont:[UIFont preferredFontForTextStyle:UIFontTextStyleHeadline]];
    [_summary setAdjustsFontForContentSizeCategory:YES];
    [_summary setNumberOfLines:0];
    [stack addArrangedSubview:_summary];

    [stack addArrangedSubview:caption(@"Name")];
    _field = [[UITextField alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_field setPlaceholder:@"Type here"];
    [_field setBorderStyle:UITextBorderStyleRoundedRect];
    [_field setDelegate:self];
    [_field addTarget:self action:@selector(textChanged) forControlEvents:UIControlEventEditingChanged];
    [stack addArrangedSubview:_field];

    _notes = [[UITextView alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_notes setText:@"Notes: a multi-line UITextView."];
    [_notes setFont:[UIFont preferredFontForTextStyle:UIFontTextStyleBody]];
    [[_notes layer] setCornerRadius:8];
    [_notes setBackgroundColor:[UIColor secondarySystemBackgroundColor]];
    [stack addArrangedSubview:_notes];

    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[]];
    [row setSpacing:12];
    [row setAlignment:UIStackViewAlignmentCenter];
    _switch = [[UISwitch alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    _stepper = [[UIStepper alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_stepper setMaximumValue:10];
    [row addArrangedSubview:_switch];
    [row addArrangedSubview:_stepper];
    _badge = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_badge setBackgroundColor:[UIColor systemOrangeColor]];
    [[_badge layer] setCornerRadius:12];
    [_badge setAlpha:0.2];
    [row addArrangedSubview:_badge];
    [stack addArrangedSubview:row];

    _slider = [[UISlider alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_slider setMinimumValue:0];
    [_slider setMaximumValue:1];
    [stack addArrangedSubview:_slider];

    _segments = [[UISegmentedControl alloc] initWithItems:@[ @"One", @"Two", @"Three" ]];
    [_segments setSelectedSegmentIndex:0];
    [stack addArrangedSubview:_segments];

    _fruits = @[ @"Apples", @"Pears", @"Plums", @"Cherries" ];
    _picker = [[UIPickerView alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_picker setDataSource:self];
    [_picker setDelegate:self];
    [stack addArrangedSubview:_picker];

    _date = [[UIDatePicker alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    [_date setDatePickerMode:UIDatePickerModeDate];
    [_date setPreferredDatePickerStyle:UIDatePickerStyleCompact];
    [stack addArrangedSubview:_date];

    UIButton *alertButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [alertButton setTitle:@"Show alert" forState:UIControlStateNormal];
    [alertButton addTarget:self action:@selector(showAlert) forControlEvents:UIControlEventTouchUpInside];
    UIButton *sheetButton = [UIButton buttonWithType:UIButtonTypeSystem];
    [sheetButton setTitle:@"Show actions" forState:UIControlStateNormal];
    [sheetButton addTarget:self action:@selector(showSheet:) forControlEvents:UIControlEventTouchUpInside];
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:@[ alertButton, sheetButton ]];
    [buttons setSpacing:20];
    [stack addArrangedSubview:buttons];

    for (UIControl *control in @[ _switch, _slider, _segments, _stepper, _date ])
        [control addTarget:self action:@selector(valueChanged) forControlEvents:UIControlEventValueChanged];

    UILayoutGuide *safe = [root safeAreaLayoutGuide];
    UILayoutGuide *content = [_scroll contentLayoutGuide];
    [NSLayoutConstraint activateConstraints:@[
        [[_scroll topAnchor] constraintEqualToAnchor:[root topAnchor]],
        [[_scroll bottomAnchor] constraintEqualToAnchor:[root bottomAnchor]],
        [[_scroll leadingAnchor] constraintEqualToAnchor:[safe leadingAnchor]],
        [[_scroll trailingAnchor] constraintEqualToAnchor:[safe trailingAnchor]],
        [[stack topAnchor] constraintEqualToAnchor:[content topAnchor] constant:16],
        [[stack bottomAnchor] constraintEqualToAnchor:[content bottomAnchor] constant:-16],
        [[stack leadingAnchor] constraintEqualToAnchor:[content leadingAnchor] constant:16],
        [[stack trailingAnchor] constraintEqualToAnchor:[content trailingAnchor] constant:-16],
        [[stack widthAnchor] constraintEqualToAnchor:[[_scroll frameLayoutGuide] widthAnchor] constant:-32],
        [[_notes heightAnchor] constraintEqualToConstant:70],
        [[_picker heightAnchor] constraintEqualToConstant:120],
        [[_badge widthAnchor] constraintEqualToConstant:24],
        [[_badge heightAnchor] constraintEqualToConstant:24],
    ]];
    [self setView:root];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setTitle:@"Form"];
    _haptics = [[UISelectionFeedbackGenerator alloc] init];

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserver:self selector:@selector(keyboardWillShow:) name:UIKeyboardWillShowNotification object:nil];
    [center addObserver:self selector:@selector(keyboardWillHide:) name:UIKeyboardWillHideNotification object:nil];

    marker_add("dynamic-type=%s", [UIFont preferredFontForTextStyle:UIFontTextStyleBody] ? "ok" : "missing");
    if (@available(iOS 16.0, *)) {
        UIImage *symbol = [UIImage systemImageNamed:@"speaker.wave.3" variableValue:0.5 withConfiguration:nil];
        marker_add("available16=yes symbol=%s", symbol ? "ok" : "missing");
    } else {
        marker_add("available16=no");
    }

    // Drive every control through its target-action path, as a tap would.
    [_field setText:@"hello"];
    [_field sendActionsForControlEvents:UIControlEventEditingChanged];
    [_switch setOn:YES animated:NO];
    [_slider setValue:0.75f animated:NO];
    [_segments setSelectedSegmentIndex:2];
    [_stepper setValue:3];
    [_picker selectRow:2 inComponent:0 animated:NO];
    [_date setDate:[NSDate dateWithTimeIntervalSince1970:86400 * 365] animated:NO];
    [_switch sendActionsForControlEvents:UIControlEventValueChanged];

    __weak FormViewController *weakSelf = self;
    _timer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                             repeats:YES
                                               block:^(NSTimer *timer) {
                                                   [weakSelf tick];
                                               }];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    UIUserInterfaceStyle style = [[self traitCollection] userInterfaceStyle];
    marker_add("style=%s", style == UIUserInterfaceStyleDark ? "dark" : "light");
    [UIView animateWithDuration:0.6
        animations:^{
            [self->_badge setAlpha:1.0];
        }
        completion:^(BOOL finished) {
            marker_add("animation=%s", finished ? "done" : "interrupted");
        }];
    if ([Options showAlert])
        [self showAlert];
}

- (void)tick {
    _ticks += 1;
    if (_ticks == 3) {
        marker_add("timer=3");
        [_timer invalidate];
    }
}

- (void)textChanged {
    marker_add("text=%s", [[_field text] UTF8String]);
}

- (BOOL)textFieldShouldReturn:(UITextField *)textField {
    [textField resignFirstResponder];
    return NO;
}

- (void)keyboardWillShow:(NSNotification *)note {
    NSValue *frame = [note userInfo][UIKeyboardFrameEndUserInfoKey];
    CGRect keyboard = [frame CGRectValue];
    [_scroll setContentInset:UIEdgeInsetsMake(0, 0, keyboard.size.height, 0)];
    marker_add("keyboard=shown");
}

- (void)keyboardWillHide:(NSNotification *)note {
    [_scroll setContentInset:UIEdgeInsetsMake(0, 0, 0, 0)];
}

- (void)valueChanged {
    [_haptics selectionChanged];
    NSInteger fruit = [_picker selectedRowInComponent:0];
    NSString *text = [NSString stringWithFormat:@"%@ · %.2f · %@ · %.0f · %@",
                                                [_switch isOn] ? @"on" : @"off", [_slider value],
                                                @[ @"One", @"Two", @"Three" ][(NSUInteger)[_segments selectedSegmentIndex]],
                                                [_stepper value], _fruits[(NSUInteger)fruit]];
    [_summary setText:text];
    marker_add("controls=switch:%d slider:%.2f segment:%ld stepper:%.0f picker:%ld date:%.0f", [_switch isOn] ? 1 : 0,
               [_slider value], (long)[_segments selectedSegmentIndex], [_stepper value], (long)fruit,
               [[_date date] timeIntervalSince1970]);
}

- (void)showAlert {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Built without Xcode"
                                                                   message:@"UIAlertController from the mini-SDK."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK"
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction *action) {
                                                marker_add("alert=ok");
                                            }]];
    [self presentViewController:alert
                       animated:YES
                     completion:^{
                         marker_add("alert=shown");
                     }];
}

- (void)showSheet:(UIButton *)sender {
    UIAlertController *sheet = [UIAlertController alertControllerWithTitle:nil
                                                                   message:nil
                                                            preferredStyle:UIAlertControllerStyleActionSheet];
    [sheet addAction:[UIAlertAction actionWithTitle:@"Reset" style:UIAlertActionStyleDestructive handler:nil]];
    [sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    UIPopoverPresentationController *popover = [sheet popoverPresentationController];
    if (popover) {
        [popover setSourceView:sender];
        [popover setSourceRect:[sender bounds]];
    }
    [self presentViewController:sheet animated:YES completion:nil];
}

- (NSInteger)numberOfComponentsInPickerView:(UIPickerView *)pickerView {
    return 1;
}

- (NSInteger)pickerView:(UIPickerView *)pickerView numberOfRowsInComponent:(NSInteger)component {
    return (NSInteger)[_fruits count];
}

- (NSString *)pickerView:(UIPickerView *)pickerView titleForRow:(NSInteger)row forComponent:(NSInteger)component {
    return _fruits[(NSUInteger)row];
}

- (void)pickerView:(UIPickerView *)pickerView didSelectRow:(NSInteger)row inComponent:(NSInteger)component {
    [self valueChanged];
}

@end
