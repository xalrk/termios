#ifndef GUEST_POLICY_CORE_H
#define GUEST_POLICY_CORE_H

// Decision logic for guest requests that reach phone features: the
// capability table, policy levels, session grants, rate limits, URL
// canonicalisation and display escaping. Plain C with no platform calls, so
// it builds and is tested on any host; GuestPolicy.m adds storage, locking
// and prompts. None of these functions lock; callers serialise access.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Exit statuses of a request (the shared convention of the guest commands):
// 3 Termios was not in the foreground for a prompt, 4 nobody answered the
// prompt, 5 denied by policy (retrying does not help), 6 another permission
// prompt stayed open, 7 rate limit: try again later (the wait is printed).
#define GUEST_EXIT_BACKGROUND 3
#define GUEST_EXIT_TIMEOUT 4
#define GUEST_EXIT_DENIED 5
#define GUEST_EXIT_BUSY 6
#define GUEST_EXIT_LATER 7

enum guest_capability {
    GUEST_CAP_INFO,
    GUEST_CAP_HAPTIC,
    GUEST_CAP_SAY,
    GUEST_CAP_NOTIFY,
    GUEST_CAP_DIALOG,
    GUEST_CAP_SHARE,
    GUEST_CAP_OPEN_IN,
    GUEST_CAP_OPEN_WEB,
    GUEST_CAP_OPEN_SCHEME,
    GUEST_CAP_SHORTCUT,
    GUEST_CAP_CLIPBOARD_READ,
    GUEST_CAP_CLIPBOARD_WRITE,
    GUEST_CAP_LOCATION,
    GUEST_CAP_KEEPALIVE,
    GUEST_CAP_PREVIEW_LOOPBACK,
    GUEST_CAP_PREVIEW_REMOTE,
    GUEST_CAP_INSTALL,
    GUEST_CAP_AUTOMATION,
    // Newer subcommands; their defaults are provisional (docs/GUEST_POLICY.md).
    GUEST_CAP_AUTH,
    GUEST_CAP_SECRET,
    GUEST_CAP_PHOTOS,
    GUEST_CAP_CAMERA,
    GUEST_CAP_CONTACTS,
    GUEST_CAP_SPEECH,
    GUEST_CAP_RECORD,
    GUEST_CAP_DOWNLOAD,
    GUEST_CAP_VISION,
    GUEST_CAP_TORCH,
    GUEST_CAP_BRIGHTNESS,
    GUEST_CAP_AUDIO,
    GUEST_CAP_SENSOR,
    GUEST_CAP_NETWORK,
    GUEST_CAP_FILES_PICK,
    GUEST_CAP_FILES_MOUNT,
    GUEST_CAP_FILES_EXPORT,
    GUEST_CAP_QUICKLOOK,
    GUEST_CAP_BUSY,
    GUEST_CAP_NOTIFY_ASK,
    GUEST_CAP_WEB_LOCAL,
    GUEST_CAP_WEB_REMOTE,
    GUEST_CAP_SERVE,
    // Inbound: the Shortcuts actions that run guest commands, and those runs
    // while the phone is locked.
    GUEST_CAP_SHORTCUTS_RUN,
    GUEST_CAP_SHORTCUTS_LOCKED,
    // Inbound: the Queue Job action, which queues a job for termios jobd.
    GUEST_CAP_SHORTCUTS_JOBS,
    // A switch for the kernel's socket policy: guest connections to the
    // phone's own device services (fs/net_policy.h). Never asked at a request.
    GUEST_CAP_DEVICE_SERVICES,
    // A switch for the kernel's listening policy: guest servers reachable
    // from the network (fs/net_policy.h). Never asked at a request.
    GUEST_CAP_NET_LISTEN,
    // Host bus SSH agent (docs/HOST_BUS.md): never session or always.
    GUEST_CAP_SSH_SIGN,
    GUEST_CAP_SSH_KEY,
    // termios jit-exec (docs/JIT_LANE.md): guest-supplied code in a web view.
    GUEST_CAP_JIT,
    // termios midi: instruments connected to the phone, both directions.
    GUEST_CAP_MIDI,
    // termios web open --persistent and termios preview -p: pages with the
    // web data kept between sessions, sign-ins included. A switch, off by
    // default; the host prompts of those commands say so as well.
    GUEST_CAP_WEB_PERSISTENT,
    // termios ble: Bluetooth LE devices near the phone, both directions.
    GUEST_CAP_BLUETOOTH,
    // termios camera --capture: a photo with no camera screen and no tap.
    GUEST_CAP_CAMERA_CAPTURE,
    // termios contacts --all: the whole address book, without a picker.
    GUEST_CAP_CONTACTS_LIST,
    // sudo: one command as root, approved with Face ID, Touch ID or the
    // passcode (app/GuestSudo.m).
    GUEST_CAP_ADMIN,
    GUEST_CAP_COUNT,
};

