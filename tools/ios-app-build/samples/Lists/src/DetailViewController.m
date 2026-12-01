#import "DetailViewController.h"
#import "AppDelegate.h"
#import "Drawing.h"
#import "Marker.h"

@implementation DetailViewController {
    NSInteger _row;
    UILabel *_countLabel;
    UIButton *_button;
}

- (instancetype)initWithRow:(NSInteger)row {
    self = [super init];
    if (self) {
        _row = row;
    }
    return self;
}

- (NSString *)tapsKey {
    return [NSString stringWithFormat:@"taps-%ld", (long)_row];
}

- (void)loadView {
    CGRect bounds = [[UIScreen mainScreen] bounds];
    CGFloat width = bounds.size.width;
    UIView *root = [[UIView alloc] initWithFrame:bounds];
    [root setBackgroundColor:[UIColor systemBackgroundColor]];

    UIImage *badge = DrawBadge(_row, 160);
    UIImageView *imageView = [[UIImageView alloc] initWithImage:badge];
    [imageView setFrame:CGRectMake((width - 160) / 2, 140, 160, 160)];
    [root addSubview:imageView];

    _countLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, 320, width - 40, 40)];
    [_countLabel setTextAlignment:NSTextAlignmentCenter];
    [_countLabel setFont:[UIFont systemFontOfSize:20]];
    [root addSubview:_countLabel];

    _button = [UIButton buttonWithType:UIButtonTypeSystem];
    [_button setTitle:@"Tap to count" forState:UIControlStateNormal];
    [_button setFrame:CGRectMake((width - 200) / 2, 370, 200, 44)];
    [_button addTarget:self action:@selector(countTap) forControlEvents:UIControlEventTouchUpInside];
    [root addSubview:_button];

    [self setView:root];
    CGSize size = [badge size];
    marker_add("detail=%ld badge=%.0fx%.0f", (long)_row + 1, size.width, size.height);
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setTitle:[NSString stringWithFormat:@"Item %ld", (long)_row + 1]];
    [self showCount];
    // The same path as a finger tap: UIControl dispatches to the target-action pair.
    for (NSInteger i = 0; i < gAutoTaps; i++)
        [_button sendActionsForControlEvents:UIControlEventTouchUpInside];
}

- (void)showCount {
    NSInteger taps = [[NSUserDefaults standardUserDefaults] integerForKey:[self tapsKey]];
    [_countLabel setText:[NSString stringWithFormat:@"%ld taps", (long)taps]];
}

- (void)countTap {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSInteger taps = [defaults integerForKey:[self tapsKey]] + 1;
    [defaults setInteger:taps forKey:[self tapsKey]];
    [self showCount];
    marker_add("taps=%ld", (long)taps);
}

@end
