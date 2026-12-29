// Tests the permission broker (app/GuestPolicy.m) built with
// GUEST_POLICY_STANDALONE: the Keychain item format, storage states, the
// request path with a scripted prompt, URL helpers, test requests, safe
// mode, the activity log and the termios-permissions JSON. Needs Foundation
// and Security (macOS).
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#import "GuestPolicy.h"
#import "GuestActivity.h"

void guest_policy_test_store(NSData *data, OSStatus status);
void guest_policy_test_lose_item(void);
NSData *guest_policy_test_stored(void);
void guest_policy_test_before_first_unlock(bool value);
int guest_policy_test_unlock_markers(void);
void guest_policy_test_reload(void);
bool guest_policy_test_device_services(void);
bool guest_policy_test_net_listen(void);

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static int prompts;
static int prompt_delay_ms;
static enum guest_answer next_answer = GUEST_ANSWER_DENY;
// The app goes to the background while the prompt is up.
static bool end_grants_in_prompt;
static struct {
    char target[512], detail[1024], process[256];
    bool offer_session, offer_hold, offer_always, always_needs_auth, needs_auth, idn, insecure, test, rows,
            saved_signins;
} seen;

static enum guest_answer scripted_prompt(const struct guest_prompt *prompt) {
    prompts++;
    if (prompt_delay_ms > 0)
        usleep((useconds_t) prompt_delay_ms * 1000);
    if (end_grants_in_prompt)
        guest_policy_end_session_grants();
    snprintf(seen.target, sizeof(seen.target), "%s", prompt->target);
    snprintf(seen.detail, sizeof(seen.detail), "%s", prompt->detail != NULL ? prompt->detail : "");
    seen.offer_session = prompt->offer_session;
    seen.offer_hold = prompt->offer_hold;
    seen.offer_always = prompt->offer_always;
    seen.always_needs_auth = prompt->always_needs_auth;
    seen.needs_auth = prompt->needs_auth;
    seen.idn = prompt->idn;
    seen.insecure = prompt->insecure;
    seen.test = prompt->test;
    seen.rows = prompt->rows;
    seen.saved_signins = prompt->saved_signins;
    snprintf(seen.process, sizeof(seen.process), "%s", prompt->process != NULL ? prompt->process : "");
    return next_answer;
}

static bool never_cancelled(void) {
    return false;
}

static bool not_wanted(void *context) {
    (void) context;
    return false;
}

// Prompts need a thread other than the main thread.
static int on_thread(int (^block)(void)) {
    __block int result = -1;
    int (^body)(void) = [block copy];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [NSThread detachNewThreadWithBlock:^{
        result = body();
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return result;
}

static int ask(enum guest_capability capability, const char *target) {
    return on_thread(^int {
        return guest_policy_request(capability, target, NULL);
    });
}

// The denial text is per thread; call this on the thread that asked.
static bool denial_contains(const char *text) {
    return strstr(guest_policy_last_denial(), text) != NULL;
}

static NSData *json(NSDictionary *object) {
    return [NSJSONSerialization dataWithJSONObject:object options:0 error:nil];
}

static struct guest_policy *new_policy(void) {
    struct guest_policy *policy = malloc(sizeof(*policy));
    CHECK(policy != NULL);
    guest_policy_defaults(policy);
    return policy;
}

static void test_format(void) {
    struct guest_policy *policy = new_policy(), *decoded = new_policy();
    CHECK(guest_policy_decode(guest_policy_encode(policy), decoded));
    CHECK([guest_policy_encode(policy) isEqualToData:guest_policy_encode(decoded)]);
    policy->safe_mode = true;
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_OPEN_WEB, "github.com", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_SHORTCUT, "Backup \xf0\x9f\x93\xa6", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_OPEN_SCHEME, "mailto", GUEST_LEVEL_ASK));
    CHECK(guest_policy_decode(guest_policy_encode(policy), decoded));
    CHECK([guest_policy_encode(policy) isEqualToData:guest_policy_encode(decoded)]);
    CHECK(decoded->safe_mode && decoded->levels[GUEST_CAP_CLIPBOARD_READ] == GUEST_LEVEL_ALWAYS);
    CHECK(guest_policy_entry_level(decoded, GUEST_CAP_SHORTCUT, "Backup \xf0\x9f\x93\xa6") == GUEST_LEVEL_ALWAYS);

    // Structure errors refuse the whole item.
    CHECK(!guest_policy_decode([@"not json" dataUsingEncoding:NSUTF8StringEncoding], decoded));
    CHECK(!guest_policy_decode(json(@{}), decoded));
    CHECK(!guest_policy_decode([@"[]" dataUsingEncoding:NSUTF8StringEncoding], decoded));
    CHECK(!guest_policy_decode(json(@{@"version": @2, @"safe_mode": @NO}), decoded));
    CHECK(!guest_policy_decode(json(@{@"version": @YES, @"safe_mode": @NO, @"levels": @{}, @"lists": @{}}), decoded));
    CHECK(!guest_policy_decode(json(@{@"version": @1}), decoded));
    CHECK(!guest_policy_decode(json(@{@"version": @1, @"safe_mode": @NO, @"levels": @[]}), decoded));
    CHECK(!guest_policy_decode(nil, decoded));

    // Unknown or invalid values fall back to the defaults.
    CHECK(guest_policy_decode(json(@{
        @"version": @1, @"safe_mode": @NO,
        @"levels": @{@"install.link": @"always", @"location": @"maybe", @"nope": @"always", @"info": @3,
                @"clipboard.read": @"off"},
        @"lists": @{
            @"open.web": @{@"GitHub.COM.": @"always", @"bad host": @"always", @"example.org": @"session"},
            @"open.scheme": @{@"shortcuts": @"always", @"SMS": @"always"},
            @"info": @{@"x": @"always"},
            @"shortcut": @"not a dictionary",
        },
    }), decoded));
    CHECK(decoded->levels[GUEST_CAP_INSTALL] == GUEST_LEVEL_ASK);
    CHECK(decoded->levels[GUEST_CAP_LOCATION] == GUEST_LEVEL_OFF);
    CHECK(decoded->levels[GUEST_CAP_INFO] == GUEST_LEVEL_ALWAYS);
    CHECK(decoded->levels[GUEST_CAP_CLIPBOARD_READ] == GUEST_LEVEL_OFF);
    CHECK(guest_policy_entry_level(decoded, GUEST_CAP_OPEN_WEB, "github.com") == GUEST_LEVEL_ALWAYS);
    CHECK(guest_policy_entry_level(decoded, GUEST_CAP_OPEN_WEB, "example.org") == -1);
    CHECK(decoded->lists[guest_policy_list_index(GUEST_CAP_OPEN_WEB)].count == 1);
    CHECK(guest_policy_entry_level(decoded, GUEST_CAP_OPEN_SCHEME, "shortcuts") == -1);
    CHECK(guest_policy_entry_level(decoded, GUEST_CAP_OPEN_SCHEME, "sms") == GUEST_LEVEL_ALWAYS);
    free(policy);
    free(decoded);
}