enum guest_level {
    GUEST_LEVEL_OFF,
    GUEST_LEVEL_ASK,     // ask every time
    GUEST_LEVEL_SESSION, // ask once per session (per target for listed kinds)
    GUEST_LEVEL_ALWAYS,
    GUEST_LEVEL_COUNT,
};
#define GUEST_LEVEL_BIT(level) (1u << (level))

// What the target of a request names, for capabilities with allow-lists.
enum guest_key_kind {
    GUEST_KEY_NONE,
    GUEST_KEY_HOST,
    GUEST_KEY_SCHEME,
    GUEST_KEY_NAME,
};

struct guest_capability_info {
    const char *id;      // stable identifier, such as "open.web"
    const char *group;   // coarse name shared by finer capabilities, such as "open"
    const char *title;   // shown in settings and prompts
    const char *summary; // one sentence for settings
    enum guest_level default_level;
    unsigned levels;     // GUEST_LEVEL_BIT set the capability can be set to
    enum guest_key_kind key_kind;
    unsigned key_levels; // levels an allow-list entry can have; 0: no list
    bool list_only;      // only targets on the allow-list are ever allowed
    bool offer_session;  // the prompt offers "Allow for this session"
    // A session grant covers only requests with the same scope (the one
    // terminal and its session that approved it, GUEST_SCOPE_MAX); a request
    // without a scope is never covered by one and never offered one.
    bool session_scoped;
    bool auth_always;    // setting ALWAYS needs device owner authentication
    bool auth_every_use; // every grant needs device owner authentication
    // The prompt offers only Deny and Confirm (sudo): a refusal refuses that
    // one request and leaves no hold and no cooldown; nothing beyond the one
    // use is ever offered.
    bool confirm_only;
    bool safe_mode;      // stays available in safe mode
    double rate;         // tokens per second; 0: no rate limit
    double burst;        // bucket size
};

const struct guest_capability_info *guest_capability_get(enum guest_capability capability);
// -1 for an unknown identifier.
int guest_capability_from_id(const char *id);
const char *guest_level_id(enum guest_level level);
// Levels are ordered from the most restrictive (off) to always.
const char *guest_level_title(enum guest_level level);
int guest_level_from_id(const char *id);

// --- Policy (persistent) ---

#define GUEST_POLICY_KEY_MAX 256
#define GUEST_POLICY_LIST_MAX 64
#define GUEST_POLICY_LISTS 6

struct guest_policy_entry {
    char key[GUEST_POLICY_KEY_MAX];
    uint8_t level;
};

struct guest_policy_list {
    unsigned count;
    struct guest_policy_entry entries[GUEST_POLICY_LIST_MAX];
};

struct guest_policy {
    bool safe_mode;
    uint8_t levels[GUEST_CAP_COUNT];
    struct guest_policy_list lists[GUEST_POLICY_LISTS];
};

// The table defaults: no safe mode, empty allow-lists.
void guest_policy_defaults(struct guest_policy *policy);
// Index into policy->lists, or -1 for a capability without an allow-list.
int guest_policy_list_index(enum guest_capability capability);
// False when the capability cannot have that level.
bool guest_policy_set_level(struct guest_policy *policy, enum guest_capability capability,
        enum guest_level level);
// Canonicalises key for the capability's key kind into out; false when it is
// not a valid key (or a hard-denied scheme).
bool guest_policy_canonical_key(enum guest_capability capability, const char *key, char *out, size_t size);
// Adds or replaces an entry after canonicalising key; false when the key or
// level is not valid for the capability or the list is full.
bool guest_policy_set_entry(struct guest_policy *policy, enum guest_capability capability,
        const char *key, enum guest_level level);
