/*
 * ios-app-build mini-SDK: hand-written declarations for a subset of UIKit.
 * Written from public API names, signatures and documented constant values;
 * no text from Apple's SDK. Programmatic UI only. See minisdk/types.h for the
 * annotations; every class here is listed in UIKit.framework/UIKit.tbd.
 */
#ifndef MINISDK_UIKIT_H
#define MINISDK_UIKIT_H

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>

typedef NSInteger NSTextAlignment;
enum { NSTextAlignmentLeft = 0, NSTextAlignmentCenter = 1, NSTextAlignmentRight = 2 };

typedef NSUInteger UIControlState;
enum { UIControlStateNormal = 0 };

typedef NSUInteger UIControlEvents;
enum { UIControlEventTouchUpInside = 1 << 6, UIControlEventValueChanged = 1 << 12, UIControlEventEditingChanged = 1 << 17 };

typedef NSInteger UIButtonType;
enum { UIButtonTypeSystem MINISDK_IOS(7.0) = 1 };

typedef NSInteger UIViewContentMode;
enum { UIViewContentModeScaleAspectFit = 1, UIViewContentModeCenter = 4 };

typedef NSInteger UIBarButtonSystemItem;
enum { UIBarButtonSystemItemAdd = 4 };

typedef NSInteger UITableViewStyle;
enum { UITableViewStylePlain = 0, UITableViewStyleInsetGrouped MINISDK_IOS(13.0) = 2 };

typedef NSInteger UITableViewCellAccessoryType;
enum { UITableViewCellAccessoryDisclosureIndicator = 1 };

typedef NSInteger UITextBorderStyle;
enum { UITextBorderStyleRoundedRect = 3 };

typedef NSInteger UILayoutConstraintAxis;
enum { UILayoutConstraintAxisHorizontal = 0, UILayoutConstraintAxisVertical = 1 };

typedef NSInteger UIStackViewAlignment;
enum { UIStackViewAlignmentFill = 0, UIStackViewAlignmentCenter = 3 };

typedef NSInteger UIScrollViewContentInsetAdjustmentBehavior;
enum { UIScrollViewContentInsetAdjustmentNever MINISDK_IOS(11.0) = 2 };

typedef NSInteger UIScrollViewKeyboardDismissMode;
enum { UIScrollViewKeyboardDismissModeInteractive MINISDK_IOS(7.0) = 2 };

typedef NSInteger UIAlertControllerStyle;
enum { UIAlertControllerStyleActionSheet = 0, UIAlertControllerStyleAlert = 1 };

typedef NSInteger UIAlertActionStyle;
enum { UIAlertActionStyleDefault = 0, UIAlertActionStyleCancel = 1, UIAlertActionStyleDestructive = 2 };

typedef NSInteger UIDatePickerMode;
enum { UIDatePickerModeDate = 1 };

typedef NSInteger UIDatePickerStyle;
enum { UIDatePickerStyleCompact MINISDK_IOS(13.4) = 2 };

typedef NSInteger UIUserInterfaceStyle;
enum { UIUserInterfaceStyleUnspecified = 0, UIUserInterfaceStyleLight = 1, UIUserInterfaceStyleDark = 2 };

typedef NSInteger UIImpactFeedbackStyle;
enum { UIImpactFeedbackStyleLight = 0, UIImpactFeedbackStyleMedium = 1, UIImpactFeedbackStyleHeavy = 2 };

typedef NSInteger UIGestureRecognizerState;
enum { UIGestureRecognizerStateBegan = 1, UIGestureRecognizerStateChanged = 2, UIGestureRecognizerStateEnded = 3 };

typedef NSUInteger UIViewAnimationOptions;

@class UIImageConfiguration, UIView, UIViewController, UINavigationController, UITabBarItem, UIImage, UIWindow, UITextField, UIPickerView,
    UITableView, UITableViewCell, UICollectionView, UICollectionViewCell;

