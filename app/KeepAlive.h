#ifndef KEEPALIVE_H
#define KEEPALIVE_H

// Background keep-alive coordinator: chooses and combines the mechanisms that
// keep TermiOS running in the background (location, audio, iOS 26 continued
// processing, short background tasks), tracks busy jobs, records suspensions
// and terminations, and reports memory pressure to the guest. Its files are
// visible to the guest under /run/termios. See docs/BACKGROUND.md.

#include <stdbool.h>

// At startup in -boot, with the root mounted and before guest_commands_init:
// mounts /run/termios, reads why the previous run ended, starts the gap
// detector and registers termios-keepalive and termios-notify (these replace
// the older handlers of the same names, which then fail to register) and
// installs termios-busy, termios-wake-lock and termios-wake-unlock as scripts.
void keepalive_boot(void);

#ifdef __OBJC__
#import <Foundation/Foundation.h>
// In application:didFinishLaunchingWithOptions:, before it returns: sets the
// notification delegate, registers background tasks and MetricKit, and
// restores the keep-alive when the user asked for that.
void keepalive_did_finish_launching(NSDictionary *launchOptions);
#endif

// Command handlers with the legacy native offload signature, for the termios
// SUBCOMMAND dispatcher.
int keepalive_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int notify_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

// True when any mechanism is holding the app alive (for termios info).
bool keepalive_held(void);

#endif