static void test_storage(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_init();
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_DEFAULTS);
    guest_policy_copy(policy);
    CHECK(!policy->safe_mode && policy->levels[GUEST_CAP_OPEN_WEB] == GUEST_LEVEL_SESSION);

    CHECK(guest_policy_set_entry(policy, GUEST_CAP_OPEN_WEB, "github.com", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_apply(policy));
    CHECK(guest_policy_storage_state() == GUEST_POLICY_STORED);
    struct guest_policy *stored = new_policy();
    CHECK(guest_policy_decode(guest_policy_test_stored(), stored));
    CHECK(guest_policy_entry_level(stored, GUEST_CAP_OPEN_WEB, "github.com") == GUEST_LEVEL_ALWAYS);
    int markers = guest_policy_test_unlock_markers();
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_STORED);
    guest_policy_copy(stored);
    CHECK(guest_policy_entry_level(stored, GUEST_CAP_OPEN_WEB, "github.com") == GUEST_LEVEL_ALWAYS);
    // Reading a stored policy also makes the "before first unlock" marker.
    CHECK(guest_policy_test_unlock_markers() == markers + 1);

    // An item that exists but cannot be read means safe mode, not defaults.
    guest_policy_test_store(guest_policy_test_stored(), errSecInteractionNotAllowed);
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_UNREADABLE);
    guest_policy_copy(stored);
    CHECK(stored->safe_mode);
    CHECK(strstr(guest_policy_storage_description(), "safe mode") != NULL);
    // Saving fails while the store refuses; the change applies in memory.
    stored->safe_mode = false;
    CHECK(!guest_policy_apply(stored));
    CHECK(guest_policy_storage_state() == GUEST_POLICY_UNSAVED);
    guest_policy_copy(policy);
    CHECK(!policy->safe_mode);
    guest_policy_test_store([@"{garbage" dataUsingEncoding:NSUTF8StringEncoding], errSecSuccess);
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_UNREADABLE);

    // A reset Keychain gives the defaults again.
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_DEFAULTS);

    // Before the first unlock after a restart "not found" may stand for an
    // item that cannot be read yet: safe mode until it can be, then defaults.
    guest_policy_test_before_first_unlock(true);
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_UNREADABLE && guest_policy_safe_mode());
    guest_policy_test_before_first_unlock(false);
    guest_policy_reload_if_unreadable();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_DEFAULTS && !guest_policy_safe_mode());

    // An item that disappears after one was saved (signed again under
    // another team) means safe mode, not the defaults, and settings say so.
    guest_policy_defaults(policy);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_OPEN_WEB, GUEST_LEVEL_OFF));
    CHECK(guest_policy_apply(policy));
    guest_policy_test_lose_item();
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_MISSING);
    guest_policy_copy(stored);
    CHECK(stored->safe_mode);
    CHECK(guest_policy_level_now(GUEST_CAP_OPEN_WEB) == GUEST_LEVEL_OFF);
    CHECK(strstr(guest_policy_storage_description(), "safe mode") != NULL);
    CHECK([guest_policy_status()[@"storage"] isEqual:@"missing"]);
    // It is read again like an unreadable item, and saving stores a new one.
    guest_policy_test_store(guest_policy_encode(policy), errSecSuccess);
    guest_policy_reload_if_unreadable();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_STORED && !guest_policy_safe_mode());
    guest_policy_test_lose_item();
    guest_policy_test_reload();
    CHECK(guest_policy_safe_mode());
    stored->safe_mode = false;
    CHECK(guest_policy_apply(stored));
    CHECK(guest_policy_storage_state() == GUEST_POLICY_STORED && !guest_policy_safe_mode());
    // A policy that was only read (saved by an older version) counts too.
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_test_store(guest_policy_encode(policy), errSecSuccess);
    guest_policy_test_reload();
    guest_policy_test_lose_item();
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_MISSING);
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_test_reload();
    CHECK(guest_policy_storage_state() == GUEST_POLICY_DEFAULTS && !guest_policy_safe_mode());
    free(policy);
    free(stored);
}

static void test_requests(void) {
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    CHECK(ask(GUEST_CAP_INFO, NULL) == 0 && prompts == 0);
    next_answer = GUEST_ANSWER_SESSION;
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == 0 && prompts == 1 && seen.offer_session && !seen.test);
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == 0 && prompts == 1);
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_LOCATION, "", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("turned off") ? 0 : 1;
    }) == 0);
    next_answer = GUEST_ANSWER_DENY;
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_SHORTCUT, "Backup", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("denied by the user") ? 0 : 1;
    }) == 0);
    CHECK(prompts == 2 && !seen.offer_session && strcmp(seen.target, "Backup") == 0);
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_SHORTCUT, "Backup", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("denied moments ago") ? 0 : 1;
    }) == 0);
    CHECK(prompts == 2);
    // Invalid targets never reach a prompt.
    CHECK(ask(GUEST_CAP_OPEN_WEB, "user@host") == GUEST_EXIT_DENIED && prompts == 2);
    CHECK(ask(GUEST_CAP_SHORTCUT, "") == GUEST_EXIT_DENIED && prompts == 2);
    // The main thread cannot wait for a prompt: "cannot ask now" (3), not a denial.
    guest_policy_clear_session();
    CHECK(guest_policy_request(GUEST_CAP_PREVIEW_REMOTE, "example.com", NULL) == GUEST_EXIT_BACKGROUND);
    CHECK(prompts == 2 && strstr(guest_policy_last_denial(), "foreground") != NULL);
    // Without a prompt UI everything that would ask gets the same.
    guest_policy_set_prompt_handler(NULL, NULL);
    CHECK(ask(GUEST_CAP_KEEPALIVE, "") == GUEST_EXIT_BACKGROUND);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    // Device nodes get the kernel's EACCES.
    CHECK(on_thread(^int { return guest_policy_device_open(GUEST_CAP_LOCATION); }) == -13);
    CHECK(on_thread(^int { return guest_policy_device_open(GUEST_CAP_CLIPBOARD_WRITE); }) == 0);
    // Install always asks for authentication.
    next_answer = GUEST_ANSWER_AUTH_FAILED;
    CHECK(ask(GUEST_CAP_INSTALL, "") == GUEST_EXIT_DENIED && seen.needs_auth);
    // Dialogs one at a time; the second is busy (6), not denied.
    int null_fd = open("/dev/null", O_WRONLY);
    CHECK(on_thread(^int { return guest_policy_dialog_begin(null_fd, "t"); }) == 0);
    CHECK(on_thread(^int { return guest_policy_dialog_begin(null_fd, "t"); }) == GUEST_EXIT_BUSY);
    guest_policy_dialog_end(false);
    CHECK(on_thread(^int { return guest_policy_dialog_begin(null_fd, "t"); }) == 0);
    guest_policy_dialog_end(true);
    close(null_fd);
}

// "Always Allow" on a prompt changes the stored policy as Settings would, and
// never for sudo, whose refusals leave no cooldown and no hold.
static void test_always_allow(void) {
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    struct guest_policy *fresh = new_policy();
    CHECK(guest_policy_apply(fresh));
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_ALWAYS;
    CHECK(ask(GUEST_CAP_MIDI, "") == 0 && prompts == 1 && seen.offer_always && seen.always_needs_auth);
    struct guest_policy now;
    guest_policy_copy(&now);
    CHECK(now.levels[GUEST_CAP_MIDI] == GUEST_LEVEL_ALWAYS);
    CHECK(ask(GUEST_CAP_MIDI, "") == 0 && prompts == 1);
    // An allow-list gets an entry for this host only.
    CHECK(ask(GUEST_CAP_OPEN_WEB, "example.com") == 0 && prompts == 2 && seen.offer_always);
    guest_policy_copy(&now);
    CHECK(guest_policy_entry_level(&now, GUEST_CAP_OPEN_WEB, "example.com") == GUEST_LEVEL_ALWAYS);
    CHECK(now.levels[GUEST_CAP_OPEN_WEB] == fresh->levels[GUEST_CAP_OPEN_WEB]);
    // sudo: not offered; such an answer allows this one command only.
    CHECK(ask(GUEST_CAP_ADMIN, "") == 0 && prompts == 3 && !seen.offer_always && !seen.offer_hold &&
            seen.needs_auth);
    guest_policy_copy(&now);
    CHECK(now.levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_ASK);
    // sudo again at once after Deny, and after a hold answer.
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_DENY;
    CHECK(ask(GUEST_CAP_ADMIN, "") == GUEST_EXIT_DENIED && prompts == 1);
    next_answer = GUEST_ANSWER_HOLD;
    CHECK(ask(GUEST_CAP_ADMIN, "") == GUEST_EXIT_DENIED && prompts == 2);
    next_answer = GUEST_ANSWER_AUTH_FAILED;
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_ADMIN, "", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("authentication failed") ? 0 : 1;
    }) == 0);
    CHECK(prompts == 3);
    // Back to the defaults for the tests that follow.
    CHECK(guest_policy_apply(fresh));
    free(fresh);
    guest_policy_clear_session();
}

