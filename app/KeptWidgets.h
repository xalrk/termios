// The app's side of the kept-session widgets and the Live Activity (see
// docs/WIDGETS.md): it reads what termios keep knows about kept programs,
// writes a small snapshot file into the app group's container for the
// widget extension, and starts, updates and ends the Live Activity. The
// pure part (the snapshot's fields, cleaning and bounds) is in
// SessionsPure.m.
//
// Nothing here runs when the widget extension is not in the app (the default
// build): no guest command, no file, no Live Activity.

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

// Whether this build carries the widget extension.
BOOL kept_widgets_available(void);
// Starts watching for the moments a snapshot is taken. Main thread; once.
void kept_widgets_start(void);
// The app is about to end by itself (exit, not a termination iOS announces),
// and the guest with it: running programs are marked stopped, or with clear
// (Linux reset, another system booted) every program is removed, and the
// Live Activity ends. Main thread.
void kept_widgets_app_will_exit(BOOL clear);
// termios://kept and termios://kept?name=NAME, which the widgets open: the
// sessions screen, scrolled to NAME when NAME is a kept program of the last
// snapshot. Nothing else: such a link cannot start a program, run or type
// anything. YES when the URL was one of these.
BOOL kept_widgets_handle_url(NSURL *url, UIViewController *_Nullable terminal);
// The name a termios://kept link names, when it is valid and in the last
// snapshot; nil otherwise.
NSString *_Nullable kept_widgets_url_name(NSURL *url);

NS_ASSUME_NONNULL_END