MINISDK_CLASS(UIKit, 2.0)
@interface UIColor : NSObject
+ (UIColor *)colorWithRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (UIColor *)whiteColor;
+ (UIColor *)blackColor;
+ (UIColor *)clearColor;
+ (UIColor *)systemBlueColor MINISDK_IOS(7.0);
+ (UIColor *)systemRedColor MINISDK_IOS(7.0);
+ (UIColor *)systemGreenColor MINISDK_IOS(7.0);
+ (UIColor *)systemOrangeColor MINISDK_IOS(7.0);
+ (UIColor *)systemBackgroundColor MINISDK_IOS(13.0);
+ (UIColor *)secondarySystemBackgroundColor MINISDK_IOS(13.0);
+ (UIColor *)labelColor MINISDK_IOS(13.0);
+ (UIColor *)secondaryLabelColor MINISDK_IOS(13.0);
- (void)setFill;
- (void)setStroke;
@end

MINISDK_DATA(UIKit, 9.0) extern NSString *const UIFontTextStyleTitle1;
MINISDK_DATA(UIKit, 7.0) extern NSString *const UIFontTextStyleHeadline;
MINISDK_DATA(UIKit, 7.0) extern NSString *const UIFontTextStyleBody;
MINISDK_DATA(UIKit, 7.0) extern NSString *const UIFontTextStyleCaption1;