// Two requests for one target: the second waits for the first prompt and is
// then decided by its answer (the cooldown), without a second prompt.
static void test_race(void) {
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_DENY;
    prompt_delay_ms = 300;
    dispatch_group_t group = dispatch_group_create();
    __block int first = -1, second = -1;
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        first = guest_policy_request(GUEST_CAP_SHORTCUT, "Race", NULL);
    });
    usleep(50000);
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        second = guest_policy_request(GUEST_CAP_SHORTCUT, "Race", NULL);
    });
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    prompt_delay_ms = 0;
    CHECK(prompts == 1 && first == GUEST_EXIT_DENIED && second == GUEST_EXIT_DENIED);
}

static void test_urls(void) {
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_SESSION;
    int null_fd = open("/dev/null", O_WRONLY);
    __block NSURL *url = nil;
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "https://b\xc3\xbc" "cher.de/x y", false, &url);
    }) == 0);
    CHECK([url.absoluteString isEqualToString:@"https://xn--bcher-kva.de/x%20y"]);
    CHECK(prompts == 1 && seen.idn && !seen.insecure && strcmp(seen.target, "xn--bcher-kva.de") == 0);
    CHECK(strcmp(seen.detail, "https://xn--bcher-kva.de/x%20y") == 0);
    // One open every 3 seconds: a short wait is waited out, then the session
    // grant applies.
    NSDate *started = [NSDate date];
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "https://xn--bcher-kva.de/", false, &url);
    }) == 0 && prompts == 1);
    CHECK(-started.timeIntervalSinceNow > 2.0);
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "https://good.com@evil.tld/", false, &url);
    }) == 2);
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "mailto:a@example.com", false, &url);
    }) == 2);
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "mailto:a@example.com", true, &url);
    }) == GUEST_EXIT_DENIED);
    CHECK(on_thread(^int {
        return guest_policy_check_open_url(null_fd, "t", "shortcuts://run-shortcut?name=x", true, &url);
    }) == GUEST_EXIT_DENIED);
    CHECK(prompts == 1);
    CHECK(on_thread(^int {
        return guest_policy_check_preview_url(null_fd, "t", "http://127.0.0.1:8000/", false, &url);
    }) == 0 && prompts == 1);
    CHECK([url.absoluteString isEqualToString:@"http://127.0.0.1:8000/"]);
    CHECK(on_thread(^int {
        return guest_policy_check_preview_url(null_fd, "t", "http://Example.com/", false, &url);
    }) == 0 && prompts == 2 && seen.insecure && strcmp(seen.target, "example.com") == 0);
    CHECK(on_thread(^int {
        return guest_policy_check_preview_url(null_fd, "t", "ftp://example.com/", false, &url);
    }) == 2);

    guest_policy_clear_session();
    NSString *input = [@"" stringByPaddingToLength:300 withString:@"a" startingAtIndex:0];
    CHECK(on_thread(^int {
        return guest_policy_check_shortcut(null_fd, "t", @"Backup", input);
    }) == 0);
    CHECK(strncmp(seen.detail, "Input, 300 characters: aaa", 26) == 0);
    CHECK(strlen(seen.detail) < 300 && strstr(seen.detail, "\xe2\x80\xa6") != NULL);
    CHECK(on_thread(^int {
        return guest_policy_check_file(null_fd, "t", GUEST_CAP_SHARE, @"id_ed25519", 411);
    }) == 0);
    close(null_fd);
}

static void test_test_requests(void) {
    guest_policy_clear_session();
    prompts = 0;
    __block bool prompted = true;
    CHECK(on_thread(^int {
        return guest_policy_test_request(GUEST_CAP_CLIPBOARD_READ, "", NULL, &prompted);
    }) == GUEST_EXIT_DENIED && !prompted && prompts == 0);
    guest_policy_set_test_requests_enabled(true);
    next_answer = GUEST_ANSWER_ONCE;
    CHECK(on_thread(^int {
        return guest_policy_test_request(GUEST_CAP_CLIPBOARD_READ, "", "detail", &prompted);
    }) == 0 && prompted && prompts == 1 && seen.test && !seen.offer_session);
    // A test grants nothing: the real request asks again.
    next_answer = GUEST_ANSWER_DENY;
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == GUEST_EXIT_DENIED && prompts == 2 && !seen.test);
    // A denied test starts the same cooldown as a real denial.
    guest_policy_clear_session();
    CHECK(on_thread(^int {
        return guest_policy_test_request(GUEST_CAP_SHORTCUT, "Backup", NULL, &prompted);
    }) == GUEST_EXIT_DENIED && prompted && prompts == 3);
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_SHORTCUT, "Backup", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("denied moments ago") ? 0 : 1;
    }) == 0 && prompts == 3);
    guest_policy_set_test_requests_enabled(false);
}

// The session grants of self-test mode (app/SelfTest.m): allowed without a
// prompt for the granted target only, and only while the level is session.
static void test_self_test_grants(void) {
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    guest_activity_clear();
    prompts = 0;
    next_answer = GUEST_ANSWER_DENY;
    CHECK(!guest_policy_self_test_grant(GUEST_CAP_DOWNLOAD, ""));
    CHECK(!guest_policy_self_test_grant(GUEST_CAP_DOWNLOAD, "user@host"));
    CHECK(!guest_policy_self_test_grant(GUEST_CAP_COUNT, ""));
    CHECK(guest_policy_self_test_grant(GUEST_CAP_CLIPBOARD_READ, ""));
    CHECK(guest_policy_self_test_grant(GUEST_CAP_DOWNLOAD, "127.0.0.1"));
    NSArray<GuestActivityEntry *> *entries = guest_activity_entries();
    CHECK(entries.count == 2 && [entries[0].decision containsString:@"self-test mode"] && entries[0].allowed);
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == 0 && ask(GUEST_CAP_DOWNLOAD, "127.0.0.1") == 0 && prompts == 0);
    CHECK(ask(GUEST_CAP_DOWNLOAD, "example.org") == GUEST_EXIT_DENIED && prompts == 1);
    CHECK(ask(GUEST_CAP_SENSOR, "") == GUEST_EXIT_DENIED && prompts == 2);

    // At ask the prompt still comes; off and safe mode deny.
    struct guest_policy *policy = new_policy();
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ASK));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_DOWNLOAD, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == GUEST_EXIT_DENIED && prompts == 3);
    CHECK(ask(GUEST_CAP_DOWNLOAD, "127.0.0.1") == GUEST_EXIT_DENIED && prompts == 3);
    guest_policy_defaults(policy);
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_DOWNLOAD, "127.0.0.1", NULL);
        return status == GUEST_EXIT_DENIED && denial_contains("safe mode") ? 0 : 1;
    }) == 0 && prompts == 3);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    CHECK(ask(GUEST_CAP_DOWNLOAD, "127.0.0.1") == 0 && prompts == 3);
    // A download follows a redirect only to the approved host or one allowed
    // now; never to a host that would ask, and never off http and https.
    CHECK(guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "http://127.0.0.1:9000/file"));
    CHECK(!guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "https://example.org/file"));
    CHECK(!guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "http://localhost:8000/file"));
    CHECK(!guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "file:///etc/passwd"));
    CHECK(!guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "http://user@127.0.0.1/"));
    CHECK(!guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", NULL));
    CHECK(guest_policy_download_redirect_allowed("https://a.example.org/x", "http://a.example.org/y"));
    CHECK(prompts == 3);
    CHECK(guest_policy_self_test_grant(GUEST_CAP_DOWNLOAD, "example.org"));
    CHECK(guest_policy_download_redirect_allowed("http://127.0.0.1:8000/r", "https://example.org/file"));
    // Forgetting the session forgets them like any other grant.
    guest_policy_clear_session();
    CHECK(ask(GUEST_CAP_DOWNLOAD, "127.0.0.1") == GUEST_EXIT_DENIED && prompts == 4);
    guest_policy_clear_session();
    free(policy);
}

