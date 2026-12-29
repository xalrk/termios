/*
 * ios-app-build mini-SDK: hand-written declarations for a subset of Core
 * Animation (QuartzCore). Written from public API names and signatures; no
 * text from Apple's SDK. See minisdk/types.h for the annotations.
 */
#ifndef MINISDK_QUARTZCORE_H
#define MINISDK_QUARTZCORE_H

#import <Foundation/Foundation.h>

MINISDK_CLASS(QuartzCore, 2.0)
@interface CALayer : NSObject
- (void)setCornerRadius:(CGFloat)radius;
- (void)setMasksToBounds:(BOOL)masks;
- (void)setBorderWidth:(CGFloat)width;
@end

MINISDK_CLASS(QuartzCore, 3.1)
@interface CADisplayLink : NSObject
+ (CADisplayLink *)displayLinkWithTarget:(id)target selector:(SEL)selector;
- (void)addToRunLoop:(NSRunLoop *)runLoop forMode:(NSString *)mode;
- (void)invalidate;
- (CFTimeInterval)timestamp;
- (CFTimeInterval)duration;
- (CFTimeInterval)targetTimestamp MINISDK_IOS(10.0);
- (void)setPreferredFramesPerSecond:(NSInteger)fps MINISDK_IOS(10.0);
@end

MINISDK_BEGIN_C
MINISDK_FUNC(QuartzCore, 2.0) CFTimeInterval CACurrentMediaTime(void);
MINISDK_END_C

#endif