MINISDK_CLASS(UIKit, 2.0)
@interface UIFont : NSObject
+ (UIFont *)systemFontOfSize:(CGFloat)size;
+ (UIFont *)boldSystemFontOfSize:(CGFloat)size;
+ (UIFont *)preferredFontForTextStyle:(NSString *)style MINISDK_IOS(7.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIImage : NSObject
+ (UIImage *)systemImageNamed:(NSString *)name MINISDK_IOS(13.0);
+ (UIImage *)systemImageNamed:(NSString *)name
                variableValue:(double)value
            withConfiguration:(UIImageConfiguration *)configuration MINISDK_IOS(16.0);
- (CGSize)size;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIScreen : NSObject
+ (UIScreen *)mainScreen;
- (CGRect)bounds;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIDevice : NSObject
+ (UIDevice *)currentDevice;
- (NSString *)systemVersion;
@end

MINISDK_CLASS(UIKit, 8.0)
@interface UITraitCollection : NSObject
- (UIUserInterfaceStyle)userInterfaceStyle MINISDK_IOS(12.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIResponder : NSObject
- (BOOL)becomeFirstResponder;
- (BOOL)resignFirstResponder;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIApplication : UIResponder
+ (UIApplication *)sharedApplication;
- (void)openURL:(NSURL *)url
              options:(NSDictionary *)options
    completionHandler:(void (^)(BOOL success))completion MINISDK_IOS(10.0);
@end

MINISDK_DATA(UIKit, 4.0) extern NSString *const UIApplicationDidEnterBackgroundNotification;
MINISDK_DATA(UIKit, 4.0) extern NSString *const UIApplicationWillEnterForegroundNotification;
MINISDK_DATA(UIKit, 2.0) extern NSString *const UIApplicationDidBecomeActiveNotification;

/* Auto Layout. NSLayoutConstraint is exported by Foundation on iOS. */
MINISDK_CLASS(Foundation, 6.0)
@interface NSLayoutConstraint : NSObject
+ (void)activateConstraints:(NSArray *)constraints MINISDK_IOS(8.0);
- (void)setConstant:(CGFloat)constant;
- (void)setActive:(BOOL)active MINISDK_IOS(8.0);
@end

MINISDK_CLASS(UIKit, 9.0)
@interface NSLayoutAnchor : NSObject
- (NSLayoutConstraint *)constraintEqualToAnchor:(NSLayoutAnchor *)anchor;
- (NSLayoutConstraint *)constraintEqualToAnchor:(NSLayoutAnchor *)anchor constant:(CGFloat)constant;
@end

MINISDK_CLASS(UIKit, 9.0)
@interface NSLayoutXAxisAnchor : NSLayoutAnchor
@end

MINISDK_CLASS(UIKit, 9.0)
@interface NSLayoutYAxisAnchor : NSLayoutAnchor
@end

MINISDK_CLASS(UIKit, 9.0)
@interface NSLayoutDimension : NSLayoutAnchor
- (NSLayoutConstraint *)constraintEqualToConstant:(CGFloat)constant;
@end

MINISDK_CLASS(UIKit, 9.0)
@interface UILayoutGuide : NSObject
- (NSLayoutXAxisAnchor *)leadingAnchor;
- (NSLayoutXAxisAnchor *)trailingAnchor;
- (NSLayoutYAxisAnchor *)topAnchor;
- (NSLayoutYAxisAnchor *)bottomAnchor;
- (NSLayoutDimension *)widthAnchor;
@end

@class UIGestureRecognizer;

MINISDK_CLASS(UIKit, 2.0)
@interface UIView : UIResponder
+ (void)animateWithDuration:(NSTimeInterval)duration
                 animations:(void (^)(void))animations
                 completion:(void (^)(BOOL finished))completion MINISDK_IOS(4.0);
- (instancetype)initWithFrame:(CGRect)frame;
- (CGRect)bounds;
- (CGRect)frame;
- (void)setFrame:(CGRect)frame;
- (UIColor *)backgroundColor;
- (void)setBackgroundColor:(UIColor *)color;
- (void)setTintColor:(UIColor *)color MINISDK_IOS(7.0);
- (CGFloat)alpha;
- (void)setAlpha:(CGFloat)alpha;
- (void)setHidden:(BOOL)hidden;
- (void)setOpaque:(BOOL)opaque;
- (void)setUserInteractionEnabled:(BOOL)enabled;
- (void)setContentMode:(UIViewContentMode)mode;
- (CALayer *)layer;
- (UIWindow *)window;
- (void)addSubview:(UIView *)view;
- (void)removeFromSuperview;
- (void)setNeedsDisplay;
- (void)drawRect:(CGRect)rect;
- (void)layoutSubviews;
- (void)addGestureRecognizer:(UIGestureRecognizer *)recognizer;
- (UITraitCollection *)traitCollection MINISDK_IOS(8.0);
- (void)setTranslatesAutoresizingMaskIntoConstraints:(BOOL)flag MINISDK_IOS(6.0);
- (UILayoutGuide *)safeAreaLayoutGuide MINISDK_IOS(11.0);
- (NSLayoutXAxisAnchor *)leadingAnchor MINISDK_IOS(9.0);
- (NSLayoutXAxisAnchor *)trailingAnchor MINISDK_IOS(9.0);
- (NSLayoutXAxisAnchor *)centerXAnchor MINISDK_IOS(9.0);
- (NSLayoutYAxisAnchor *)topAnchor MINISDK_IOS(9.0);
- (NSLayoutYAxisAnchor *)bottomAnchor MINISDK_IOS(9.0);
- (NSLayoutYAxisAnchor *)centerYAnchor MINISDK_IOS(9.0);
- (NSLayoutDimension *)widthAnchor MINISDK_IOS(9.0);
- (NSLayoutDimension *)heightAnchor MINISDK_IOS(9.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UILabel : UIView
- (NSString *)text;
- (void)setText:(NSString *)text;
- (void)setFont:(UIFont *)font;
- (void)setTextColor:(UIColor *)color;
- (void)setTextAlignment:(NSTextAlignment)alignment;
- (void)setNumberOfLines:(NSInteger)lines;
- (void)setAdjustsFontForContentSizeCategory:(BOOL)adjusts MINISDK_IOS(10.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIControl : UIView
- (void)addTarget:(id)target action:(SEL)action forControlEvents:(UIControlEvents)events;
- (void)sendActionsForControlEvents:(UIControlEvents)events;
- (void)setEnabled:(BOOL)enabled;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIButton : UIControl
+ (instancetype)buttonWithType:(UIButtonType)type;
- (void)setTitle:(NSString *)title forState:(UIControlState)state;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UISwitch : UIControl
- (BOOL)isOn;
- (void)setOn:(BOOL)on animated:(BOOL)animated;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UISlider : UIControl
- (float)value;
- (void)setValue:(float)value animated:(BOOL)animated;
- (void)setMinimumValue:(float)value;
- (void)setMaximumValue:(float)value;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UISegmentedControl : UIControl
- (instancetype)initWithItems:(NSArray *)items;
- (NSInteger)selectedSegmentIndex;
- (void)setSelectedSegmentIndex:(NSInteger)index;
@end

MINISDK_CLASS(UIKit, 5.0)
@interface UIStepper : UIControl
- (double)value;
- (void)setValue:(double)value;
- (void)setMaximumValue:(double)value;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIDatePicker : UIControl
- (NSDate *)date;
- (void)setDate:(NSDate *)date animated:(BOOL)animated;
- (void)setDatePickerMode:(UIDatePickerMode)mode;
- (void)setPreferredDatePickerStyle:(UIDatePickerStyle)style MINISDK_IOS(13.4);
@end

@protocol UITextFieldDelegate
@optional
- (BOOL)textFieldShouldReturn:(UITextField *)textField;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITextField : UIControl
- (NSString *)text;
- (void)setText:(NSString *)text;
- (void)setPlaceholder:(NSString *)placeholder;
- (void)setBorderStyle:(UITextBorderStyle)style;
- (void)setDelegate:(id<UITextFieldDelegate>)delegate;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIScrollView : UIView
- (void)setContentInset:(UIEdgeInsets)insets;
- (void)setContentInsetAdjustmentBehavior:(UIScrollViewContentInsetAdjustmentBehavior)behavior MINISDK_IOS(11.0);
- (void)setKeyboardDismissMode:(UIScrollViewKeyboardDismissMode)mode MINISDK_IOS(7.0);
- (void)setAlwaysBounceVertical:(BOOL)bounce;
- (UILayoutGuide *)contentLayoutGuide MINISDK_IOS(11.0);
- (UILayoutGuide *)frameLayoutGuide MINISDK_IOS(11.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITextView : UIScrollView
- (NSString *)text;
- (void)setText:(NSString *)text;
- (void)setFont:(UIFont *)font;
@end

MINISDK_CLASS(UIKit, 9.0)
@interface UIStackView : UIView
- (instancetype)initWithArrangedSubviews:(NSArray *)views;
- (void)addArrangedSubview:(UIView *)view;
- (void)setAxis:(UILayoutConstraintAxis)axis;
- (void)setSpacing:(CGFloat)spacing;
- (void)setAlignment:(UIStackViewAlignment)alignment;
@end

@protocol UIPickerViewDataSource
- (NSInteger)numberOfComponentsInPickerView:(UIPickerView *)pickerView;
- (NSInteger)pickerView:(UIPickerView *)pickerView numberOfRowsInComponent:(NSInteger)component;
@end

@protocol UIPickerViewDelegate
@optional
- (NSString *)pickerView:(UIPickerView *)pickerView titleForRow:(NSInteger)row forComponent:(NSInteger)component;
- (void)pickerView:(UIPickerView *)pickerView didSelectRow:(NSInteger)row inComponent:(NSInteger)component;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIPickerView : UIView
- (void)setDataSource:(id<UIPickerViewDataSource>)dataSource;
- (void)setDelegate:(id<UIPickerViewDelegate>)delegate;
- (void)selectRow:(NSInteger)row inComponent:(NSInteger)component animated:(BOOL)animated;
- (NSInteger)selectedRowInComponent:(NSInteger)component;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIImageView : UIView
- (instancetype)initWithImage:(UIImage *)image;
- (void)setImage:(UIImage *)image;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIBarButtonItem : NSObject
- (instancetype)initWithBarButtonSystemItem:(UIBarButtonSystemItem)item target:(id)target action:(SEL)action;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UINavigationItem : NSObject
- (void)setRightBarButtonItem:(UIBarButtonItem *)item;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITabBarItem : NSObject
- (instancetype)initWithTitle:(NSString *)title image:(UIImage *)image tag:(NSInteger)tag;
@end

MINISDK_CLASS(UIKit, 8.0)
@interface UIPopoverPresentationController : NSObject
- (void)setSourceView:(UIView *)view;
- (void)setSourceRect:(CGRect)rect;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIViewController : UIResponder
- (UIView *)view;
- (void)setView:(UIView *)view;
- (void)loadView;
- (void)viewDidLoad;
- (void)viewWillAppear:(BOOL)animated;
- (void)viewDidAppear:(BOOL)animated;
- (NSString *)title;
- (void)setTitle:(NSString *)title;
- (UINavigationItem *)navigationItem;
- (UINavigationController *)navigationController;
- (void)setTabBarItem:(UITabBarItem *)item;
- (UITraitCollection *)traitCollection MINISDK_IOS(8.0);
- (UIPopoverPresentationController *)popoverPresentationController MINISDK_IOS(8.0);
- (void)presentViewController:(UIViewController *)controller
                     animated:(BOOL)animated
                   completion:(void (^)(void))completion MINISDK_IOS(5.0);
- (void)dismissViewControllerAnimated:(BOOL)animated completion:(void (^)(void))completion MINISDK_IOS(5.0);
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UINavigationController : UIViewController
- (instancetype)initWithRootViewController:(UIViewController *)root;
- (void)pushViewController:(UIViewController *)controller animated:(BOOL)animated;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITabBarController : UIViewController
- (void)setViewControllers:(NSArray *)controllers;
- (void)setSelectedIndex:(NSUInteger)index;
@end

MINISDK_CLASS(UIKit, 8.0)
@interface UIAlertAction : NSObject
+ (instancetype)actionWithTitle:(NSString *)title
                          style:(UIAlertActionStyle)style
                        handler:(void (^)(UIAlertAction *action))handler;
@end

MINISDK_CLASS(UIKit, 8.0)
@interface UIAlertController : UIViewController
+ (instancetype)alertControllerWithTitle:(NSString *)title
                                 message:(NSString *)message
                          preferredStyle:(UIAlertControllerStyle)style;
- (void)addAction:(UIAlertAction *)action;
@end

MINISDK_CLASS(UIKit, 6.0)
@interface UIActivityViewController : UIViewController
- (instancetype)initWithActivityItems:(NSArray *)items applicationActivities:(NSArray *)activities;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIWindow : UIView
- (void)setRootViewController:(UIViewController *)controller MINISDK_IOS(4.0);
- (UIViewController *)rootViewController MINISDK_IOS(4.0);
- (void)makeKeyAndVisible;
@end

@protocol UITableViewDataSource
- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section;
- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath;
@end

@protocol UITableViewDelegate
@optional
- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITableViewCell : UIView
- (UILabel *)textLabel;
- (void)setAccessoryType:(UITableViewCellAccessoryType)type;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UITableView : UIScrollView
- (instancetype)initWithFrame:(CGRect)frame style:(UITableViewStyle)style;
- (void)setDataSource:(id<UITableViewDataSource>)dataSource;
- (void)setDelegate:(id<UITableViewDelegate>)delegate;
- (void)registerClass:(Class)cellClass forCellReuseIdentifier:(NSString *)identifier MINISDK_IOS(6.0);
- (UITableViewCell *)dequeueReusableCellWithIdentifier:(NSString *)identifier
                                          forIndexPath:(NSIndexPath *)indexPath MINISDK_IOS(6.0);
- (void)reloadData;
- (void)deselectRowAtIndexPath:(NSIndexPath *)indexPath animated:(BOOL)animated;
@end

@protocol UICollectionViewDataSource
- (NSInteger)collectionView:(UICollectionView *)collectionView numberOfItemsInSection:(NSInteger)section;
- (UICollectionViewCell *)collectionView:(UICollectionView *)collectionView cellForItemAtIndexPath:(NSIndexPath *)indexPath;
@end

MINISDK_CLASS(UIKit, 6.0)
@interface UICollectionViewLayout : NSObject
@end

MINISDK_CLASS(UIKit, 6.0)
@interface UICollectionViewFlowLayout : UICollectionViewLayout
- (void)setItemSize:(CGSize)size;
- (void)setMinimumLineSpacing:(CGFloat)spacing;
- (void)setMinimumInteritemSpacing:(CGFloat)spacing;
- (void)setSectionInset:(UIEdgeInsets)inset;
@end

MINISDK_CLASS(UIKit, 6.0)
@interface UICollectionViewCell : UIView
- (UIView *)contentView;
@end

MINISDK_CLASS(UIKit, 6.0)
@interface UICollectionView : UIScrollView
- (instancetype)initWithFrame:(CGRect)frame collectionViewLayout:(UICollectionViewLayout *)layout;
- (void)setDataSource:(id<UICollectionViewDataSource>)dataSource;
- (void)setDelegate:(id)delegate;
- (void)registerClass:(Class)cellClass forCellWithReuseIdentifier:(NSString *)identifier;
- (UICollectionViewCell *)dequeueReusableCellWithReuseIdentifier:(NSString *)identifier
                                                    forIndexPath:(NSIndexPath *)indexPath;
- (void)reloadData;
@end

MINISDK_CLASS(UIKit, 3.2)
@interface UIGestureRecognizer : NSObject
- (instancetype)initWithTarget:(id)target action:(SEL)action;
- (UIGestureRecognizerState)state;
- (CGPoint)locationInView:(UIView *)view;
@end

MINISDK_CLASS(UIKit, 3.2)
@interface UITapGestureRecognizer : UIGestureRecognizer
@end

MINISDK_CLASS(UIKit, 3.2)
@interface UIPanGestureRecognizer : UIGestureRecognizer
- (CGPoint)translationInView:(UIView *)view;
- (void)setTranslation:(CGPoint)translation inView:(UIView *)view;
@end

MINISDK_CLASS(UIKit, 10.0)
@interface UIFeedbackGenerator : NSObject
- (void)prepare;
@end

MINISDK_CLASS(UIKit, 10.0)
@interface UIImpactFeedbackGenerator : UIFeedbackGenerator
- (instancetype)initWithStyle:(UIImpactFeedbackStyle)style;
- (void)impactOccurred;
@end

MINISDK_CLASS(UIKit, 10.0)
@interface UISelectionFeedbackGenerator : UIFeedbackGenerator
- (void)selectionChanged;
@end

MINISDK_CLASS(UIKit, 2.0)
@interface UIBezierPath : NSObject
+ (instancetype)bezierPathWithRect:(CGRect)rect;
+ (instancetype)bezierPathWithOvalInRect:(CGRect)rect;
+ (instancetype)bezierPathWithRoundedRect:(CGRect)rect cornerRadius:(CGFloat)radius;
- (void)setLineWidth:(CGFloat)width;
- (void)fill;
- (void)stroke;
@end

MINISDK_CLASS(UIKit, 10.0)
@interface UIGraphicsImageRendererContext : NSObject
@end

MINISDK_CLASS(UIKit, 10.0)
@interface UIGraphicsImageRenderer : NSObject
- (instancetype)initWithSize:(CGSize)size;
- (UIImage *)imageWithActions:(void (^)(UIGraphicsImageRendererContext *context))actions;
@end

/* Keyboard notifications and the user-info key for the keyboard frame. */
MINISDK_DATA(UIKit, 2.0) extern NSString *const UIKeyboardWillShowNotification;
MINISDK_DATA(UIKit, 2.0) extern NSString *const UIKeyboardWillHideNotification;
MINISDK_DATA(UIKit, 3.2) extern NSString *const UIKeyboardFrameEndUserInfoKey;

MINISDK_BEGIN_C
MINISDK_FUNC(UIKit, 2.0) int UIApplicationMain(int argc, char *argv[], NSString *principalClassName, NSString *delegateClassName);
MINISDK_END_C

#endif
