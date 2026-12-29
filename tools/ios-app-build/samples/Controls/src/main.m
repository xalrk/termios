// Controls: a tab bar app with a form of standard controls (text input,
// switch, slider, segmented control, stepper, picker, date picker, alert),
// laid out with a stack view and Auto Layout anchors, and a feed tab that
// loads JSON with NSURLSession into a collection view and keeps a copy in
// the Documents directory.
#import "FeedViewController.h"
#import "FormViewController.h"
#import "Marker.h"
#import "Options.h"

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    marker_start();
    UINavigationController *form = [[UINavigationController alloc] initWithRootViewController:[[FormViewController alloc] init]];
    [form setTabBarItem:[[UITabBarItem alloc] initWithTitle:@"Form" image:[UIImage systemImageNamed:@"slider.horizontal.3"] tag:0]];
    UINavigationController *feed = [[UINavigationController alloc] initWithRootViewController:[[FeedViewController alloc] init]];
    [feed setTabBarItem:[[UITabBarItem alloc] initWithTitle:@"Feed" image:[UIImage systemImageNamed:@"list.bullet"] tag:1]];
    UITabBarController *tabs = [[UITabBarController alloc] init];
    [tabs setViewControllers:@[ form, feed ]];
    [tabs setSelectedIndex:(NSUInteger)[Options tab]];

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification *note) {
                        marker_add("lifecycle=background");
                    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification *note) {
                        marker_add("lifecycle=foreground");
                    }];

    self.window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
    [self.window setRootViewController:tabs];
    [self.window makeKeyAndVisible];
    marker_add("ios=%s", [[[UIDevice currentDevice] systemVersion] UTF8String]);
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
