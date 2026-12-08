// termios dialog: native alerts for confirmation, text input and choices, and
// sheets for a date, a time, several choices (checkbox) and a number (counter).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

// The title of every guest dialog; Termios never asks for permissions under it.
#define DIALOG_TITLE @"A Linux program asks"
// OK in a sheet becomes enabled this long after the sheet appears, so a tap
// meant for what was there before does not answer it.
#define DIALOG_OK_DELAY 0.6
#define DIALOG_CHECKBOX_MAX 100

static void dialog_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s confirm [-T SECONDS] MESSAGE...\n"
            "       %s input [-T SECONDS] [-d DEFAULT] MESSAGE...\n"
            "       %s choose [-T SECONDS] MESSAGE OPTION...\n"
            "       %s checkbox [-T SECONDS] MESSAGE OPTION...\n"
            "       %s date [-T SECONDS] [-d YYYY-MM-DD] MESSAGE...\n"
            "       %s time [-T SECONDS] [-d HH:MM] MESSAGE...\n"
            "       %s counter [-T SECONDS] [-r MIN,MAX] [-d START] MESSAGE...\n",
            name, name, name, name, name, name, name);
}

// A sheet with the fixed title, the program's message and one control, and
// Cancel and OK. It cannot be swiped away; Cancel answers no.
@interface TermiosDialogSheet : UIViewController
@property (copy) NSString *message;
@property UIView *control;
@property (copy) void (^answered)(BOOL ok);
@property UIBarButtonItem *okItem;
@end

@implementation TermiosDialogSheet

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    self.title = DIALOG_TITLE;
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
            initWithBarButtonSystemItem:UIBarButtonSystemItemCancel target:self action:@selector(cancel)];
    self.okItem = [[UIBarButtonItem alloc] initWithTitle:@"OK" style:UIBarButtonItemStyleDone target:self
                                                  action:@selector(accept)];
    self.okItem.enabled = NO;
    self.navigationItem.rightBarButtonItem = self.okItem;

    UILabel *label = [UILabel new];
    label.numberOfLines = 0;
    label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    label.adjustsFontForContentSizeCategory = YES;
    label.text = self.message;
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[label, self.control]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 20;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    UIScrollView *scroll = [UIScrollView new];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = YES;
    [scroll addSubview:stack];
    [self.view addSubview:scroll];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [scroll.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [scroll.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
        [scroll.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [scroll.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor constant:20],
        [stack.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor constant:-20],
        [stack.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor constant:20],
        [stack.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor constant:-20],
    ]];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    UIBarButtonItem *ok = self.okItem;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (DIALOG_OK_DELAY * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        ok.enabled = YES;
    });
}

- (void)answer:(BOOL)ok {
    void (^answered)(BOOL) = self.answered;
    self.answered = nil;
    if (answered != nil)
        answered(ok);
}

- (void)cancel {
    [self answer:NO];
}

- (void)accept {
    if (self.okItem.enabled)
        [self answer:YES];
}

@end

// A number between minimum and maximum, with - and + buttons that repeat
// while held.
@interface TermiosCounterView : UIStackView
@property UIStepper *stepper;
@property UILabel *value;
@end

@implementation TermiosCounterView

- (instancetype)initWithMinimum:(long)minimum maximum:(long)maximum start:(long)start {
    self = [super initWithFrame:CGRectZero];
    if (self == nil)
        return nil;
    self.axis = UILayoutConstraintAxisHorizontal;
    self.spacing = 20;
    self.alignment = UIStackViewAlignmentCenter;
    _value = [UILabel new];
    _value.font = [UIFont monospacedDigitSystemFontOfSize:34 weight:UIFontWeightSemibold];
    _value.textAlignment = NSTextAlignmentCenter;
    _stepper = [UIStepper new];
    _stepper.minimumValue = minimum;
    _stepper.maximumValue = maximum;
    _stepper.stepValue = 1;
    _stepper.autorepeat = YES;
    _stepper.value = start;
    [_stepper addTarget:self action:@selector(changed) forControlEvents:UIControlEventValueChanged];
    [self addArrangedSubview:_value];
    [self addArrangedSubview:_stepper];
    [self changed];
    return self;
}

