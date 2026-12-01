#import <UIKit/UIKit.h>

// Row to open at launch, from the "-open-row N" argument; -1 opens none.
extern NSInteger gOpenRow;

@interface AppDelegate : UIResponder
@property (nonatomic, strong) UIWindow *window;
@end
