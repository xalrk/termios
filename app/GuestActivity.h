#ifndef GUEST_ACTIVITY_H
#define GUEST_ACTIVITY_H

// The activity log of guest requests to phone features (the latest 200, in
// memory only) and a small notice for a security warning.

#import <Foundation/Foundation.h>

// Per kind: the user's answers, refusals made without asking, and routine
// allowed requests.
#define GUEST_ACTIVITY_LIMIT 200

@interface GuestActivityEntry : NSObject
@property (readonly, nonatomic) NSDate *date;
@property (readonly, nonatomic) NSString *capability;
@property (readonly, nonatomic) NSString *target;
@property (readonly, nonatomic) NSString *decision;
// The requesting command and its parent, as the guest names them.
@property (readonly, nonatomic) NSString *process;
@property (readonly, nonatomic) BOOL allowed;
@end

// Any thread. Text is shown as given; callers escape guest text first.
void guest_activity_record(NSString *capability, NSString *target, NSString *decision, NSString *process,
        BOOL allowed);
// Guest-chosen text (file names, paths) made safe for the log: controls and
// bidirectional characters escaped, at most 200 characters.
NSString *guest_activity_escape(NSString *text);
// Newest first.
NSArray<GuestActivityEntry *> *guest_activity_entries(void);
void guest_activity_clear(void);
// Posted on the main thread after the log changes.
extern NSNotificationName const GuestActivityChangedNotification;

// Shows text for a few seconds in a strip at the top of the screen, outside
// the terminal; tapping it opens the activity list. Any thread. Does nothing
// while Termios is not active. For warnings only: ordinary requests go to the
// activity list without a notice.
void guest_activity_flash(NSString *text);

#if __has_include(<UIKit/UIKit.h>) && !defined(GUEST_POLICY_STANDALONE)
@class UIWindow;
// True for the indicator's own window.
BOOL guest_activity_is_indicator_window(UIWindow *window);
#endif

#endif