- (void)changed {
    self.value.text = [NSString stringWithFormat:@"%ld", (long) self.stepper.value];
}

@end

// The rows of a checkbox dialog: a switch for each option.
static UIView *checkbox_rows(NSArray<NSString *> *options, NSMutableArray<UISwitch *> *switches) {
    UIStackView *rows = [UIStackView new];
    rows.axis = UILayoutConstraintAxisVertical;
    rows.spacing = 12;
    for (NSString *option in options) {
        UILabel *label = [UILabel new];
        label.numberOfLines = 0;
        label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
        label.adjustsFontForContentSizeCategory = YES;
        label.text = guest_clean_text(option, true, 100);
        UISwitch *toggle = [UISwitch new];
        toggle.accessibilityLabel = label.text;
        [toggle setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
        UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[label, toggle]];
        row.axis = UILayoutConstraintAxisHorizontal;
        row.spacing = 12;
        row.alignment = UIStackViewAlignmentCenter;
        [rows addArrangedSubview:row];
        [switches addObject:toggle];
    }
    return rows;
}

enum dialog_kind { KIND_CONFIRM, KIND_INPUT, KIND_CHOOSE, KIND_CHECKBOX, KIND_DATE, KIND_TIME, KIND_COUNTER };

static int kind_named(const char *word) {
    static const char *const names[] = {"confirm", "input", "choose", "checkbox", "date", "time", "counter"};
    for (int i = 0; i < (int) (sizeof(names) / sizeof(names[0])); i++) {
        if (strcmp(word, names[i]) == 0)
            return i;
    }
    return -1;
}

// The alert kinds: confirm, input, choose.
static UIViewController *alert_for(enum dialog_kind kind, NSString *message, NSArray<NSString *> *options,
        NSString *defaultText, void (^finish)(int), void (^answer)(NSString *)) {
    // A fixed title marks the alert as coming from a guest program; the
    // guest's text goes in the body, shortened and without control or
    // bidirectional formatting characters.
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:DIALOG_TITLE
                                                                   message:guest_clean_text(message, true, 500)
                                                            preferredStyle:UIAlertControllerStyleAlert];
    if (kind == KIND_CONFIRM) {
        [alert addAction:[UIAlertAction actionWithTitle:@"No" style:UIAlertActionStyleCancel
                                                handler:^(UIAlertAction *action) { finish(1); }]];
        // No preferred action: Return must not answer Yes.
        [alert addAction:[UIAlertAction actionWithTitle:@"Yes" style:UIAlertActionStyleDefault
                                                handler:^(UIAlertAction *action) { finish(0); }]];
    } else if (kind == KIND_INPUT) {
        [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
            field.text = defaultText;
        }];
        __weak UIAlertController *weakAlert = alert;
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                handler:^(UIAlertAction *action) { finish(1); }]];
        UIAlertAction *ok = [UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault
                                                   handler:^(UIAlertAction *action) {
            answer(weakAlert.textFields.firstObject.text ?: @"");
            finish(0);
        }];
        [alert addAction:ok];
        alert.preferredAction = ok;
    } else {
        for (NSString *option in options) {
            [alert addAction:[UIAlertAction actionWithTitle:guest_clean_text(option, true, 100)
                                                      style:UIAlertActionStyleDefault
                                                    handler:^(UIAlertAction *action) {
                answer(option);
                finish(0);
            }]];
        }
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                handler:^(UIAlertAction *action) { finish(1); }]];
    }
    return alert;
}

struct dialog_values {
    long minimum, maximum, start; // counter
};

