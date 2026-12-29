#ifndef GUEST_COMMANDS_SUPPORT_H
#define GUEST_COMMANDS_SUPPORT_H

// Shared helpers for the built-in guest commands. Handlers run on the calling
// guest thread; UIKit work goes through guest_run_ui on the main thread.

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdbool.h>
#include <stddef.h>
#import "GuestPure.h"

#define GUEST_EXIT_USAGE 2
#define GUEST_EXIT_BACKGROUND 3
#define GUEST_EXIT_TIMEOUT 4
#define GUEST_EXIT_DENIED 5 // denied by policy (docs/GUEST_POLICY.md)
#define GUEST_EXIT_BUSY 6
#define GUEST_EXIT_UI_FAILED 100 // internal: reported as 1
#define GUEST_EXIT_UI_LOST 101   // internal: reported as 1
#define GUEST_UI_DEFAULT_TIMEOUT 600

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
int guest_permissions_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_web_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_pick_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_camera_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_contacts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_scan_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_ocr_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_barcode_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_torch_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_brightness_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_audio_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_sensor_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_network_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_auth_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_secret_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_record_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_listen_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_voices_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_location_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // LocationDevice.m
int guest_ble_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // GuestBluetooth.m
int guest_media_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_midi_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // GuestMidi.m
int guest_download_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_serve_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_facts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_clipboard_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_convert_image_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_diff_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_ssh_key_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // HostBusAgent.m
int guest_toast_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // GuestBanner.m
int guest_sms_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd); // GuestShare.m
// Offers a temporary copy (from guest_copy_to_temporary) to another app, as
// termios open-in does; the copy is removed afterwards.
int guest_open_in_copy(NSURL *copy, double timeout, int stderr_fd, const char *name);
// Compiles the web sessions' content rules; call once at startup.
void guest_web_prepare(void);
@class WKWebView;
// Main thread: runs a guest script once in the page's world (see GuestWeb.m).
void guest_web_evaluate(WKWebView *view, NSString *script, void (^done)(id value, NSError *error));

// Interface versions of the guest commands, by subcommand name.
NSDictionary<NSString *, NSNumber *> *guest_command_versions(void);
NSDictionary<NSString *, NSArray<NSString *> *> *guest_command_features(void);
#define GUEST_FEATURES_VERSION 1
// Commands refuse more arguments than this (status 2).
#define GUEST_ARGUMENT_LIMIT 1024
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
// True when the guest's own stdout is a terminal (a character device).
bool guest_stdout_is_terminal(void);
// True when the guest's own stdout is a pipe whose reader is gone, such as
// after "| head -n 1" has read its line. Output the command still writes is
// discarded, so a command that streams until interrupted asks this as it
// goes and ends, as a program ended by SIGPIPE would.
bool guest_stdout_reader_gone(void);
// Writes a one-shot reply on the command's own thread. The reader may stop
// reading: it waits for room only until the command is cancelled (what fits
// is still written after Ctrl-C). Output that goes on for as long as the
// command runs goes through a GuestPendingOutput instead. False when not
// everything was written.
bool guest_print_data(int fd, NSData *data);
// Writes one JSON object followed by a newline, as guest_print_data does.
void guest_print_json(int fd, NSDictionary *object);
// dprintf for a command's stdout and stderr, written as guest_print_data
// writes: the length written, or -1 when not everything was.
int guest_printf(int fd, const char *format, ...) __attribute__((format(printf, 2, 3)));
// The app's audio session has one kind of user at a time: speech (any number
// of queued utterances) or one recording. A claim fails while the other kind,
// or another recording, holds it; each successful claim is released once.
bool guest_audio_claim(bool recording);
void guest_audio_release(void);
// Reads a host descriptor to the end, up to limit bytes; nil on error or overflow.
NSData *guest_read_fd(int fd, size_t limit);

// Main thread only: the top view controller of the active foreground window,
// or nil when the app is not active in the foreground.
UIViewController *guest_presenter(void);
// Guest thread: true once the app is active in the foreground, waiting up to
// settle seconds while it is only briefly inactive.
bool guest_foreground(double settle);
// Runs block on the main thread and waits up to seconds for it; false on
// timeout, in which case the block may still run later, so it must only touch
// objects it retains. Use instead of dispatch_sync from guest threads.
bool guest_on_main(double seconds, void (^block)(void));
// As guest_on_main, but on timeout the block never runs later: true when it
// ran (also if it ran while the wait was giving up), false when it never
// will. For a block that adds something only the caller can take away.
bool guest_on_main_or_never(double seconds, void (^block)(void));

// Starts UI on the main thread and waits for it to call finish (on the main
// thread) with an exit status. Guest UI is shown one at a time; presentation
// waits briefly while the app is inactive or another sheet is animating.
// start returns the view controller it presented (nil when there is none to
// track), which is dismissed if the timeout (seconds, <= 0 for none) expires
// or the command is cancelled; the status is reported after the dismissal.
// tick, if not NULL, runs on the guest thread about every 0.1 s while waiting.
// Prints the message for, and returns, GUEST_EXIT_BACKGROUND, GUEST_EXIT_BUSY,
// GUEST_EXIT_TIMEOUT, or 1 when UIKit refused the presentation.
typedef UIViewController *(^guest_ui_start)(UIViewController *presenter, void (^finish)(int status));
int guest_run_ui(double seconds, int stderr_fd, const char *name, guest_ui_start start, void (^tick)(void));

// Files named by a command argument: guest paths, absolute or relative to the
// guest working directory, opened only through the guest VFS (bind mounts
// included), so symlinks and metadata behave as in the guest. Call these on
// the guest thread. On failure they return nil/false and set *error, which
// names the guest path.
NSData *guest_read_file(const char *path, size_t limit, NSString **error);
bool guest_write_file(const char *path, NSData *data, NSString **error);
// Writes a new file beside path and renames it over path, so path is either
// the old file or the whole new one. A symlink, or anything else that is
// not a regular file, is written through in place as cp does, and so is a
// file in a directory where nothing new may be created. If Termios stops
// mid-write, a PATH.termios-XXXXXXXX file can be left beside it.
bool guest_replace_file(const char *path, NSData *data, NSString **error);
// True while a guest command shows a sheet or alert (guest_run_ui), when a
// second one would be refused with GUEST_EXIT_BUSY. Any thread.
bool guest_ui_busy(void);
// Copies a host file into the guest at path, through the guest VFS.
bool guest_copy_into_guest(NSURL *source, const char *path, NSString **error);
// True when something exists at path in the guest (symlinks not followed).
bool guest_exists(const char *path);
// True when path is a directory in the guest.
bool guest_is_directory(const char *path);
// Copies the file to a new directory under the app's temporary directory and
// returns its URL; remove it with guest_remove_temporary when done.
NSURL *guest_copy_to_temporary(const char *path, NSString **error);
void guest_remove_temporary(NSURL *url);

#endif
