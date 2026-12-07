// The screen shown instead of a terminal when the Linux file system could not
// be prepared at launch (Roots.startupFailure): what failed, and Try Again,
// which removes what the failed attempt left and unpacks the Linux system
// once more. Linux boots at launch, so after a successful retry the screen
// asks for the app to be opened again, as recovery mode's Exit does.

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface RootSetupViewController : UIViewController
@end

NS_ASSUME_NONNULL_END
