// Developer mode: changing and testing the app's guest scripts and its
// terminal page from the phone, with no rebuild. See app/DevMode.m for the
// design and docs/DEVELOPER_MODE.md for the guide.

#ifndef DEV_MODE_H
#define DEV_MODE_H

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#define TERMIOS_DEV_MODE 1

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdbool.h>
#include <stddef.h>

NS_ASSUME_NONNULL_BEGIN

// Posted on the main thread when a setting or the state of the terminal
// page changes, and when there is a new notice to show.
extern NSString *const DevModeChangedNotification;

// --- Settings (main thread) ---

// The stored switches; dev_mode_is_active also needs safe mode off and an
// ordinary launch.
BOOL dev_mode_setting(void);
BOOL dev_mode_frontend_setting(void);
BOOL dev_mode_is_active(void);
// Only after the settings screen's confirmation and device owner
// authentication when turning on. Turning developer mode off turns the page
// switch off too.
void dev_mode_set(BOOL on);
void dev_mode_set_frontend(BOOL on);
// Back to the bundled terminal page in every window, at once: the page
// switch off and every terminal page loaded again. Needs nothing.
void dev_mode_use_bundled_page(void);

// --- Launch ---

// Called from FsInitialize with the guest root mounted. Returns false when
// developer mode has nothing to do, and the overlay is applied as without
// it; true when it applied the overlay itself, keeping or restoring edits.
bool dev_mode_boot(void);

// Installs a file the app manages (native_command_install_managed), unless
// developer mode keeps an edited copy there.
void dev_mode_install_managed(const char *path, const void *content, size_t length, bool executable);
// From GuestCommands.m: the content the app installs at one of its managed
// paths (the termios command, the self-test, the compatibility scripts), or
// nil for any other path.
NSData *_Nullable guest_commands_managed_file(const char *path);

// --- The termios dev command ---

int dev_mode_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

// --- Terminal page (main thread; Terminal.m) ---

// Lets a terminal web view load the page from the guest (the termios-dev
// scheme). Call on every terminal configuration.
void dev_frontend_configure(WKWebViewConfiguration *configuration);
// Loads the page from the guest into webView and returns YES, or returns NO
// when the bundled page is to be loaded (the caller loads it, at bundledURL).
// Says so when the page from the guest was asked for but cannot be used.
BOOL dev_frontend_load(WKWebView *webView, NSURL *bundledURL);
// Whether webView was last asked to load the page from the guest.
BOOL dev_frontend_showing_guest(WKWebView *webView);
// The page from the guest did not load: the bundled page is used until
// termios dev frontend reload or the setting changes, and a notice says why.
void dev_frontend_failed(NSString *reason);
// Whether a navigation in a terminal web view may go ahead.
BOOL dev_frontend_navigation_allowed(WKWebView *webView, WKNavigationAction *action);

// Adds the developer mode marker and notice line to a terminal screen, above
// terminalView. They stay outside the terminal page.
void dev_mode_attach(UIViewController *controller, UIView *terminalView);

NS_ASSUME_NONNULL_END

#endif
#endif
