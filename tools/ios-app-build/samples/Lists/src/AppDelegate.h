#import <UIKit/UIKit.h>

// Row to open at launch, from the "-open-row N" argument; -1 opens none.
extern NSInteger gOpenRow;
// Button taps to send on the detail screen, from the "-tap N" argument.
extern NSInteger gAutoTaps;

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end
