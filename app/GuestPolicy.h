#ifndef GUEST_POLICY_H
#define GUEST_POLICY_H

// The permission broker for guest requests that reach phone features. Every
// handler asks it once, after parsing its arguments and before acting:
//
//     int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_SHORTCUT, shortcut, preview);
//     if (denied)
//         return denied;
//
// The policy lives in one Keychain item that guest programs cannot reach;
// session grants, rate limits and the activity log live in memory. Prompts
// are native and shown only while Termios is active in the foreground. See
// docs/GUEST_POLICY.md.

#include <stdbool.h>
#include "GuestPolicyCore.h"

// Loads the policy, installs the realfs mount policy, the consent prompt and
// the termios permissions command. Call once at startup, after the root is
// mounted and before the first guest thread starts.
void guest_policy_init(void);

// The one entry point. capability names the feature; target is the request's
// key in any spelling the capability accepts (host for URLs, scheme, Shortcut
// name; "" or NULL for capabilities without targets); detail is shown in a
// prompt (full URL, input preview, file size) and may be NULL. Blocks while a
// prompt is open; call from a guest thread. Returns 0 when allowed and
// GUEST_EXIT_DENIED otherwise. Prints nothing.
int guest_policy_request(enum guest_capability capability, const char *target, const char *detail);
// The same, printing "NAME: denied by policy (...)" on fd when denied.
int guest_policy_check(int fd, const char *name, enum guest_capability capability, const char *target,
        const char *detail);
// The same, with a detail made of labelled rows ("Name: value") separated by
// GUEST_POLICY_ROW, each shown on its own line. Values must not contain the
// separator (pass them through guest_clean_line).
int guest_policy_check_rows(int fd, const char *name, enum guest_capability capability, const char *target,
        const char *rows);
// A guest program a request is made for from a thread that is not its own
// (the host bus).
struct guest_requester {
    const char *process; // shown in the prompt as the program
    // Names the program for cooldowns and prompt limits, which are kept per
    // requester (GuestPolicyCore.h); at most GUEST_REQUESTER_MAX - 1 bytes.
    const char *id;
    // Polled while waiting for another prompt and while its own is open;
    // false once the program no longer waits (it canceled, closed, exited):
    // the request then ends as cancelled and its prompt is dismissed. NULL
    // when it cannot tell.
    bool (*wanted)(void *context);
    void *context;
};

// The same as guest_policy_check_rows without printing, for a request made
// for who: the prompt names who->process instead of the calling thread, and
// waits for another program's prompt no longer than such a prompt stays
// open by itself (60 seconds), then reports GUEST_EXIT_BUSY. Blocks like
// guest_policy_request; call from a worker thread, never from the main
// thread or the bus thread.
int guest_policy_request_for(enum guest_capability capability, const char *target, const char *rows,
        const struct guest_requester *who);
// On the thread of a guest_policy_request_for: whether its program stopped
// waiting. For the prompt UI's cancel check.
bool guest_policy_requester_gone(void);
// The scope of the calling thread's next requests (GuestPolicyCore.h,
// session_scoped): for sudo, its terminal and session. "" or NULL: none.
void guest_policy_set_scope(const char *scope);
// Why the calling thread's latest request was denied.
const char *guest_policy_last_denial(void);
// What the last request of this thread that was not allowed and not denied by
// policy said ("too many permission prompts; try again in 12 s"), or "".
const char *guest_policy_last_status(void);