bool guest_policy_remove_entry(struct guest_policy *policy, enum guest_capability capability, const char *key);
// The entry's level, or -1 when key (already canonical) is not listed.
int guest_policy_entry_level(const struct guest_policy *policy, enum guest_capability capability,
        const char *key);
// Whether changing from one policy to the other grants something new that
// needs device owner authentication: safe mode turned off, or an ALWAYS level
// or entry added for a capability marked auth_always.
bool guest_policy_change_needs_auth(const struct guest_policy *from, const struct guest_policy *to);
// The level a request meets before any target is known: OFF in safe mode
// (except info and haptic); for a list-only capability the most permissive
// entry, or OFF when the list is empty; otherwise the capability's level.
enum guest_level guest_policy_effective_level(const struct guest_policy *policy, enum guest_capability capability);

// Whether the Linux password may make a user root (sudo hands over to doas,
// and the doas rule exists): only when "Administrator commands" is set to
// Off, and never in safe mode, which turns every capability off but must not
// open this other way to root.
#define GUEST_POLICY_PASSWORD_ROUTE 1
bool guest_policy_password_route(const struct guest_policy *policy);
// "Always Allow" on a prompt makes the same change Settings offers: for a
// capability with an allow-list, an ALWAYS entry for the request's target
// (where the list allows one); for any other capability, the level ALWAYS
// (where the capability allows it). Never for a capability marked
// confirm_only, auth_every_use or session_scoped, and never for a target no
// setting can allow. key is the request's canonical key.
enum guest_always_change {
    GUEST_ALWAYS_NONE,   // not offered
    GUEST_ALWAYS_LEVEL,  // the capability's level becomes ALWAYS
    GUEST_ALWAYS_ENTRY,  // the target's allow-list entry becomes ALWAYS
};
enum guest_always_change guest_policy_always_change(enum guest_capability capability, const char *key);
// Applies that change to policy; false when it is not offered, or in safe
// mode, or the list is full. The caller authenticates first when
// guest_policy_change_needs_auth says so, as for any change in Settings.
bool guest_policy_set_always(struct guest_policy *policy, enum guest_capability capability, const char *key);

// The level of a coarse group: the most restrictive effective level among its
// capabilities that are not OFF, or OFF when all of them are. -1 when no
// capability has that group.
int guest_policy_group_level(const struct guest_policy *policy, const char *group);

// --- Session (in memory) ---

#define GUEST_SESSION_GRANTS 256
#define GUEST_SESSION_COOLDOWNS 32
#define GUEST_PROMPT_COOLDOWN_SECONDS 30.0
#define GUEST_DIALOG_CANCELS 3
#define GUEST_DIALOG_CANCEL_WINDOW 60.0
#define GUEST_DIALOG_BACKOFF_SECONDS 60.0

struct guest_bucket {
    bool started;
    double tokens;
    double updated;
};

// "Allow for this session" covers every guest program (for a capability
// marked session_scoped, every request in the same scope) and ends when the app
// goes to the background (guest_session_end_grants) or when it has not been
// used for GUEST_SESSION_IDLE_SECONDS, whichever comes first. A lasting grant
// (self-test mode) ends only with guest_session_reset.
// "Deny for now" (a hold) is kept in the same table and ends by the same
// rule: at the background, or after GUEST_SESSION_IDLE_SECONDS without a
// request for it. While it lasts every program is refused without a prompt,
// unless the level is ALWAYS; an allowed use ends it.
#define GUEST_SESSION_IDLE_SECONDS (15.0 * 60.0)
// A grant of a capability marked session_scoped covers only requests made
// with the same scope: for sudo, one terminal and its session. A lasting
// grant (self-test mode) without a scope covers every scope.
#define GUEST_SCOPE_MAX 64

struct guest_session_grant {
    uint8_t capability;
    bool lasting;
    bool hold;        // "Deny for now" rather than a grant
    bool hold_logged; // a refusal under this hold is already in the activity log
    bool saved_signins; // its question said that the page has the saved sign-ins
    char key[GUEST_POLICY_KEY_MAX];
    char scope[GUEST_SCOPE_MAX]; // "" for a hold and for unscoped capabilities
    double last_used;
};

