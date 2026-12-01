// UIKit front end for the C++ logic in shapes.cpp. The report is shown in a
// label and written to Documents/launch.txt for the CI job to read back.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

#include "shapes.h"

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    char report[256];
    int status = shapes_report(report, sizeof report);

    const char *home = getenv("HOME");
    if (home) {
        char path[1024];
        snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
        FILE *file = fopen(path, "w");
        if (file) {
            fprintf(file, "status=%d\nreport=%s\n", status, report);
            fclose(file);
        }
    }

    CGRect bounds = [[UIScreen mainScreen] bounds];
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(24, 0, bounds.size.width - 48, bounds.size.height)];
    [label setText:[NSString stringWithFormat:@"C++ says:\n%s\n\nchecks %s", report, status == 0 ? "passed" : "FAILED"]];
    [label setTextAlignment:NSTextAlignmentCenter];
    [label setNumberOfLines:0];
    [label setTextColor:[UIColor labelColor]];

    UIViewController *controller = [[UIViewController alloc] init];
    UIView *root = [[UIView alloc] initWithFrame:bounds];
    [root setBackgroundColor:[UIColor systemBackgroundColor]];
    [root addSubview:label];
    [controller setView:root];

    self.window = [[UIWindow alloc] initWithFrame:bounds];
    [self.window setRootViewController:controller];
    [self.window makeKeyAndVisible];
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