// Dates given and printed are Gregorian whatever calendar the phone uses
// (the picker still shows the phone's), in the phone's time zone. The printed
// numbers are formatted with %ld, which no locale changes.
static NSCalendar *dialog_calendar(void) {
    return [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
}

// The sheet kinds: checkbox, date, time, counter. answer receives the text to
// print when OK is tapped.
static UIViewController *sheet_for(enum dialog_kind kind, NSString *message, NSArray<NSString *> *options,
        struct dialog_values values, NSDateComponents *initialParts, UIViewController *presenter, void (^finish)(int),
        void (^answer)(NSString *)) {
    TermiosDialogSheet *sheet = [TermiosDialogSheet new];
    sheet.message = guest_clean_text(message, true, 500);
    NSMutableArray<UISwitch *> *switches = [NSMutableArray array];
    UIDatePicker *picker = nil;
    TermiosCounterView *counter = nil;
    if (kind == KIND_CHECKBOX) {
        sheet.control = checkbox_rows(options, switches);
    } else if (kind == KIND_COUNTER) {
        counter = [[TermiosCounterView alloc] initWithMinimum:values.minimum maximum:values.maximum
                                                        start:values.start];
        sheet.control = counter;
    } else {
        picker = [UIDatePicker new];
        picker.datePickerMode = kind == KIND_DATE ? UIDatePickerModeDate : UIDatePickerModeTime;
        picker.preferredDatePickerStyle = kind == KIND_DATE ? UIDatePickerStyleInline : UIDatePickerStyleWheels;
        NSDate *initial = initialParts != nil ? [dialog_calendar() dateFromComponents:initialParts] : nil;
        if (initial != nil)
            picker.date = initial;
        sheet.control = picker;
    }
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:sheet];
    navigation.modalPresentationStyle = UIModalPresentationFormSheet;
    navigation.modalInPresentation = YES;
    __weak UINavigationController *weakNavigation = navigation;
    sheet.answered = ^(BOOL ok) {
        if (ok) {
            NSString *text;
            if (kind == KIND_CHECKBOX) {
                NSMutableString *chosen = [NSMutableString string];
                for (NSUInteger i = 0; i < switches.count; i++) {
                    if (switches[i].on)
                        [chosen appendFormat:@"%@\n", options[i]];
                }
                text = chosen;
            } else if (kind == KIND_COUNTER) {
                text = [NSString stringWithFormat:@"%ld\n", (long) counter.stepper.value];
            } else {
                NSDateComponents *parts = [dialog_calendar()
                        components:NSCalendarUnitYear | NSCalendarUnitMonth | NSCalendarUnitDay |
                                NSCalendarUnitHour | NSCalendarUnitMinute fromDate:picker.date];
                text = kind == KIND_DATE ?
                        [NSString stringWithFormat:@"%04ld-%02ld-%02ld\n", (long) parts.year, (long) parts.month,
                                (long) parts.day] :
                        [NSString stringWithFormat:@"%02ld:%02ld\n", (long) parts.hour, (long) parts.minute];
            }
            answer(text);
        }
        UIViewController *presenting = weakNavigation.presentingViewController;
        if (presenting == nil)
            finish(ok ? 0 : 1);
        else
            [presenting dismissViewControllerAnimated:YES completion:^{ finish(ok ? 0 : 1); }];
    };
    [presenter presentViewController:navigation animated:YES completion:nil];
    return navigation;
}

