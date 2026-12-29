#import <UIKit/UIKit.h>

@interface ListViewController : UIViewController <UITableViewDataSource, UITableViewDelegate>
- (void)openRow:(NSInteger)row animated:(BOOL)animated;
@end
