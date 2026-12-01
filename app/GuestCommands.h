#ifndef GUEST_COMMANDS_H
#define GUEST_COMMANDS_H

// Registers the app's built-in guest commands (termios-open, xdg-open,
// termios-notify, termios-keepalive) as native offload handlers and creates
// their placeholders in /usr/local/bin when no file exists there. Call once at
// startup with the root mounted, before the first guest thread starts.
void guest_commands_init(void);

#ifdef __OBJC__
@class NSURL;
// Handles termios:// callback URLs opened by other apps. Returns YES when the
// URL belongs to a guest command. Main thread only.
BOOL guest_commands_handle_url(NSURL *url);
#endif

#endif
