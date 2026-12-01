// A one-screen UIKit app built without Xcode: a window, a view controller and
// a label. On launch it writes the label text to Documents/launch.txt, which
// the CI job reads back from the simulator's app container.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

static void write_marker(NSString *text) {
    const char *home = getenv("HOME");
    if (!home)
        return;
    char path[1024];
    snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
    FILE *file = fopen(path, "w");
    if (!file)
        return;
    fprintf(file, "label=%s\n", [text UTF8String]);
    fclose(file);
}

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    CGRect bounds = [[UIScreen mainScreen] bounds];
    UILabel *label = [[UILabel alloc] initWithFrame:bounds];
    [label setText:@"Hello from Termios\nclang + ld64.lld, no Xcode"];
    [label setTextAlignment:NSTextAlignmentCenter];
    [label setNumberOfLines:0];
    [label setTextColor:[UIColor labelColor]];
    [label setBackgroundColor:[UIColor systemBackgroundColor]];

    UIViewController *controller = [[UIViewController alloc] init];
    [controller setView:label];

    self.window = [[UIWindow alloc] initWithFrame:bounds];
    [self.window setRootViewController:controller];
    [self.window makeKeyAndVisible];
    write_marker([label text]);
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
