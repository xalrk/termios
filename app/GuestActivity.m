// The activity log and the phone-action indicator (see GuestActivity.h).

#if (defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX) || defined(GUEST_POLICY_STANDALONE)

#import <Foundation/Foundation.h>
#import "GuestActivity.h"
#include <stdlib.h>
#include "GuestPolicyCore.h"
#ifndef GUEST_POLICY_STANDALONE
#import <UIKit/UIKit.h>
#import "GuestPolicyViewController.h"
#endif

#define INDICATOR_SECONDS 3.0

NSNotificationName const GuestActivityChangedNotification = @"GuestActivityChangedNotification";

@interface GuestActivityEntry ()
@property (readwrite, nonatomic) NSDate *date;
@property (readwrite, nonatomic) NSString *capability;
@property (readwrite, nonatomic) NSString *target;
@property (readwrite, nonatomic) NSString *decision;
@property (readwrite, nonatomic) NSString *process;
@property (readwrite, nonatomic) BOOL allowed;
@end

@implementation GuestActivityEntry
@end

// Three rings, so a burst of one kind cannot push another out: the user's
// own answers (to prompts, and files the user sent), refusals the broker
// made without asking (which any program can cause cheaply, with a
// capability set to Off), and routine allowed requests.
static NSMutableArray<GuestActivityEntry *> *entries;
static NSMutableArray<GuestActivityEntry *> *denials;
static NSMutableArray<GuestActivityEntry *> *answers;
static NSObject *entries_lock;
static dispatch_once_t entries_once;

static void entries_init(void) {
    dispatch_once(&entries_once, ^{
        entries = [NSMutableArray array];
        denials = [NSMutableArray array];
        answers = [NSMutableArray array];
        entries_lock = [NSObject new];
    });
}

static void post_changed(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:GuestActivityChangedNotification object:nil];
    });
}

void guest_activity_record(NSString *capability, NSString *target, NSString *decision, NSString *process,
        BOOL allowed) {
    entries_init();
    GuestActivityEntry *entry = [GuestActivityEntry new];
    entry.date = [NSDate date];
    entry.capability = capability ?: @"";
    entry.target = target ?: @"";
    entry.decision = decision ?: @"";
    entry.process = process ?: @"";
    entry.allowed = allowed;
    bool answer = [entry.decision containsString:@"by the user"];
    @synchronized (entries_lock) {
        NSMutableArray *list = answer ? answers : !allowed ? denials : entries;
        [list insertObject:entry atIndex:0];
        if (list.count > GUEST_ACTIVITY_LIMIT)
            [list removeObjectsInRange:NSMakeRange(GUEST_ACTIVITY_LIMIT, list.count - GUEST_ACTIVITY_LIMIT)];
    }
    post_changed();
}

NSString *guest_activity_escape(NSString *text) {
    char *escaped = guest_display_escape(text.UTF8String ?: "", 200);
    NSString *result = escaped != NULL ? [NSString stringWithUTF8String:escaped] : nil;
    free(escaped);
    return result ?: @"";
}

NSArray<GuestActivityEntry *> *guest_activity_entries(void) {
    entries_init();
    @synchronized (entries_lock) {
        NSArray *all = [[answers arrayByAddingObjectsFromArray:denials] arrayByAddingObjectsFromArray:entries];
        return [all sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(GuestActivityEntry *a,
                GuestActivityEntry *b) {
            return [b.date compare:a.date];
        }];
    }
}

void guest_activity_clear(void) {
    entries_init();
    @synchronized (entries_lock) {
        [entries removeAllObjects];
        [denials removeAllObjects];
        [answers removeAllObjects];
    }
    post_changed();
}

#ifdef GUEST_POLICY_STANDALONE

void guest_activity_flash(NSString *text) {
    (void) text;
}

#else

// --- Indicator ---

@interface GuestActivityIndicator : UIWindow
@property (nonatomic) UILabel *label;
@property (nonatomic) NSUInteger generation;
@end

@implementation GuestActivityIndicator

- (instancetype)initWithWindowScene:(UIWindowScene *)scene {
    if (self = [super initWithWindowScene:scene]) {
        self.windowLevel = UIWindowLevelStatusBar + 1;
        self.backgroundColor = UIColor.clearColor;
        UIViewController *root = [UIViewController new];
        root.view.backgroundColor = UIColor.clearColor;
        self.rootViewController = root;
        UILabel *label = [UILabel new];
        label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
        label.adjustsFontForContentSizeCategory = YES;
        label.textColor = UIColor.whiteColor;
        label.backgroundColor = [UIColor colorWithWhite:0.1 alpha:0.85];
        label.textAlignment = NSTextAlignmentCenter;
        label.lineBreakMode = NSLineBreakByTruncatingMiddle;
        label.layer.cornerRadius = 12;
        label.layer.masksToBounds = YES;
        label.userInteractionEnabled = YES;
        label.accessibilityTraits = UIAccessibilityTraitButton;
        [label addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped)]];
        [root.view addSubview:label];
        self.label = label;
    }
    return self;
}

- (void)tapped {
    self.hidden = YES;
    guest_policy_settings_present(NO, YES);
}

- (void)showText:(NSString *)text {
    UIWindowScene *scene = self.windowScene;
    CGRect bounds = scene.coordinateSpace.bounds;
    // Below the status bar; with the status bar hidden (full screen), below
    // the sensor housing, which the safe area of the app's windows leaves out.
    CGFloat top = scene.statusBarManager.statusBarFrame.size.height;
    for (UIWindow *window in scene.windows) {
        if (window != self && !window.hidden)
            top = MAX(top, window.safeAreaInsets.top);
    }
    CGFloat width = MIN(bounds.size.width - 32, 420);
    self.frame = CGRectMake((bounds.size.width - width) / 2, top + 4, width, 28);
    self.label.frame = CGRectMake(0, 0, width, 28);
    self.label.text = [@"  Linux: " stringByAppendingFormat:@"%@  ", text];
    self.label.accessibilityLabel = [@"Linux program: " stringByAppendingString:text];
    self.alpha = 1;
    self.hidden = NO;
    NSUInteger generation = ++self.generation;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (INDICATOR_SECONDS * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (self.generation != generation)
            return;
        [UIView animateWithDuration:0.3 animations:^{
            self.alpha = 0;
        } completion:^(BOOL done) {
            if (self.generation == generation)
                self.hidden = YES;
        }];
    });
}

@end

static GuestActivityIndicator *indicator;

static UIWindowScene *active_scene(void) {
    if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
        return nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (scene.activationState == UISceneActivationStateForegroundActive &&
                [scene isKindOfClass:UIWindowScene.class])
            return (UIWindowScene *) scene;
    }
    return nil;
}

void guest_activity_flash(NSString *text) {
    NSString *copy = [text copy];
    dispatch_async(dispatch_get_main_queue(), ^{
        UIWindowScene *scene = active_scene();
        if (scene == nil)
            return;
        if (indicator == nil || indicator.windowScene != scene)
            indicator = [[GuestActivityIndicator alloc] initWithWindowScene:scene];
        [indicator showText:copy];
    });
}

BOOL guest_activity_is_indicator_window(UIWindow *window) {
    return window != nil && window == indicator;
}

#endif

#endif
