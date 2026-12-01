#import "DetailViewController.h"
#import "Drawing.h"
#import "Marker.h"

@implementation DetailViewController {
    NSInteger _row;
    UILabel *_countLabel;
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

    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:@"Tap to count" forState:UIControlStateNormal];
    [button setFrame:CGRectMake((width - 200) / 2, 370, 200, 44)];
    [button addTarget:self action:@selector(countTap) forControlEvents:UIControlEventTouchUpInside];
    [root addSubview:button];

    [self setView:root];
    CGSize size = [badge size];
    marker_add("detail=%ld badge=%.0fx%.0f", (long)_row + 1, size.width, size.height);
}

- (void)viewDidLoad {
    [super viewDidLoad];
    [self setTitle:[NSString stringWithFormat:@"Item %ld", (long)_row + 1]];
    [self showCount];
}

- (void)showCount {
    NSInteger taps = [[NSUserDefaults standardUserDefaults] integerForKey:[self tapsKey]];
    [_countLabel setText:[NSString stringWithFormat:@"%ld taps", (long)taps]];
}

- (void)countTap {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    [defaults setInteger:[defaults integerForKey:[self tapsKey]] + 1 forKey:[self tapsKey]];
    [self showCount];
}

@end
