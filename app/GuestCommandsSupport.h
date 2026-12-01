#ifndef GUEST_COMMANDS_SUPPORT_H
#define GUEST_COMMANDS_SUPPORT_H

// Shared helpers for the built-in guest commands. Handlers run on the calling
// guest thread; UIKit work goes through guest_run_ui on the main thread.

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdbool.h>
#include <stddef.h>

#define GUEST_EXIT_USAGE 2
#define GUEST_EXIT_BACKGROUND 3
#define GUEST_EXIT_TIMEOUT 4

// Handlers (legacy native offload signature).
int guest_info_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_haptic_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_say_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_dialog_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_share_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_open_in_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_shortcut_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_preview_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_install_ipa_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

// The command's name, from argv[0].
const char *guest_command_name(char **argv);
// True when argv[1] is -h; the caller prints its usage to stdout and exits 0.
bool guest_wants_help(int argc, char **argv);
// Guest arguments need not be UTF-8; never returns nil.
NSString *guest_string(const char *argument);
// Parses a non-negative number of seconds; false if the text is not one.
bool guest_parse_seconds(const char *text, double *seconds);
// Waits on a semaphore; seconds <= 0 waits without a limit. Returns false on
// timeout, and early when a guest signal cancels the command.
bool guest_wait(dispatch_semaphore_t semaphore, double seconds);
// True once Ctrl-C, SIGTERM, SIGHUP, SIGQUIT or SIGKILL has cancelled the
// running command; it then exits with 128 plus the signal number.
bool guest_cancelled(void);
// Runs a command handler with guest signals delivered as cancellation.
int guest_run_cancellable(int (*handler)(int, char **, int, int, int), int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd);
// Opens a URL with the system; 0 when opened, 1 when declined, or
// GUEST_EXIT_TIMEOUT without an answer within seconds.
int guest_open_url(NSURL *url, double seconds);
// Percent-encodes everything except unreserved characters, for query values
// that may contain '&', '=', '?' or whole URLs.
NSString *guest_query_value(NSString *value);
// Writes one JSON object followed by a newline.
void guest_print_json(int fd, NSDictionary *object);
// Reads a host descriptor to the end, up to limit bytes; nil on error or overflow.
NSData *guest_read_fd(int fd, size_t limit);

// Main thread only: the view controller to present from, or nil when the app
// is not active in the foreground.
UIViewController *guest_presenter(void);

// Starts UI on the main thread and waits for it to call finish (on the main
// thread) with an exit status. start returns the view controller it presented,
// which is dismissed if the timeout (seconds, <= 0 for none) expires first.
// Returns the status, GUEST_EXIT_BACKGROUND when the app is not in the
// foreground, or GUEST_EXIT_TIMEOUT.
typedef UIViewController *(^guest_ui_start)(UIViewController *presenter, void (^finish)(int status));
int guest_run_ui(double seconds, guest_ui_start start);

// Files named by a command argument. Arguments that began with "/" arrive as
// host paths; those inside the root filesystem are mapped back to guest paths
// and accessed through the guest VFS, so symlinks and metadata behave as in
// the guest. Bind-mounted host directories are accessed directly. Call these
// on the guest thread. On failure they return nil/false and set *error.
NSData *guest_read_file(const char *argument, size_t limit, NSString **error);
bool guest_write_file(const char *argument, NSData *data, NSString **error);
// Copies the file to a new directory under the app's temporary directory and
// returns its URL; remove it with guest_remove_temporary when done.
NSURL *guest_copy_to_temporary(const char *argument, NSString **error);
void guest_remove_temporary(NSURL *url);

#endif
