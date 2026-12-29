#ifndef GUEST_POLICY_VIEW_CONTROLLER_H
#define GUEST_POLICY_VIEW_CONTROLLER_H

#import <UIKit/UIKit.h>

// Settings for what Linux programs may do on the phone: safe mode, the level
// of each capability, the allow-lists and the activity log.
@interface GuestPolicyViewController : UITableViewController
@end

// Main thread. Presents the settings in a sheet over the active window, or
// with activity YES the activity list. from_guest makes the sheet ignore taps
// for a moment, so a program cannot time it under the user's finger. Returns
// NO when Termios is not active or a consent prompt is showing.
BOOL guest_policy_settings_present(BOOL from_guest, BOOL activity);
// The same sheet for the caller to present; closed runs once when the user
// closes it.
UIViewController *guest_policy_settings_controller(BOOL from_guest, BOOL activity, void (^closed)(void));

#endif