// Requests made for one guest program by an app service (the host bus) name
// it with a requester id. Its cooldowns and its prompt rate are its own, so
// one program's denials and prompts never hold back another's prompts; a
// shared, more generous bucket for all such programs remains as a backstop,
// whose last token is kept for a program that has not prompted recently.
// The host bus names a program by its executable path, so the forks and
// connections of one program share one id.
// Requests with requester "" (the guest commands) use the session's own
// bucket and cooldowns, as before.
#define GUEST_REQUESTER_MAX 272 // "exe:" and an executable path of up to 255 bytes
#define GUEST_SESSION_REQUESTERS 32
#define GUEST_REQUESTER_PROMPT_RATE (1.0 / 10.0)
#define GUEST_REQUESTER_PROMPT_BURST 3.0
#define GUEST_BACKSTOP_PROMPT_RATE (1.0 / 2.0)
#define GUEST_BACKSTOP_PROMPT_BURST 10.0
// A requester that prompted within this many seconds cannot take the
// backstop's last token: it is kept for one that has not.
#define GUEST_REQUESTER_RECENT_SECONDS 60.0

struct guest_cooldown {
    uint8_t capability;
    char key[GUEST_POLICY_KEY_MAX];
    char requester[GUEST_REQUESTER_MAX];
    double until;
};

struct guest_requester_bucket {
    char id[GUEST_REQUESTER_MAX];
    struct guest_bucket prompts;
};

struct guest_session {
    unsigned grant_count;
    unsigned grant_next; // replaced first when the table is full
    struct guest_session_grant grants[GUEST_SESSION_GRANTS];
    unsigned cooldown_next;
    struct guest_cooldown cooldowns[GUEST_SESSION_COOLDOWNS];
    struct guest_bucket buckets[GUEST_CAP_COUNT];
    struct guest_bucket prompts;
    unsigned requester_next;
    struct guest_requester_bucket requesters[GUEST_SESSION_REQUESTERS];
    struct guest_bucket backstop;
    unsigned dialogs_open;
    double dialog_cancels[GUEST_DIALOG_CANCELS];
    unsigned dialog_cancel_next;
    double dialog_blocked_until;
};

void guest_session_reset(struct guest_session *session);
// Whether a grant for capability and key is in force at now.
bool guest_session_has_grant(const struct guest_session *session, enum guest_capability capability,
        const char *key, double now);
void guest_session_add_grant(struct guest_session *session, enum guest_capability capability, const char *key,
        double now, bool lasting);
// Ends every grant and hold except lasting grants: the app went to the
// background.
void guest_session_end_grants(struct guest_session *session);
// Something was delivered under the grant for capability and key without a new
// request, as a position to a program that reads on: its idle period starts
// again. A grant that has ended stays ended, and a hold is not touched.
void guest_session_grant_used(struct guest_session *session, enum guest_capability capability, const char *key,
        double now);
// The policy changed: ends the grants and holds of each capability whose level
// changed, and of each target whose allow-list entry was added, removed, or
// changed; the others stay, and lasting grants do. A changed switch for the
// saved sign-ins takes them out of every grant. True when anything about
// levels or entries is different, also when no grant was in force.
bool guest_session_policy_changed(struct guest_session *session, const struct guest_policy *from,
        const struct guest_policy *to);
// Whether a "Deny for now" hold for capability and key is in force at now.
bool guest_session_has_hold(const struct guest_session *session, enum guest_capability capability,
        const char *key, double now);
// A request was refused under a hold: the hold's idle period starts again.
// True for the first such refusal of the hold, which goes in the activity
// log; later ones do not.
bool guest_session_hold_refused(struct guest_session *session, enum guest_capability capability,
        const char *key, double now);

// --- Decisions ---

enum guest_verdict {
    GUEST_VERDICT_DENY,
    GUEST_VERDICT_ALLOW,
    GUEST_VERDICT_PROMPT,
};