static void test_safe_mode_and_status(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_copy(policy);
    NSDictionary *status = guest_policy_status();
    NSDictionary *capabilities = status[@"capabilities"];
    CHECK([status[@"schema"] isEqual:@1] && [status[@"denied_exit_status"] isEqual:@5]);
    CHECK([capabilities[@"open"] isEqual:@"session"]);
    CHECK([capabilities[@"open.web"][@"level"] isEqual:@"session"]);
    CHECK([capabilities[@"open.scheme"][@"level"] isEqual:@"off"]);
    CHECK([capabilities[@"clipboard"] isEqual:@"session"]);
    CHECK([capabilities[@"preview"] isEqual:@"session"]);
    CHECK([capabilities[@"install-ipa"] isEqual:@"ask"]);
    CHECK([capabilities[@"info"][@"level"] isEqual:@"always"]);
    CHECK([capabilities[@"location"][@"level"] isEqual:@"off"]);
    CHECK([capabilities[@"open.web"][@"listed"] isEqual:@0]);
    CHECK([status[@"hard_denied_schemes"] containsObject:@"itms-services"]);
    CHECK([NSJSONSerialization isValidJSONObject:status]);

    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(ask(GUEST_CAP_INFO, "") == 0 && ask(GUEST_CAP_HAPTIC, "") == 0);
    CHECK(on_thread(^int {
        int result = guest_policy_request(GUEST_CAP_NOTIFY, "", NULL);
        return result == GUEST_EXIT_DENIED && denial_contains("safe mode") ? 0 : 1;
    }) == 0);
    status = guest_policy_status();
    capabilities = status[@"capabilities"];
    CHECK([status[@"safe_mode"] isEqual:@YES] && guest_policy_safe_mode());
    CHECK([capabilities[@"open"] isEqual:@"off"] && [capabilities[@"notify"][@"level"] isEqual:@"off"]);
    CHECK([capabilities[@"info"][@"level"] isEqual:@"always"]);
    policy->safe_mode = false;
    guest_policy_apply(policy);
    free(policy);
}

static void test_commands(void) {
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_ONCE;
    int null_fd = open("/dev/null", O_WRONLY);
    CHECK(on_thread(^int {
        char *argv[] = {"termios-nope", NULL};
        return guest_policy_command_gate("termios-nope", 1, argv, null_fd);
    }) == GUEST_EXIT_DENIED);
    // Asked at dispatch: the command line is the detail; a usage request
    // (-h or --help as the first argument, as the handlers test it) is not.
    CHECK(on_thread(^int {
        char *argv[] = {"termios sensor", "--help", NULL};
        return guest_policy_command_gate("sensor", 2, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(on_thread(^int {
        char *argv[] = {"termios sensor", "motion", "--help", NULL};
        return guest_policy_command_gate("sensor", 3, argv, null_fd);
    }) == 0 && prompts == 1 && strstr(seen.detail, "--help") != NULL);
    // Web automation is checked by the handler with the canonical URL it
    // loads; the navigation delegate only reads the decision.
    __block NSURL *loaded = nil;
    CHECK(on_thread(^int {
        return guest_policy_check_web_url(null_fd, "t", "https://Sub.Example.org/path", false, &loaded);
    }) == 0);
    CHECK(prompts == 2 && strcmp(seen.target, "sub.example.org") == 0 &&
            strcmp(seen.detail, "https://sub.example.org/path") == 0);
    CHECK([loaded.absoluteString isEqualToString:@"https://sub.example.org/path"]);
    CHECK(!guest_policy_web_navigation_allowed("https://other.example.org/", false));
    CHECK(!guest_policy_web_navigation_allowed("https://sub.example.org@other.example.org/", false));
    CHECK(!guest_policy_web_navigation_allowed("data:text/html,x", false) && !guest_policy_web_navigation_allowed(NULL, false));
    CHECK(guest_policy_web_navigation_allowed("http://127.0.0.1:8000/", false) &&
            guest_policy_web_navigation_allowed("about:blank", false));
    CHECK(prompts == 2);
    CHECK(on_thread(^int {
        char *argv[] = {"termios-info", NULL};
        return guest_policy_command_gate("termios-info", 1, argv, null_fd);
    }) == 0 && prompts == 2);
    // Safe mode leaves termios info and termios permissions working.
    struct guest_policy *policy = new_policy();
    guest_policy_copy(policy);
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(on_thread(^int {
        char *argv[] = {"termios info", NULL};
        return guest_policy_command_gate("info", 1, argv, null_fd);
    }) == 0);
    CHECK(on_thread(^int {
        char *argv[] = {"termios-permissions", "show", NULL};
        return guest_policy_command_gate("termios-permissions", 2, argv, null_fd);
    }) == 0);
    CHECK(on_thread(^int {
        char *argv[] = {"termios notify", "hello", NULL};
        return guest_policy_command_gate("notify", 2, argv, null_fd);
    }) == GUEST_EXIT_DENIED);
    policy->safe_mode = false;
    guest_policy_apply(policy);
    free(policy);
    // A handler-checked command that succeeds without asking is logged.
    guest_activity_clear();
    CHECK(on_thread(^int {
        char *argv[] = {"termios open", "https://example.com", NULL};
        int status = guest_policy_command_gate("open", 2, argv, null_fd);
        return guest_policy_command_done("open", status);
    }) == 0);
    CHECK([guest_activity_entries().firstObject.capability isEqualToString:@"Unchecked command"]);
    close(null_fd);
}

static void test_activity(void) {
    // Allowed device facts are not logged; a denial is.
    guest_activity_clear();
    for (int i = 0; i < 20; i++)
        ask(GUEST_CAP_INFO, "");
    ask(GUEST_CAP_LOCATION, "");
    NSArray<GuestActivityEntry *> *entries = guest_activity_entries();
    CHECK(entries.count == 1);
    CHECK([entries[0].capability isEqualToString:@"Location data"] && !entries[0].allowed);
    CHECK([entries[0].decision hasPrefix:@"denied"]);
    // A flood of routine entries cannot push denials and answers out.
    guest_activity_clear();
    guest_activity_record(@"Location data", @"", @"denied: turned off", @"p", NO);
    usleep(2000);
    for (int i = 0; i < GUEST_ACTIVITY_LIMIT + 50; i++)
        guest_activity_record(@"Photos", @"", @"always allowed", @"p", YES);
    entries = guest_activity_entries();
    CHECK(entries.count == GUEST_ACTIVITY_LIMIT + 1);
    CHECK([entries.lastObject.capability isEqualToString:@"Location data"]);
    CHECK([entries[0].capability isEqualToString:@"Photos"] && entries[0].allowed);
    // A flood of refusals made without asking cannot push the user's answers
    // out, whether they allowed or denied.
    guest_activity_clear();
    guest_activity_record(@"Camera", @"", @"allowed once by the user", @"p", YES);
    guest_activity_record(@"Microphone", @"", @"denied by the user", @"p", NO);
    usleep(2000);
    for (int i = 0; i < GUEST_ACTIVITY_LIMIT + 50; i++)
        guest_activity_record(@"Location data", @"", @"denied: turned off", @"p", NO);
    entries = guest_activity_entries();
    CHECK(entries.count == GUEST_ACTIVITY_LIMIT + 2);
    CHECK([entries[entries.count - 2].capability isEqualToString:@"Microphone"]);
    CHECK([entries.lastObject.capability isEqualToString:@"Camera"] && entries.lastObject.allowed);
    // Through the broker: an Off capability refused in a loop leaves a
    // prompt's answer in place.
    guest_activity_clear();
    guest_activity_record(@"Shortcuts", @"x", @"denied for now by the user", @"p", NO);
    usleep(2000);
    for (int i = 0; i < GUEST_ACTIVITY_LIMIT + 10; i++)
        ask(GUEST_CAP_LOCATION, "");
    entries = guest_activity_entries();
    CHECK([entries.lastObject.capability isEqualToString:@"Shortcuts"]);
    // Guest text in the log is escaped.
    CHECK([guest_activity_escape(@"a\u202Eb\nc") rangeOfString:@"\u202E"].location == NSNotFound);
}

// The kernel's device services switch follows net.device-services: set at
// load and on every change, and off in safe mode.
static void test_device_services(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_device_services());
    NSDictionary *status = guest_policy_status();
    CHECK([status[@"capabilities"][@"net.device-services"][@"level"] isEqual:@"off"]);
    CHECK(on_thread(^int { return guest_policy_request(GUEST_CAP_DEVICE_SERVICES, "", NULL); }) == GUEST_EXIT_DENIED);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_DEVICE_SERVICES, GUEST_LEVEL_ALWAYS));
    guest_policy_apply(policy);
    CHECK(guest_policy_test_device_services());
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_device_services());
    policy->safe_mode = false;
    guest_policy_apply(policy);
    CHECK(guest_policy_test_device_services());

    // A stored setting applies when the policy is read at launch.
    NSData *stored = guest_policy_encode(policy);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_device_services());
    guest_policy_test_store(stored, errSecSuccess);
    guest_policy_test_reload();
    CHECK(guest_policy_test_device_services());
    // An item that cannot be read means safe mode: off, until it can be read
    // (the protected-data notification after the first unlock).
    guest_policy_test_store(stored, errSecInteractionNotAllowed);
    guest_policy_test_reload();
    CHECK(!guest_policy_test_device_services() && guest_policy_safe_mode());
    guest_policy_reload_if_unreadable();
    CHECK(!guest_policy_test_device_services());
    guest_policy_test_store(stored, errSecSuccess);
    guest_policy_reload_if_unreadable();
    CHECK(guest_policy_test_device_services() && !guest_policy_safe_mode());
    // A readable policy is not read again.
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_reload_if_unreadable();
    CHECK(guest_policy_test_device_services());
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_test_reload();
    CHECK(!guest_policy_test_device_services());
    free(policy);
}

