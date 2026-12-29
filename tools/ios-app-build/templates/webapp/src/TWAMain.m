// Entry point and application delegate of the web-app wrapper.
#import "TWAViewController.h"
#include <stdio.h>
#include <stdlib.h>

@interface TWAAppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end

@implementation TWAAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    if ([[[NSProcessInfo processInfo] arguments] containsObject:@"-webapp-test"]) {
        // Start a fresh launch record for the CI check.
        const char *home = getenv("HOME");
        char path[1024];
        if (home) {
            snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
            FILE *file = fopen(path, "w");
            if (file)
                fclose(file);
        }
    }
    self.window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
    [self.window setRootViewController:[[TWAViewController alloc] init]];
    [self.window makeKeyAndVisible];
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([TWAAppDelegate class]));
    }
}
