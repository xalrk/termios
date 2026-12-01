#ifndef GUEST_COMMANDS_H
#define GUEST_COMMANDS_H

// Registers the app's built-in guest commands (the termios command, its
// hyphenated aliases such as termios-open, and xdg-open) as native offload
// handlers and creates their placeholders in /usr/local/bin when no file
// exists there. Also removes temporary copies left by an earlier session.
// Call once at startup with the root mounted, before the first guest thread
// starts.
void guest_commands_init(void);

#ifdef __OBJC__
@class NSURL;
// Handles termios:// callback URLs opened by other apps. Returns YES when the
// URL belongs to a guest command. Main thread only.
BOOL guest_commands_handle_url(NSURL *url);
// Hands background URL session events for termios download to the commands;
// returns NO when the session is not theirs. Main thread only.
BOOL guest_downloads_handle_events(NSString *identifier, void (^completion)(void));
#endif

#endif