// The command dispatcher's backstop (app/GuestCommandPolicy.c). gate runs
// before a command's handler: a command without a rule is denied, and a
// dispatcher-checked command asks for its capability with the command line
// as the prompt's detail. done runs after the handler, logs a
// handler-checked command that succeeded without asking, and returns status.
int guest_policy_command_gate(const char *command, int argc, char **argv, int fd);
int guest_policy_command_done(const char *command, int status);
// termios web actions on an open session: each one asks for the page the
// session shows now, which may have navigated by itself, like a navigation to
// it (web.local or web.remote by host), so "Allow Once" covers one command.
// A persistent session (saved sign-ins) also needs web.persistent, and its
// prompt says so. Pages without an http or https URL need nothing. Returns 0
// or the status of the refusal.
int guest_policy_request_web_page(const char *url, bool persistent);
// For the web view's navigation delegate (main thread): whether a main-frame
// navigation the page started (link, redirect, script) may go ahead without
// asking. http and https need web.local or web.remote allowed now; about:
// pages pass; anything else is refused. A session grant counts for a persistent
// session only if its question named the saved sign-ins. Asks nothing.
bool guest_policy_web_navigation_allowed(const char *url, bool persistent);
// The same for termios preview, with preview.local and preview.remote.
bool guest_policy_preview_navigation_allowed(const char *url, bool persistent);
// A page in a content web view asks for the camera, the microphone or motion
// sensors (WebKit's WKUIDelegate requests): whether every capability that
// covers what it asks for (camera, record, sensor) is allowed now without a
// prompt. Asks nothing; a refusal goes in the activity log with the page's
// origin host. Main thread or any.
bool guest_policy_web_page_device_allowed(bool camera, bool microphone, bool motion, const char *origin);
// Whether termios download may follow a redirect from the URL it was
// approved for to another: http or https, and the same host or a host the
// download capability allows now without a prompt. Asks nothing.
bool guest_policy_download_redirect_allowed(const char *from, const char *to);
// Whether a request would be allowed now without a prompt; asks nothing,
// records nothing. For state shown in status output.
bool guest_policy_allowed_now(enum guest_capability capability, const char *target);
// Whether the capability is allowed for target at "always" (by its level or
// an allow-list entry), not merely by a session grant. Asks nothing.
bool guest_policy_allowed_always(enum guest_capability capability, const char *target);
// For a command that goes on using a capability after it was allowed (a
// watch, a monitor, a connection): whether it may go on now. without_asking
// is guest_policy_allowed_now(capability, "") taken just after the command
// was allowed. Such a command goes on while that still holds (by the level or
// a session grant); one approved at a prompt goes on until the capability is
// turned off, safe mode included. Asks nothing, records nothing.
bool guest_policy_still_allowed(enum guest_capability capability, bool without_asking);

// For a use that goes on under "Allow All Programs for Now" without new
// requests: something was delivered just now, so the time without use starts
// again. Call it for a real delivery only, never for a check. A grant that has
// ended stays ended.
void guest_policy_used(enum guest_capability capability);

// For a use that was allowed once and goes on for a while, but no longer than
// "Allow All Programs for Now" would: how often such grants have been ended by
// leaving the app or forgotten in Settings. at_request is the count when the calling thread's latest
// request began, before its question; the use ends once the count of now is
// another. Any thread.
unsigned long guest_policy_departures(void);
unsigned long guest_policy_departures_at_request(void);

// Device nodes: 0, or the kernel's _EACCES when denied. Call from open.
int guest_policy_device_open(enum guest_capability capability);

// Dialogs are allowed one at a time: begin returns 0 (allowed) or
// GUEST_EXIT_DENIED after printing why; end must follow every successful
// begin, with cancelled true when the user dismissed the dialog.
int guest_policy_dialog_begin(int fd, const char *name);
void guest_policy_dialog_end(bool cancelled);

#ifdef __OBJC__
#import <Foundation/Foundation.h>

// termios open and xdg-open. Canonicalises text, refuses it with
// GUEST_EXIT_USAGE when it is not a URL that can be opened (other schemes
// need allow_other_schemes, that is -a), and asks for open.web (by host) or
// open.scheme (by scheme). On 0, *url is the canonical URL, which is the URL
// shown in any prompt and the one to open.
int guest_policy_check_open_url(int fd, const char *name, const char *text, bool allow_other_schemes, NSURL **url);
// termios preview: http and https only; preview.local for loopback hosts,
// preview.remote (by host) for everything else. persistent (-p, the web data
// kept between sessions) also needs web.persistent, and the prompt says that
// the page has the saved sign-ins.
int guest_policy_check_preview_url(int fd, const char *name, const char *text, bool persistent, NSURL **url);
// termios web open and goto: web.local for loopback hosts, web.remote (by
// host) for the rest; persistent as for preview. Navigate to *url, the
// canonical URL the prompt showed.
int guest_policy_check_web_url(int fd, const char *name, const char *text, bool persistent, NSURL **url);
// termios download: download (by host). Download *url, the canonical URL.
int guest_policy_check_download_url(int fd, const char *name, const char *text, NSURL **url);
// termios shortcut: the prompt shows the name and the first 200 characters
// of the input.
int guest_policy_check_shortcut(int fd, const char *name, NSString *shortcut, NSString *input);
// Commands that hand over a file: the prompt shows its name and size.
int guest_policy_check_file(int fd, const char *name, enum guest_capability capability, NSString *file,
        unsigned long long size);
#endif

#ifdef __OBJC__
// The program on the calling guest thread as the consent prompt names it
// ("NAME (pid N), started by PARENT (pid M)"), for a banner that says who
// uses the camera or the microphone. Cleaned for display.
NSString *guest_policy_program(void);
#endif