// The kernel's listening switch follows net.listen in the same way, on its
// own: turning one switch on leaves the other off.
static void test_net_listen(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_net_listen());
    NSDictionary *status = guest_policy_status();
    CHECK([status[@"capabilities"][@"net.listen"][@"level"] isEqual:@"off"]);
    CHECK(on_thread(^int { return guest_policy_request(GUEST_CAP_NET_LISTEN, "", NULL); }) == GUEST_EXIT_DENIED);
    CHECK(!guest_policy_allowed_always(GUEST_CAP_NET_LISTEN, ""));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_DEVICE_SERVICES, GUEST_LEVEL_ALWAYS));
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_net_listen() && guest_policy_test_device_services());
    CHECK(guest_policy_set_level(policy, GUEST_CAP_NET_LISTEN, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_DEVICE_SERVICES, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(guest_policy_test_net_listen() && !guest_policy_test_device_services());
    CHECK(guest_policy_allowed_always(GUEST_CAP_NET_LISTEN, ""));
    status = guest_policy_status();
    CHECK([status[@"capabilities"][@"net.listen"][@"level"] isEqual:@"always"]);
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_net_listen() && !guest_policy_allowed_always(GUEST_CAP_NET_LISTEN, ""));
    policy->safe_mode = false;
    guest_policy_apply(policy);
    CHECK(guest_policy_test_net_listen());
    // A stored setting applies when the policy is read at launch.
    NSData *stored = guest_policy_encode(policy);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    CHECK(!guest_policy_test_net_listen());
    guest_policy_test_store(stored, errSecSuccess);
    guest_policy_test_reload();
    CHECK(guest_policy_test_net_listen());
    guest_policy_test_store(stored, errSecInteractionNotAllowed);
    guest_policy_test_reload();
    CHECK(!guest_policy_test_net_listen() && guest_policy_safe_mode());
    guest_policy_test_store(nil, errSecItemNotFound);
    guest_policy_test_reload();
    CHECK(!guest_policy_test_net_listen());
    free(policy);
}

