// Game: a paddle-and-ball loop with CADisplayLink, drawing in drawRect:,
// pan and tap gesture recognizers and an NSTimer that records how many
// frames ran in the first three seconds (Documents/launch.txt, for CI).
#import "GameView.h"
#include <stdio.h>
#include <stdlib.h>

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate {
    GameView *_game;
    CFTimeInterval _started;
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    CGRect bounds = [[UIScreen mainScreen] bounds];
    _game = [[GameView alloc] initWithFrame:bounds];
    UIViewController *controller = [[UIViewController alloc] init];
    [controller setView:_game];
    self.window = [[UIWindow alloc] initWithFrame:bounds];
    [self.window setRootViewController:controller];
    [self.window makeKeyAndVisible];
    [_game start];
    _started = CACurrentMediaTime();
    GameView *game = _game;
    CFTimeInterval started = _started;
    [NSTimer scheduledTimerWithTimeInterval:3.0
                                    repeats:NO
                                      block:^(NSTimer *timer) {
                                          const char *home = getenv("HOME");
                                          char path[1024];
                                          if (!home)
                                              return;
                                          snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
                                          FILE *file = fopen(path, "w");
                                          if (!file)
                                              return;
                                          fprintf(file, "frames=%ld seconds=%.1f bounces=%ld\n", (long)[game frames],
                                                  CACurrentMediaTime() - started, (long)[game bounces]);
                                          fclose(file);
                                      }];
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