enum guest_reason {
    GUEST_REASON_ALWAYS,        // allowed: level or entry is ALWAYS
    GUEST_REASON_SESSION,       // allowed: session grant
    GUEST_REASON_ASK,           // prompt: level or entry is ASK
    GUEST_REASON_ASK_SESSION,   // prompt: level or entry is SESSION, no grant yet
    GUEST_REASON_OFF,           // denied: level or entry is OFF
    GUEST_REASON_NOT_LISTED,    // denied: list-only capability, target not listed
    GUEST_REASON_HARD_DENIED,   // denied: scheme no setting can enable
    GUEST_REASON_SAFE_MODE,     // denied: safe mode
    GUEST_REASON_RATE_LIMITED,  // denied: token bucket empty
    GUEST_REASON_PROMPT_LIMIT,  // denied: too many prompts
    GUEST_REASON_COOLDOWN,      // denied: the user just denied this target
    GUEST_REASON_DIALOG_BUSY,   // denied: another dialog is open
    GUEST_REASON_DIALOG_BACKOFF,// denied: too many cancelled dialogs
    GUEST_REASON_INVALID,       // denied: target is not valid for the capability
    GUEST_REASON_HELD,          // denied: the user chose "Deny for now"
    GUEST_REASON_COUNT,
};

const char *guest_reason_text(enum guest_reason reason);

struct guest_decision {
    enum guest_verdict verdict;
    enum guest_reason reason;
    bool offer_session; // with GUEST_VERDICT_PROMPT
    bool offer_hold;    // with GUEST_VERDICT_PROMPT: "Deny for now" (not when the level is ALWAYS, nor
                        // for a capability marked confirm_only)
    bool offer_always;  // with GUEST_VERDICT_PROMPT: "Always Allow" (guest_policy_always_change)
    bool needs_auth;    // allowing needs device owner authentication
    double retry_after; // with RATE_LIMITED, PROMPT_LIMIT or DIALOG_BACKOFF: seconds until it would pass
};

// Decides without changing any state. key must already be canonical for the
// capability ("" for capabilities without keys). now is in seconds on any
// monotonic clock.
struct guest_decision guest_policy_decide(const struct guest_policy *policy, const struct guest_session *session,
        enum guest_capability capability, const char *key, double now);
// The same for a request made for the program requester names (see
// GUEST_REQUESTER_MAX); "" or NULL is guest_policy_decide. An id longer than
// GUEST_REQUESTER_MAX - 1 is invalid.
struct guest_decision guest_policy_decide_for(const struct guest_policy *policy, const struct guest_session *session,
        enum guest_capability capability, const char *key, const char *requester, double now);
// The same for a request made in scope (see session_scoped; "" or NULL: no
// scope). A scope longer than GUEST_SCOPE_MAX - 1 is invalid.
struct guest_decision guest_policy_decide_scoped(const struct guest_policy *policy,
        const struct guest_session *session, enum guest_capability capability, const char *key, const char *requester,
        const char *scope, double now);
// The same for a page that uses the saved sign-ins (termios web open
// --persistent, termios preview -p): an ALWAYS allow-list entry counts as
// ASK, so such a request asks, and Always Allow is not offered. An entry or a
// session grant made for a page without sign-ins never covers one with them; a
// session grant made for one with them covers both.
struct guest_decision guest_policy_decide_signed_in(const struct guest_policy *policy,
        const struct guest_session *session, enum guest_capability capability, const char *key, const char *requester,
        const char *scope, bool saved_signins, double now);

enum guest_answer {
    GUEST_ANSWER_DENY,
    GUEST_ANSWER_ONCE,
    GUEST_ANSWER_SESSION,
    GUEST_ANSWER_TIMEOUT,     // nobody answered in time
    GUEST_ANSWER_UNAVAILABLE, // the app was not in the foreground, or no prompt UI
    GUEST_ANSWER_CANCELLED,   // the requesting command was cancelled by a signal
    GUEST_ANSWER_AUTH_FAILED, // the user allowed but device owner authentication failed
    GUEST_ANSWER_HOLD,        // "Deny for now": refused, and no prompt for it until the hold ends
    GUEST_ANSWER_ALWAYS,      // "Always Allow": allowed, and the policy changed to allow it from now on
};

const char *guest_answer_text(enum guest_answer answer);