// Host bus requests (app/HostBus.m) are made on a worker thread for a guest
// program: the prompt names that program, the detail is rows, the SSH
// capabilities follow their level and safe mode, and a clipboard read over
// the bus is the same clipboard.read grant termios clipboard get uses.
static void test_host_bus_requests(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    const char *rows = "Key: work (SHA256:x)" GUEST_POLICY_ROW "Server: example.com";
    const char *program = "/usr/local/libexec/termios-bus/termios-ssh-agent (pid 7)";
    static const struct guest_requester one = {"/usr/local/libexec/termios-bus/termios-ssh-agent (pid 7)", "bus:1",
            NULL, NULL};
    static const struct guest_requester two = {"/usr/bin/other (pid 8)", "bus:2", NULL, NULL};
    // Off by default: refused without a prompt.
    CHECK(guest_policy_level_now(GUEST_CAP_SSH_SIGN) == GUEST_LEVEL_OFF);
    CHECK(guest_policy_level_now(GUEST_CAP_SSH_KEY) == GUEST_LEVEL_OFF);
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) ==
            GUEST_EXIT_DENIED && prompts == 0);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK));
    guest_policy_apply(policy);
    CHECK(guest_policy_level_now(GUEST_CAP_SSH_SIGN) == GUEST_LEVEL_ASK);
    next_answer = GUEST_ANSWER_ONCE;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) == 0);
    CHECK(prompts == 1 && seen.rows && !seen.offer_session && strcmp(seen.process, program) == 0);
    CHECK(strcmp(seen.detail, rows) == 0);
    // Every signature asks again.
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) == 0);
    CHECK(prompts == 2);
    // The next request on the same thread names its own program again.
    // (Clearing the session resets the prompt rate limit: three at once.)
    guest_policy_clear_session();
    CHECK(on_thread(^int {
        int status = guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one);
        status |= guest_policy_request(GUEST_CAP_SSH_SIGN, "", NULL);
        return status;
    }) == 0);
    CHECK(prompts == 4 && strcmp(seen.process, program) != 0 && !seen.rows);
    // Safe mode turns signing off whatever the level.
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(guest_policy_level_now(GUEST_CAP_SSH_SIGN) == GUEST_LEVEL_OFF);
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) ==
            GUEST_EXIT_DENIED && prompts == 4);
    policy->safe_mode = false;
    guest_policy_apply(policy);
    // A denial cools down only the program that was denied.
    guest_policy_clear_session();
    next_answer = GUEST_ANSWER_DENY;
    int before = prompts;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) ==
            GUEST_EXIT_DENIED && prompts == before + 1);
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &one); }) ==
            GUEST_EXIT_DENIED && prompts == before + 1);
    next_answer = GUEST_ANSWER_ONCE;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &two); }) == 0 &&
            prompts == before + 2);
    CHECK(on_thread(^int { return guest_policy_request(GUEST_CAP_SSH_SIGN, "", NULL); }) == 0 &&
            prompts == before + 3);
    // A flood from one program (its many connections share one id) uses up
    // only its own prompts: the next program still gets its prompt at once.
    guest_policy_clear_session();
    static const struct guest_requester flood = {"/tmp/flood (pid 20)", "exe:/tmp/flood", NULL, NULL};
    static const struct guest_requester ssh = {"through the SSH agent socket (pid 21)",
            "exe:/usr/local/libexec/termios-bus/termios-ssh-agent", NULL, NULL};
    next_answer = GUEST_ANSWER_ONCE;
    int flooded = prompts;
    for (int i = 0; i < 3; i++)
        CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &flood); }) == 0);
    CHECK(prompts == flooded + 3);
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &ssh); }) == 0 &&
            prompts == flooded + 4 && strstr(seen.process, "SSH agent socket") != NULL);
    before = prompts;
    // A program that stopped waiting gets no prompt.
    static const struct guest_requester gone = {"/usr/bin/gone (pid 9)", "bus:9", not_wanted, NULL};
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_SSH_SIGN, "", rows, &gone); }) != 0 &&
            prompts == before);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);

    // Clipboard: a bus read asks for clipboard.read like termios clipboard
    // get; only a session grant (or always) is a standing grant for change
    // events, and clearing the session takes it away again.
    guest_policy_clear_session();
    prompts = 0;
    CHECK(!guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, ""));
    next_answer = GUEST_ANSWER_ONCE;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_CLIPBOARD_READ, "", "Method: changes",
            &one); }) == 0);
    CHECK(prompts == 1 && seen.offer_session && !guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, ""));
    next_answer = GUEST_ANSWER_SESSION;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_CLIPBOARD_READ, "", "Method: changes",
            &one); }) == 0);
    CHECK(prompts == 2 && guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, ""));
    // The same grant covers the command, without another prompt.
    CHECK(ask(GUEST_CAP_CLIPBOARD_READ, "") == 0 && prompts == 2);
    // "Allow for now" tapped as the app leaves the foreground: this request
    // is allowed, and no grant outlives the background.
    guest_policy_clear_session();
    end_grants_in_prompt = true;
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_CLIPBOARD_READ, "", "Method: changes",
            &one); }) == 0);
    end_grants_in_prompt = false;
    CHECK(prompts == 3 && !guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, ""));
    // What was allowed once meanwhile counts as from before the app was left.
    end_grants_in_prompt = true;
    CHECK(on_thread(^int {
        int status = guest_policy_request(GUEST_CAP_CLIPBOARD_READ, "", NULL);
        return status == 0 && guest_policy_departures_at_request() + 1 == guest_policy_departures() ? 0 : 1;
    }) == 0);
    end_grants_in_prompt = false;
    prompts = 3;
    unsigned long departures = guest_policy_departures();
    guest_policy_clear_session();
    CHECK(guest_policy_departures() == departures + 1);
    guest_policy_clear_session();
    CHECK(!guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, ""));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(on_thread(^int { return guest_policy_request_for(GUEST_CAP_CLIPBOARD_READ, "", "Method: changes",
            &one); }) == GUEST_EXIT_DENIED && prompts == 3);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    guest_policy_clear_session();
    free(policy);
}

// termios jit-exec: the dispatcher leaves the check to the handler, which
// asks for jit with labelled rows. Off by default and in safe mode, without a
// prompt; at ask it prompts every time and offers no session grant.
static void test_jit_requests(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    int null_fd = open("/dev/null", O_WRONLY);
    const char *rows = "Tool: tsc" GUEST_POLICY_ROW "Arguments: --noEmit -p ." GUEST_POLICY_ROW "Directory: /root/p";
    CHECK(on_thread(^int {
        char *argv[] = {"termios jit-exec", "/tmp/request", "/tmp/response", NULL};
        return guest_policy_command_gate("jit-exec", 3, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(guest_policy_level_now(GUEST_CAP_JIT) == GUEST_LEVEL_OFF);
    CHECK([guest_policy_status()[@"capabilities"][@"jit"][@"level"] isEqual:@"off"]);
    CHECK(on_thread(^int {
        int result = guest_policy_check_rows(null_fd, "termios jit-exec", GUEST_CAP_JIT, "", rows);
        return result == GUEST_EXIT_DENIED && denial_contains("jit") && denial_contains("turned off") ? 0 : 1;
    }) == 0 && prompts == 0);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_JIT, GUEST_LEVEL_ASK));
    guest_policy_apply(policy);
    next_answer = GUEST_ANSWER_ONCE;
    CHECK(on_thread(^int {
        return guest_policy_check_rows(null_fd, "termios jit-exec", GUEST_CAP_JIT, "", rows);
    }) == 0 && prompts == 1 && seen.rows && !seen.offer_session && strcmp(seen.detail, rows) == 0);
    CHECK(on_thread(^int {
        return guest_policy_check_rows(null_fd, "termios jit-exec", GUEST_CAP_JIT, "", rows);
    }) == 0 && prompts == 2);
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(on_thread(^int {
        int result = guest_policy_check_rows(null_fd, "termios jit-exec", GUEST_CAP_JIT, "", rows);
        return result == GUEST_EXIT_DENIED && denial_contains("safe mode") ? 0 : 1;
    }) == 0 && prompts == 2);
    CHECK(guest_policy_level_now(GUEST_CAP_JIT) == GUEST_LEVEL_OFF);
    policy->safe_mode = false;
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    next_answer = GUEST_ANSWER_DENY;
    close(null_fd);
    free(policy);
}

// termios ble: the dispatcher asks nothing (each action asks after reading
// its arguments); bluetooth is off by default and refuses without a prompt;
// at the session level it asks once and a session grant covers what follows.
static void test_bluetooth_requests(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    int null_fd = open("/dev/null", O_WRONLY);
    CHECK(on_thread(^int {
        char *argv[] = {"termios ble", "scan", "-d", "5", NULL};
        return guest_policy_command_gate("ble", 4, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(guest_policy_level_now(GUEST_CAP_BLUETOOTH) == GUEST_LEVEL_OFF);
    NSDictionary *status = guest_policy_status()[@"capabilities"][@"bluetooth"];
    CHECK([status[@"level"] isEqual:@"off"] && [status[@"levels"] isEqual:(@[@"off", @"session", @"always"])]);
    CHECK(on_thread(^int {
        int result = guest_policy_check(null_fd, "termios ble", GUEST_CAP_BLUETOOTH, "", "scan for 5 s");
        return result == GUEST_EXIT_DENIED && denial_contains("bluetooth") && denial_contains("turned off") ? 0 : 1;
    }) == 0 && prompts == 0);
    CHECK(!guest_policy_set_level(policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_ASK));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_SESSION));
    guest_policy_apply(policy);
    next_answer = GUEST_ANSWER_SESSION;
    CHECK(on_thread(^int {
        return guest_policy_check(null_fd, "termios ble", GUEST_CAP_BLUETOOTH, "", "scan for 5 s");
    }) == 0 && prompts == 1 && seen.offer_session && strcmp(seen.detail, "scan for 5 s") == 0);
    CHECK(on_thread(^int {
        return guest_policy_check(null_fd, "termios ble", GUEST_CAP_BLUETOOTH, "", "read 2A37");
    }) == 0 && prompts == 1 && guest_policy_allowed_now(GUEST_CAP_BLUETOOTH, ""));
    // A running command allowed by the session grant ends with the grant;
    // one allowed once at the prompt goes on while the level is not off.
    CHECK(guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, true));
    guest_policy_clear_session();
    CHECK(!guest_policy_allowed_now(GUEST_CAP_BLUETOOTH, ""));
    CHECK(!guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, true) &&
            guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, false));
    // At always: turning the permission off, or safe mode, ends every
    // running command, however it was allowed.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_ALWAYS));
    guest_policy_apply(policy);
    CHECK(guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, true) &&
            guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, false));
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(!guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, true) &&
            !guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, false));
    policy->safe_mode = false;
    CHECK(guest_policy_set_level(policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(!guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, true) &&
            !guest_policy_still_allowed(GUEST_CAP_BLUETOOTH, false));
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    next_answer = GUEST_ANSWER_DENY;
    close(null_fd);
    free(policy);
}

