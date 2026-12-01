// Launch arguments used by the CI checks:
//   -tab N         select tab N at launch
//   -alert         show an alert once the form appears
//   -feed-url URL  load the feed from URL (default http://127.0.0.1:8765/feed.json)
#import <UIKit/UIKit.h>

@interface Options : NSObject
+ (NSInteger)tab;
+ (BOOL)showAlert;
+ (NSURL *)feedURL;
@end
