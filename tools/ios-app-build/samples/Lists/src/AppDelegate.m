#import "AppDelegate.h"
#import "ListViewController.h"
#import "Marker.h"

NSInteger gOpenRow = -1;
NSInteger gAutoTaps = 0;

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSInteger launches = [defaults integerForKey:@"launches"] + 1;
    [defaults setInteger:launches forKey:@"launches"];
    marker_start();
    marker_add("launches=%ld", (long)launches);

    ListViewController *list = [[ListViewController alloc] init];
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:list];
    self.window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
    [self.window setRootViewController:navigation];
    [self.window makeKeyAndVisible];
    if (gOpenRow >= 0)
        [list openRow:gOpenRow animated:NO];
    return YES;
}

@end