// --- For the prompt UI ---

struct guest_prompt {
    enum guest_capability capability;
    const char *target;      // canonical target, "" when the capability has none
    const char *detail;      // may be NULL
    const char *process;     // command and parent as the guest names them
    bool offer_session;
    bool offer_hold;         // offers "Deny for Now" (GUEST_ANSWER_HOLD)
    bool offer_always;       // offers "Always Allow" (GUEST_ANSWER_ALWAYS; guest_policy_always_change)
    bool always_needs_auth;  // that change needs device owner authentication, as in Settings
    bool needs_auth;         // allowing needs device owner authentication
    bool idn;                // the host is an international domain name
    bool insecure;           // plain http
    bool test;               // from termios permissions test; grants nothing
    bool rows;               // detail holds labelled rows separated by GUEST_POLICY_ROW
    bool saved_signins;      // the page uses the web data kept between sessions
};

// Separates the rows of a detail passed to guest_policy_check_rows.
#define GUEST_POLICY_ROW "\x1e"

// Runs on the requesting guest thread; shows the prompt on the main thread and
// waits for an answer, a timeout or cancellation.
typedef enum guest_answer (*guest_prompt_handler)(const struct guest_prompt *prompt);
void guest_policy_set_prompt_handler(guest_prompt_handler handler, bool (*cancelled)(void));

// --- For the settings screen ---

enum guest_policy_storage {
    GUEST_POLICY_STORED,     // read from the Keychain
    GUEST_POLICY_DEFAULTS,   // nothing stored yet: the table defaults
    GUEST_POLICY_UNREADABLE, // the Keychain item could not be read: safe mode
    GUEST_POLICY_UNSAVED,    // the latest change could not be saved
    GUEST_POLICY_MISSING,    // gone from the Keychain although saved before: safe mode
};

// Copies the current policy.
void guest_policy_copy(struct guest_policy *policy);
// The capability's effective level now (OFF in safe mode); asks nothing.
enum guest_level guest_policy_level_now(enum guest_capability capability);
// Whether safe mode is on; for code that skips work in safe mode, such as
// restoring Files folder mounts at launch.
bool guest_policy_safe_mode(void);
// guest_policy_password_route of the current policy (GuestPolicyCore.h).
bool guest_policy_password_route_now(void);
// Replaces the policy and saves it. The caller authenticates first when
// guest_policy_change_needs_auth says so. Returns false when saving failed;
// the change then applies until Termios quits.
bool guest_policy_apply(const struct guest_policy *policy);
enum guest_policy_storage guest_policy_storage_state(void);
// A sentence about where the policy is stored, for settings.
const char *guest_policy_storage_description(void);
// Reads the stored policy again if it could not be read before or was
// missing although saved before (safe mode until then), and applies it,
// kernel switches included.
void guest_policy_reload_if_unreadable(void);
// Forgets session grants, cooldowns and rate-limit state, and posts
// GuestPolicyChangedNotification; what was allowed once and goes on ends too.
void guest_policy_clear_session(void);
// Ends the "Allow for This Session" grants (not those of self-test mode), as
// when the app goes to the background, and posts
// GuestPolicyChangedNotification so standing uses end too.
void guest_policy_end_session_grants(void);
// Self-test mode only (app/SelfTest.m, which a launch argument turns on):
// adds the session grant that "Allow for This Session" would add, for the
// unattended run. Like that grant it counts only where the level is session,
// never in safe mode, and ends when Termios quits. Logged and recorded in the
// activity list. False for an unknown capability or an invalid target.
bool guest_policy_self_test_grant(enum guest_capability capability, const char *target);
// termios permissions test is refused unless the user turned this on in
// settings; it is off at every launch.
bool guest_policy_test_requests_enabled(void);
void guest_policy_set_test_requests_enabled(bool enabled);
// Runs one request as a test: the real decision and prompt, but nothing is
// granted or recorded except the activity entry. Returns the same as
// guest_policy_request and sets *prompted.
int guest_policy_test_request(enum guest_capability capability, const char *target, const char *detail,
        bool *prompted);

#ifdef __OBJC__
// Posted on the main thread when the policy changes.
extern NSNotificationName const GuestPolicyChangedNotification;
// The policy as JSON-compatible objects, for termios permissions.
NSDictionary *guest_policy_status(void);
// The Keychain item's format; exposed for tests.
NSData *guest_policy_encode(const struct guest_policy *policy);
bool guest_policy_decode(NSData *data, struct guest_policy *policy);
#endif

#endif