// camera.capture and contacts.list (termios camera --capture, contacts
// --all) are off by default with the levels of bluetooth; the commands pass
// the dispatcher on camera and contacts and are refused in the handler
// without a prompt. termios record asks in its handler (--status and --stop
// ask nothing), termios toast asks for dialog, and termios sms for sms links
// (open.scheme), which are off unless listed.
static void test_gap_requests(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    int null_fd = open("/dev/null", O_WRONLY);
    CHECK(on_thread(^int {
        char *argv[] = {"termios camera", "--capture", "photo.jpg", NULL};
        return guest_policy_command_gate("camera", 3, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(on_thread(^int {
        char *argv[] = {"termios contacts", "--all", NULL};
        return guest_policy_command_gate("contacts", 2, argv, null_fd);
    }) == 0 && prompts == 0);
    const enum guest_capability caps[] = {GUEST_CAP_CAMERA_CAPTURE, GUEST_CAP_CONTACTS_LIST};
    const char *const names[] = {"camera.capture", "contacts.list"};
    for (int i = 0; i < 2; i++) {
        enum guest_capability cap = caps[i];
        const char *name = names[i];
        CHECK(guest_policy_level_now(cap) == GUEST_LEVEL_OFF);
        NSDictionary *status = guest_policy_status()[@"capabilities"][@(name)];
        CHECK([status[@"level"] isEqual:@"off"] && [status[@"levels"] isEqual:(@[@"off", @"session", @"always"])]);
        CHECK(on_thread(^int {
            int result = guest_policy_check(null_fd, "termios", cap, "", "detail");
            return result == GUEST_EXIT_DENIED && denial_contains(name) && denial_contains("turned off") ? 0 : 1;
        }) == 0 && prompts == 0);
        CHECK(!guest_policy_set_level(policy, cap, GUEST_LEVEL_ASK));
        CHECK(guest_policy_set_level(policy, cap, GUEST_LEVEL_SESSION));
        guest_policy_apply(policy);
        next_answer = GUEST_ANSWER_SESSION;
        CHECK(on_thread(^int { return guest_policy_check(null_fd, "termios", cap, "", "first"); }) == 0 &&
                prompts == 1 && seen.offer_session);
        CHECK(on_thread(^int { return guest_policy_check(null_fd, "termios", cap, "", "second"); }) == 0 &&
                prompts == 1 && guest_policy_allowed_now(cap, ""));
        CHECK(guest_policy_still_allowed(cap, true));
        guest_policy_clear_session();
        CHECK(!guest_policy_allowed_now(cap, "") && !guest_policy_still_allowed(cap, true));
        CHECK(guest_policy_set_level(policy, cap, GUEST_LEVEL_ALWAYS));
        policy->safe_mode = true;
        guest_policy_apply(policy);
        CHECK(!guest_policy_allowed_now(cap, "") && !guest_policy_still_allowed(cap, false));
        policy->safe_mode = false;
        guest_policy_defaults(policy);
        guest_policy_apply(policy);
        next_answer = GUEST_ANSWER_DENY;
        prompts = 0;
    }
    // record: handler-checked, so the gate asks nothing for any form.
    CHECK(on_thread(^int {
        char *argv[] = {"termios record", "--stop", NULL};
        return guest_policy_command_gate("record", 2, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(on_thread(^int {
        char *argv[] = {"termios record", "-d", "5", "memo.m4a", NULL};
        return guest_policy_command_gate("record", 4, argv, null_fd);
    }) == 0 && prompts == 0);
    // toast: dialog, allowed by default; refused when dialog is off.
    CHECK(on_thread(^int {
        char *argv[] = {"termios toast", "hello", NULL};
        return guest_policy_command_gate("toast", 2, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_DIALOG, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(on_thread(^int {
        char *argv[] = {"termios toast", "hello", NULL};
        return guest_policy_command_gate("toast", 2, argv, null_fd);
    }) == GUEST_EXIT_DENIED && prompts == 0);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    // sms: the gate asks nothing; the handler's request for the sms scheme
    // is refused without a prompt until sms is listed.
    CHECK(on_thread(^int {
        char *argv[] = {"termios sms", "-n", "5550100", "hello", NULL};
        return guest_policy_command_gate("sms", 4, argv, null_fd);
    }) == 0 && prompts == 0);
    CHECK(on_thread(^int {
        return guest_policy_check_rows(null_fd, "termios sms", GUEST_CAP_OPEN_SCHEME, "sms",
                "Message to: 5550100" GUEST_POLICY_ROW "Text: hello");
    }) == GUEST_EXIT_DENIED && prompts == 0);
    CHECK(on_thread(^int { return guest_policy_program().length > 0 ? 0 : 1; }) == 0);
    close(null_fd);
    free(policy);
}

// termios web sessions: "Allow Once" covers one command, also on the host the
// session was opened for, and a session with saved sign-ins (--persistent,
// preview -p) needs web.persistent, which is off, and says so in its prompt.
static void test_web_sessions(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    prompts = 0;
    next_answer = GUEST_ANSWER_ONCE;
    int null_fd = open("/dev/null", O_WRONLY);
    __block NSURL *url = nil;
    CHECK(on_thread(^int {
        return guest_policy_check_web_url(null_fd, "t", "https://github.com/settings", false, &url);
    }) == 0 && prompts == 1 && !seen.saved_signins);
    // Each later action on the same page asks again.
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/settings", false); }) == 0);
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/settings", false); }) == 0);
    CHECK(prompts == 3 && strcmp(seen.target, "github.com") == 0);
    // A session grant covers the actions that follow.
    next_answer = GUEST_ANSWER_SESSION;
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/x", false); }) == 0);
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/y", false); }) == 0);
    CHECK(prompts == 4);
    CHECK(guest_policy_web_navigation_allowed("https://github.com/z", false));
    CHECK(!guest_policy_web_navigation_allowed("https://github.com/z", true));
    guest_policy_clear_session();
    next_answer = GUEST_ANSWER_ONCE;

    // Saved sign-ins: refused without a prompt while web.persistent is off.
    CHECK(guest_policy_level_now(GUEST_CAP_WEB_PERSISTENT) == GUEST_LEVEL_OFF);
    CHECK(on_thread(^int {
        int result = guest_policy_check_web_url(null_fd, "t", "https://github.com/", true, &url);
        return result == GUEST_EXIT_DENIED && denial_contains("web.persistent") ? 0 : 1;
    }) == 0 && prompts == 4);
    CHECK(on_thread(^int {
        return guest_policy_check_preview_url(null_fd, "t", "http://127.0.0.1:8000/", true, &url);
    }) == GUEST_EXIT_DENIED && prompts == 4);
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/", true); }) ==
            GUEST_EXIT_DENIED && prompts == 4);
    // Turned on, the host prompt names them; the prompt for a session
    // without them does not.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_WEB_PERSISTENT, GUEST_LEVEL_ALWAYS));
    guest_policy_apply(policy);
    CHECK(on_thread(^int {
        return guest_policy_check_web_url(null_fd, "t", "https://github.com/", true, &url);
    }) == 0 && prompts == 5 && seen.saved_signins);
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/", true); }) == 0);
    CHECK(prompts == 6 && seen.saved_signins);
    CHECK(on_thread(^int {
        return guest_policy_check_preview_url(null_fd, "t", "https://example.com/", true, &url);
    }) == 0 && prompts == 7 && seen.saved_signins);
    CHECK(on_thread(^int { return guest_policy_request_web_page("https://github.com/", false); }) == 0);
    CHECK(prompts == 8 && !seen.saved_signins);
    // Loopback pages ask nothing, and still need the switch.
    CHECK(on_thread(^int { return guest_policy_request_web_page("http://127.0.0.1:8000/", true); }) == 0);
    CHECK(prompts == 8);
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(on_thread(^int { return guest_policy_request_web_page("http://127.0.0.1:8000/", true); }) ==
            GUEST_EXIT_DENIED);
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    CHECK(on_thread(^int { return guest_policy_request_web_page("http://127.0.0.1:8000/", true); }) ==
            GUEST_EXIT_DENIED && prompts == 8);
    next_answer = GUEST_ANSWER_DENY;
    close(null_fd);
    free(policy);
}

// A page's own requests for the camera, the microphone and motion (WebKit's
// WKUIDelegate) are allowed to reach WebKit's prompt only while the covering
// capability is allowed without a prompt; refusals are logged.
static void test_web_page_devices(void) {
    struct guest_policy *policy = new_policy();
    guest_policy_apply(policy);
    guest_policy_set_prompt_handler(scripted_prompt, never_cancelled);
    guest_policy_clear_session();
    guest_activity_clear();
    prompts = 0;
    // Defaults: camera always, record ask, sensor once per session.
    CHECK(guest_policy_web_page_device_allowed(true, false, false, "example.com"));
    CHECK(!guest_policy_web_page_device_allowed(false, true, false, "example.com"));
    CHECK(!guest_policy_web_page_device_allowed(true, true, false, "example.com"));
    CHECK(!guest_policy_web_page_device_allowed(false, false, true, "example.com"));
    CHECK(!guest_policy_web_page_device_allowed(false, false, false, "example.com"));
    CHECK(prompts == 0);
    NSArray<GuestActivityEntry *> *entries = guest_activity_entries();
    CHECK(entries.count == 3);
    CHECK([entries.firstObject.target containsString:@"web page example.com"] && !entries.firstObject.allowed);
    // A session grant covers motion; safe mode and off refuse everything.
    next_answer = GUEST_ANSWER_SESSION;
    CHECK(ask(GUEST_CAP_SENSOR, "") == 0 && prompts == 1);
    CHECK(guest_policy_web_page_device_allowed(false, false, true, "example.com"));
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CAMERA, GUEST_LEVEL_OFF));
    guest_policy_apply(policy);
    CHECK(!guest_policy_web_page_device_allowed(true, false, false, "example.com"));
    guest_policy_defaults(policy);
    CHECK(guest_policy_set_level(policy, GUEST_CAP_RECORD, GUEST_LEVEL_ALWAYS));
    guest_policy_apply(policy);
    CHECK(guest_policy_web_page_device_allowed(true, true, false, "example.com"));
    policy->safe_mode = true;
    guest_policy_apply(policy);
    CHECK(!guest_policy_web_page_device_allowed(true, false, false, "example.com"));
    guest_policy_defaults(policy);
    guest_policy_apply(policy);
    guest_policy_clear_session();
    next_answer = GUEST_ANSWER_DENY;
    free(policy);
}

static void test_decode_fuzz(void) {
    // Stored state that is damaged in any way decodes to a valid policy or
    // is refused; it never crashes. Deterministic mutations of a full policy.
    struct guest_policy *policy = new_policy(), *decoded = new_policy();
    policy->safe_mode = true;
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_OPEN_WEB, "github.com", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_SHORTCUT, "Backup \xf0\x9f\x93\xa6", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(policy, GUEST_CAP_DOWNLOAD, "example.org", GUEST_LEVEL_OFF));
    NSData *original = guest_policy_encode(policy);
    uint64_t state = 0x5eed;
    static const char *const replacements[] = {
        "null", "true", "1e999", "-1", "[]", "{}", "\"\"", "\"always\"", "\"\\u0000\"", "1.5",
        "{\"version\":1}", "\"\\ud800\"", "9223372036854775808",
    };
    for (int i = 0; i < 5000; i++) {
        NSMutableData *data = [original mutableCopy];
        uint8_t *bytes = data.mutableBytes;
        int edits = 1 + (int) (state % 4);
        for (int j = 0; j < edits && data.length > 0; j++) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            size_t at = (size_t) (state % data.length);
            switch ((state >> 32) % 4) {
                case 0: bytes[at] = (uint8_t) (state >> 40); break;
                case 1: data.length = at; bytes = data.mutableBytes; break;
                case 2: {
                    const char *text = replacements[(state >> 40) % (sizeof(replacements) / sizeof(replacements[0]))];
                    [data replaceBytesInRange:NSMakeRange(at, MIN((size_t) ((state >> 48) % 12), data.length - at))
                            withBytes:text length:strlen(text)];
                    bytes = data.mutableBytes;
                    break;
                }
                default: [data appendData:[data copy]]; bytes = data.mutableBytes; break;
            }
        }
        guest_policy_defaults(decoded);
        if (!guest_policy_decode(data, decoded))
            continue;
        for (int c = 0; c < GUEST_CAP_COUNT; c++) {
            const struct guest_capability_info *info = guest_capability_get((enum guest_capability) c);
            CHECK(decoded->levels[c] < GUEST_LEVEL_COUNT && (info->levels & GUEST_LEVEL_BIT(decoded->levels[c])));
        }
        for (int l = 0; l < GUEST_POLICY_LISTS; l++) {
            CHECK(decoded->lists[l].count <= GUEST_POLICY_LIST_MAX);
            for (unsigned e = 0; e < decoded->lists[l].count; e++)
                CHECK(memchr(decoded->lists[l].entries[e].key, '\0', GUEST_POLICY_KEY_MAX) != NULL);
        }
        // Whatever was accepted survives a round trip unchanged.
        struct guest_policy *again = new_policy();
        CHECK(guest_policy_decode(guest_policy_encode(decoded), again));
        CHECK([guest_policy_encode(decoded) isEqualToData:guest_policy_encode(again)]);
        free(again);
    }
    free(policy);
    free(decoded);
}

int main(void) {
    @autoreleasepool {
        test_format();
        test_storage();
        test_requests();
        test_race();
        test_always_allow();
        test_urls();
        test_test_requests();
        test_self_test_grants();
        test_safe_mode_and_status();
        test_commands();
        test_activity();
        test_device_services();
        test_net_listen();
        test_host_bus_requests();
        test_jit_requests();
        test_bluetooth_requests();
        test_gap_requests();
        test_web_sessions();
        test_web_page_devices();
        test_decode_fuzz();
    }
    printf("policy-broker-ok %u checks\n", checks);
    return 0;
}
