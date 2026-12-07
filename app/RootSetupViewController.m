// See RootSetupViewController.h.

#import "RootSetupViewController.h"
#import "Roots.h"
#import "KeptWidgets.h"

@interface RootSetupViewController ()
@property UILabel *message;
@property UIButton *button;
@property UIActivityIndicatorView *spinner;
@property BOOL ready;
@end

@implementation RootSetupViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    self.navigationItem.title = @"Linux Could Not Be Set Up";

    self.message = [UILabel new];
    self.message.numberOfLines = 0;
    self.message.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    self.message.adjustsFontForContentSizeCategory = YES;
    self.message.textColor = UIColor.labelColor;

    self.button = [UIButton buttonWithType:UIButtonTypeSystem];
    self.button.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleHeadline];
    self.button.titleLabel.adjustsFontForContentSizeCategory = YES;
    [self.button addTarget:self action:@selector(buttonTapped) forControlEvents:UIControlEventTouchUpInside];

    self.spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
    self.spinner.hidesWhenStopped = YES;

    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[self.message, self.button, self.spinner]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.alignment = UIStackViewAlignmentLeading;
    stack.spacing = 20;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];
    UILayoutGuide *margins = self.view.layoutMarginsGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:margins.leadingAnchor],
        [stack.trailingAnchor constraintEqualToAnchor:margins.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor constant:24],
    ]];
    [self showFailure:Roots.instance.startupFailure];
}

- (void)showFailure:(NSString *)failure {
    self.ready = NO;
    self.message.text = [NSString stringWithFormat:@"%@\n\nTry Again removes what this attempt left and unpacks "
            "the Linux system again. Free space on the device first if it is nearly full.",
            failure ?: @"The Linux file system could not be prepared."];
    [self.button setTitle:@"Try Again" forState:UIControlStateNormal];
    self.button.enabled = YES;
}

- (void)showReady {
    self.ready = YES;
    self.message.text = @"The Linux file system is ready. Linux starts when Termios opens: close Termios and "
            "open it again.";
    [self.button setTitle:@"Close Termios" forState:UIControlStateNormal];
    self.button.enabled = YES;
    UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, self.message);
}

- (void)buttonTapped {
    if (self.ready) {
        kept_widgets_app_will_exit(NO);
        exit(0);
    }
    self.button.enabled = NO;
    self.message.text = @"Unpacking the Linux system…";
    [self.spinner startAnimating];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        BOOL ok = [Roots.instance retryDefaultRoot:&error];
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.spinner stopAnimating];
            if (ok)
                [self showReady];
            else
                [self showFailure:error.localizedDescription];
        });
    });
}

@end