// Records the outcome: consumes a rate-limit token when allowed, adds a
// session grant for GUEST_ANSWER_SESSION (an allowed use without a prompt
// counts as a use of the grant in force), starts a hold for GUEST_ANSWER_HOLD
// (any allowed use ends a hold), starts a cooldown when a prompt was denied
// or timed out (neither for a capability marked confirm_only), and counts
// prompts. GUEST_ANSWER_ALWAYS records like GUEST_ANSWER_ONCE: the caller
// changes the policy. prompted is false for decisions
// that needed no prompt (answer is ignored then).
void guest_session_record(struct guest_session *session, enum guest_capability capability, const char *key,
        bool allowed, bool prompted, enum guest_answer answer, double now);
void guest_session_record_for(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, bool allowed, bool prompted, enum guest_answer answer, double now);
// The same for a request made in scope: a session grant is added for that
// scope only, and for a session_scoped capability not at all without one.
void guest_session_record_scoped(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, const char *scope, bool allowed, bool prompted, enum guest_answer answer, double now);
// The same for a page that uses the saved sign-ins, as
// guest_policy_decide_signed_in.
void guest_session_record_signed_in(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, const char *scope, bool saved_signins, bool allowed, bool prompted,
        enum guest_answer answer, double now);

// Dialogs: one at a time, and a pause after repeated cancels.
void guest_session_dialog_begin(struct guest_session *session);
void guest_session_dialog_end(struct guest_session *session, bool cancelled, double now);

// --- Hosts and URLs ---

enum guest_host_class {
    GUEST_HOST_NONE,     // no host (mailto:, tel:)
    GUEST_HOST_LOOPBACK, // 127.0.0.0/8, ::1, 0.0.0.0, localhost
    GUEST_HOST_PRIVATE,  // RFC 1918, link-local, CGNAT, ULA, .local, single-label names
    GUEST_HOST_PUBLIC,
};

#define GUEST_URL_MAX 8192
#define GUEST_SCHEME_MAX 32
#define GUEST_HOST_MAX 256

struct guest_url {
    char scheme[GUEST_SCHEME_MAX];      // lowercase
    char host[GUEST_HOST_MAX];          // http(s): ASCII, lowercase, punycode, IPv6 in brackets;
                                        // other schemes: the authority as given
    int port;                           // -1 when absent or the scheme's default
    bool idn;                           // the host had non-ASCII labels
    enum guest_host_class host_class;
    char canonical[GUEST_URL_MAX];      // the URL to open
};

// Parses and canonicalises a URL strictly enough that the system URL parser
// sees the same scheme and host: no user information, no backslashes or
// controls in the authority, percent-encoded or non-ASCII hosts converted to
// ASCII (punycode for names, dotted quads for numeric IPv4 forms), and bytes
// outside RFC 3986 percent-encoded in the rest. On failure returns false and
// sets *error to a short reason.
bool guest_url_parse(const char *text, struct guest_url *url, const char **error);
// Canonicalises a host name as guest_url_parse does; false if invalid.
bool guest_host_canonical(const char *host, char *out, size_t size, bool *idn);
enum guest_host_class guest_host_classify(const char *canonical_host);
// Schemes that no setting can allow (Shortcuts, installers, settings, this
// app's own scheme, and file, script and data URLs).
bool guest_scheme_hard_denied(const char *scheme);
const char *const *guest_hard_denied_schemes(void);
bool guest_scheme_is_web(const char *scheme);

// A main-frame navigation a page starts by itself (a link, a redirect, a
// script) in termios web or termios preview, away from the host the command
// was approved for: about: pages are free, anything but http, https and
// about: is refused, and a web URL needs a standing permission (never a
// prompt) of the capability and key written to *capability and key:
// web.local/web.remote, or with preview preview.local/preview.remote.
enum guest_navigation {
    GUEST_NAVIGATION_REFUSE,
    GUEST_NAVIGATION_FREE,
    GUEST_NAVIGATION_CHECK,
};
enum guest_navigation guest_navigation_needs(const char *text, bool preview, enum guest_capability *capability,
        char *key, size_t key_size);

// --- Display ---

// Copies text for display in a prompt or log: valid UTF-8 is kept except
// control, bidirectional-override, invisible and other format characters,
// which become \u{XXXX}; invalid bytes become \xNN; backslashes are doubled.
// When the result would exceed max_chars characters, the middle is replaced
// by "…". Returns a malloc'd string (never NULL unless out of memory).
char *guest_display_escape(const char *text, size_t max_chars);

#endif
