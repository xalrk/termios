#ifndef GUEST_CONSENT_H
#define GUEST_CONSENT_H

// The native consent prompt for guest requests: its own window above the
// app's windows, natively rendered fields only, Deny as the default, Allow
// inert for 600 ms, and device owner authentication where the policy needs
// it. See docs/GUEST_POLICY.md.

#import <UIKit/UIKit.h>
#include <stdbool.h>

// Registers the prompt with the broker. Called by guest_policy_init.
void guest_consent_install(void);

// Main thread: true while a consent prompt is showing.
bool guest_consent_showing(void);

// Main thread: true for the consent prompt's window and the activity
// indicator's window. Code that picks a window to present guest UI from skips
// these, so guest sheets never appear above or inside them.
bool guest_policy_owns_window(UIWindow *window);

// Any thread. Opens a link from terminal output after the same policy as
// termios open (http and https; open.web by host), asking on a background
// thread when the policy says so. The prompt shows the link's real target,
// which a terminal hyperlink can hide.
void guest_policy_open_link(NSString *link);

// Main thread. Asks for Face ID, Touch ID or the passcode with reason, then
// calls done on the main thread. Fails when the device has no passcode.
void guest_consent_authenticate(NSString *reason, void (^done)(BOOL success, NSString *error));

#endif
