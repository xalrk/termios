/*
 * ios-app-build mini-SDK: hand-written declarations for a subset of UIKit.
 * Written from public API names and documented constant values; no text from
 * Apple's SDK. Only programmatic UI is covered. Each class named here that code
 * refers to directly (alloc, class methods, subclassing) must be listed under
 * objc-classes in sdk/System/Library/Frameworks/UIKit.framework/UIKit.tbd.
 */
#ifndef MINISDK_UIKIT_H
#define MINISDK_UIKIT_H

#import <Foundation/Foundation.h>

typedef NSInteger NSTextAlignment;
enum { NSTextAlignmentLeft = 0, NSTextAlignmentCenter = 1, NSTextAlignmentRight = 2 };

typedef NSUInteger UIControlState;
enum { UIControlStateNormal = 0 };

typedef NSUInteger UIControlEvents;
enum { UIControlEventTouchUpInside = 1 << 6 };

typedef NSInteger UIButtonType;
enum { UIButtonTypeSystem = 1 };

typedef NSInteger UIViewContentMode;
enum { UIViewContentModeScaleAspectFit = 1, UIViewContentModeCenter = 4 };

typedef NSInteger UIBarButtonSystemItem;
enum { UIBarButtonSystemItemAdd = 4 };

typedef NSInteger UITableViewStyle;
enum { UITableViewStylePlain = 0, UITableViewStyleInsetGrouped = 2 };

typedef NSInteger UITableViewCellAccessoryType;
enum { UITableViewCellAccessoryDisclosureIndicator = 1 };

@interface UIColor : NSObject
+ (UIColor *)colorWithRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (UIColor *)systemBackgroundColor;
+ (UIColor *)labelColor;
+ (UIColor *)secondaryLabelColor;
+ (UIColor *)systemBlueColor;
+ (UIColor *)whiteColor;
- (void)setFill;
- (void)setStroke;
@end

@interface UIFont : NSObject
+ (UIFont *)systemFontOfSize:(CGFloat)size;
+ (UIFont *)boldSystemFontOfSize:(CGFloat)size;
@end

@interface UIImage : NSObject
- (CGSize)size;
@end

@interface UIScreen : NSObject
+ (UIScreen *)mainScreen;
- (CGRect)bounds;
@end

@interface UIResponder : NSObject
@end

@interface UIApplication : UIResponder
@end

@interface UIView : UIResponder
- (instancetype)initWithFrame:(CGRect)frame;
- (CGRect)bounds;
- (CGRect)frame;
- (void)setFrame:(CGRect)frame;
- (void)setBackgroundColor:(UIColor *)color;
- (void)addSubview:(UIView *)view;
@end

@interface UILabel : UIView
- (NSString *)text;
- (void)setText:(NSString *)text;
- (void)setFont:(UIFont *)font;
- (void)setTextColor:(UIColor *)color;
- (void)setTextAlignment:(NSTextAlignment)alignment;
- (void)setNumberOfLines:(NSInteger)lines;
@end

@interface UIControl : UIView
- (void)addTarget:(id)target action:(SEL)action forControlEvents:(UIControlEvents)events;
- (void)sendActionsForControlEvents:(UIControlEvents)events;
@end

@interface UIButton : UIControl
+ (instancetype)buttonWithType:(UIButtonType)type;
- (void)setTitle:(NSString *)title forState:(UIControlState)state;
@end

@interface UIImageView : UIView
- (instancetype)initWithImage:(UIImage *)image;
- (void)setContentMode:(UIViewContentMode)mode;
@end

@interface UIBarButtonItem : NSObject
- (instancetype)initWithBarButtonSystemItem:(UIBarButtonSystemItem)item target:(id)target action:(SEL)action;
@end

@interface UINavigationItem : NSObject
- (void)setRightBarButtonItem:(UIBarButtonItem *)item;
@end

@class UINavigationController;

@interface UIViewController : UIResponder
- (UIView *)view;
- (void)setView:(UIView *)view;
- (void)loadView;
- (void)viewDidLoad;
- (NSString *)title;
- (void)setTitle:(NSString *)title;
- (UINavigationItem *)navigationItem;
- (UINavigationController *)navigationController;
@end

@interface UINavigationController : UIViewController
- (instancetype)initWithRootViewController:(UIViewController *)root;
- (void)pushViewController:(UIViewController *)controller animated:(BOOL)animated;
@end

@interface UIWindow : UIView
- (void)setRootViewController:(UIViewController *)controller;
- (void)makeKeyAndVisible;
@end

@interface UIScrollView : UIView
@end

@interface UITableViewCell : UIView
- (UILabel *)textLabel;
- (void)setAccessoryType:(UITableViewCellAccessoryType)type;
@end

@interface UITableView : UIScrollView
- (instancetype)initWithFrame:(CGRect)frame style:(UITableViewStyle)style;
- (void)setDataSource:(id)dataSource;
- (void)setDelegate:(id)delegate;
- (void)registerClass:(Class)cellClass forCellReuseIdentifier:(NSString *)identifier;
- (UITableViewCell *)dequeueReusableCellWithIdentifier:(NSString *)identifier
                                          forIndexPath:(NSIndexPath *)indexPath;
- (void)reloadData;
- (void)deselectRowAtIndexPath:(NSIndexPath *)indexPath animated:(BOOL)animated;
@end

@interface UIBezierPath : NSObject
+ (instancetype)bezierPathWithOvalInRect:(CGRect)rect;
+ (instancetype)bezierPathWithRoundedRect:(CGRect)rect cornerRadius:(CGFloat)radius;
- (void)setLineWidth:(CGFloat)width;
- (void)fill;
- (void)stroke;
@end

@interface UIGraphicsImageRendererContext : NSObject
@end

@interface UIGraphicsImageRenderer : NSObject
- (instancetype)initWithSize:(CGSize)size;
- (UIImage *)imageWithActions:(void (^)(UIGraphicsImageRendererContext *context))actions;
@end

MINISDK_BEGIN_C
int UIApplicationMain(int argc, char *argv[], NSString *principalClassName, NSString *delegateClassName);
MINISDK_END_C

#endif
