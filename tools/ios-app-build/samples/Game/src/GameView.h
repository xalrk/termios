// A canvas-style game: CADisplayLink drives a fixed update and a redraw in
// drawRect: with UIBezierPath. Drag to move the paddle, tap to pause.
#import <UIKit/UIKit.h>

@interface GameView : UIView
@property (nonatomic, readonly) NSInteger frames;
@property (nonatomic, readonly) NSInteger bounces;
- (void)start;
@end