int guest_dialog_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dialog_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Shows a native alert or sheet. confirm exits 0 for yes; the others print the\n"
                "answer (checkbox: the chosen options, one per line; date YYYY-MM-DD; time HH:MM).\n"
                "Exit 1 for no or cancel, 3 when Termios is not in the foreground, 4 on timeout\n"
                "(default %d s), 6 when another command is showing a sheet or alert.\n", GUEST_UI_DEFAULT_TIMEOUT);
        return 0;
    }
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    __block const char *initial = NULL, *range = NULL;
    char *words[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:d:r:", ^bool(char option, const char *value) {
        if (option == 'd')
            initial = value;
        else if (option == 'r')
            range = value;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, words);
    int found = count > 0 ? kind_named(words[0]) : -1;
    enum dialog_kind kind = (enum dialog_kind) found;
    bool listed = kind == KIND_CHOOSE || kind == KIND_CHECKBOX;
    struct dialog_values values = {.minimum = 0, .maximum = 100, .start = 50};
    NSDateComponents *initialParts = nil;
    bool valid = found >= 0 && count >= 2 && !(listed && count < 3) &&
            (initial == NULL || kind == KIND_INPUT || kind == KIND_DATE || kind == KIND_TIME || kind == KIND_COUNTER) &&
            (range == NULL || kind == KIND_COUNTER) && !(kind == KIND_CHECKBOX && count - 2 > DIALOG_CHECKBOX_MAX);
    if (valid && kind == KIND_COUNTER) {
        if (range != NULL)
            valid = guest_dialog_parse_range(range, &values.minimum, &values.maximum);
        if (valid && initial != NULL)
            valid = guest_dialog_parse_integer(initial, &values.start) && values.start >= values.minimum &&
                    values.start <= values.maximum;
        else if (valid)
            values.start = values.minimum + (values.maximum - values.minimum) / 2;
    } else if (valid && initial != NULL && (kind == KIND_DATE || kind == KIND_TIME)) {
        int a, b, c = 0;
        valid = kind == KIND_DATE ? guest_dialog_parse_date(initial, &a, &b, &c) :
                guest_dialog_parse_time(initial, &a, &b);
        if (valid) {
            NSDateComponents *parts = [NSDateComponents new];
            if (kind == KIND_DATE) {
                parts.year = a;
                parts.month = b;
                parts.day = c;
                parts.hour = 12;
            } else {
                NSDateComponents *today = [dialog_calendar()
                        components:NSCalendarUnitYear | NSCalendarUnitMonth | NSCalendarUnitDay fromDate:[NSDate date]];
                parts.year = today.year;
                parts.month = today.month;
                parts.day = today.day;
                parts.hour = a;
                parts.minute = b;
            }
            initialParts = parts;
        }
    }
    if (!valid) {
        dialog_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int denied = guest_policy_dialog_begin(stderr_fd, name);
    if (denied)
        return denied;
    @autoreleasepool {
        NSString *message;
        NSMutableArray<NSString *> *options = [NSMutableArray array];
        if (listed) {
            message = guest_string(words[1]);
            for (int i = 2; i < count; i++)
                [options addObject:guest_string(words[i])];
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            for (int i = 1; i < count; i++)
                [parts addObject:guest_string(words[i])];
            message = [parts componentsJoinedByString:@" "];
        }
        NSString *defaultText = initial != NULL && kind == KIND_INPUT ? guest_string(initial) : nil;
        // Set on the main thread before finish, read after guest_run_ui.
        __block NSString *answer = nil;
        void (^answered)(NSString *) = ^(NSString *text) {
            answer = text;
        };
        int status = guest_run_ui(timeout, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            if (kind == KIND_CONFIRM || kind == KIND_INPUT || kind == KIND_CHOOSE) {
                UIViewController *alert = alert_for(kind, message, options, defaultText, finish, answered);
                [presenter presentViewController:alert animated:YES completion:nil];
                return alert;
            }
            return sheet_for(kind, message, options, values, initialParts, presenter, finish, answered);
        }, NULL);
        guest_policy_dialog_end((status == 1 && kind != KIND_CONFIRM) || status == GUEST_EXIT_TIMEOUT);
        if (status == 0 && answer != nil) {
            if (kind == KIND_INPUT || kind == KIND_CHOOSE)
                guest_printf(stdout_fd, "%s\n", answer.UTF8String);
            else
                guest_printf(stdout_fd, "%s", answer.UTF8String);
        }
        return status;
    }
}

#endif
