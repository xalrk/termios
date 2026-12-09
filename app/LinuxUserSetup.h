#ifndef LINUX_USER_SETUP_H
#define LINUX_USER_SETUP_H

// First-launch setup of a new Linux system: the setup screen, the user
// sessions log in as, and the request termios-login acts on
// (tools/setup/termios-login). See docs/manual/getting-started.md.

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

// The setup state of each Linux system is kept by its name in the app's
// settings, where no guest program can write.
// A Linux system unpacked from the app: it gets the setup screen.
void linux_setup_mark_new(NSString *root);
void linux_setup_forget(NSString *root);
void linux_setup_rename(NSString *from, NSString *to);

// Main thread: whether the default Linux system waits for its setup screen
// (never while Settings' launch command is changed).
BOOL linux_setup_needed(void);

// The launch command of a session: Settings' launch command when it was
// changed there; otherwise, on a system set up with a user,
// /usr/local/sbin/termios-login USER; otherwise the default (root).
NSArray<NSString *> *linux_setup_launch_command(void);

// In a new session's task, before its launch command runs (root, the
// default Linux system mounted): writes the setup request, if Set Up left
// one, to /run/termios-setup/request, owned by root, mode 0600. Returns 0 or
// an error number; on an error the setup screen comes back at the next
// launch.
int linux_setup_write_request(void);

// Main thread: shows the setup screen over presenter, then calls done once
// it was completed or skipped (at once when nothing is needed). A second
// call while the screen shows waits for the same answer.
void linux_setup_present(UIViewController *presenter, void (^done)(void));

NS_ASSUME_NONNULL_END

#endif
