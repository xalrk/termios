// The permission broker (see GuestPolicy.h and docs/GUEST_POLICY.md):
// policy storage in the Keychain, session state, prompts and logging around
// the decision core in GuestPolicyCore.c.

#if (defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX) || defined(GUEST_POLICY_STANDALONE)

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#import "GuestPolicy.h"
#import "GuestActivity.h"
#import "GuestCommandPolicy.h"

#ifndef GUEST_POLICY_STANDALONE
#include "kernel/task.h"
#include "kernel/errno.h"
#include "fs/real.h"
#include "fs/sock.h"
#import <UIKit/UIKit.h>
#import "AppGroup.h"
#include "LocationKeepAlive.h"
#import "KeepAlive.h"
void guest_consent_install(void);
void guest_permissions_command_init(void);
void guest_sudo_init(void);
#else
#define _EPERM (-1)
#define _EACCES (-13)
// Tests read the kernel switch here.
static bool device_services_switch;
static void sock_set_device_services_allowed(bool allowed) {
    device_services_switch = allowed;
}
bool guest_policy_test_device_services(void) {
    return device_services_switch;
}
static bool net_listen_switch;
static void sock_set_net_listen_allowed(bool allowed) {
    net_listen_switch = allowed;
}
bool guest_policy_test_net_listen(void) {
    return net_listen_switch;
}
#endif

#define POLICY_FORMAT_VERSION 1
#define STATUS_SCHEMA 1
#define RELOAD_INTERVAL 30.0
#define PROMPT_QUEUE_LIMIT 120.0
// Rate limits shorter than this are waited out.
#define RATE_WAIT_LIMIT 10.0
#define PROMPT_QUEUE_POLL_US 100000
#define DISPLAY_TARGET_CHARS 200
#define DISPLAY_DETAIL_CHARS 600
#define SHORTCUT_PREVIEW_CHARS 200
#define KEYCHAIN_MISSING_ENTITLEMENT (-34018)

NSNotificationName const GuestPolicyChangedNotification = @"GuestPolicyChangedNotification";

// Everything below is guarded by policy_lock.
static pthread_mutex_t policy_lock = PTHREAD_MUTEX_INITIALIZER;
static struct guest_policy policy;
static struct guest_session session;
// Counts the times session grants and holds were ended, by leaving the app or by
// a changed setting; under policy_lock.
static unsigned long grant_epoch;
// See guest_policy_departures in the header; written under policy_lock.
static _Atomic unsigned long departures;
static __thread unsigned long request_departures;
static bool loaded;
static enum guest_policy_storage storage = GUEST_POLICY_DEFAULTS;
static OSStatus storage_status;
static double last_load;
static bool test_requests;
static char storage_text[256];

static guest_prompt_handler prompt_handler;
static bool (*prompt_cancelled)(void);
// Held by the thread whose prompt is showing, so prompts come one at a time.
static pthread_mutex_t prompt_lock = PTHREAD_MUTEX_INITIALIZER;

static __thread char last_denial[512];
// For statuses other than 5: what to tell the program.
static __thread char last_status_text[160];
// Requests made on this thread, for the dispatcher's check of handlers.
static __thread unsigned thread_requests;
// Set by the URL helpers for the prompt they lead to.
static __thread struct {
    bool idn, insecure, rows, saved_signins;
} url_context;
// Set by guest_policy_request_for: the program a request is made for when
// the calling thread is not that program's own.
static __thread const struct guest_requester *requester;
// How long a request for a program waits for another program's prompt: no
// longer than that prompt may stay open by itself.
#define REQUESTER_QUEUE_LIMIT 60.0

static const char *requester_id(void) {
    return requester != NULL && requester->id != NULL ? requester->id : "";
}

// Set by guest_policy_set_scope: the scope of this thread's requests.
static __thread char request_scope[GUEST_SCOPE_MAX];

void guest_policy_set_scope(const char *scope) {
    snprintf(request_scope, sizeof(request_scope), "%s", scope != NULL ? scope : "");
}

bool guest_policy_requester_gone(void) {
    return requester != NULL && requester->wanted != NULL && !requester->wanted(requester->context);
}

static bool cancelled_now(void) {
    return (prompt_cancelled != NULL && prompt_cancelled()) || guest_policy_requester_gone();
}

static double now(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (double) time.tv_sec + (double) time.tv_nsec / 1e9;
}

static NSString *display(const char *text, size_t limit) {
    char *escaped = guest_display_escape(text, limit);
    NSString *result = escaped != NULL ? [NSString stringWithUTF8String:escaped] : nil;
    free(escaped);
    return result ?: @"";
}

// --- Storage ---

static NSString *const kPolicyService = @"guest-policy";
static NSString *const kPolicyAccount = @"policy";

#ifdef GUEST_POLICY_STANDALONE
// Tests replace the Keychain with this.
static NSData *memory_item;
static OSStatus memory_status = errSecItemNotFound;
static bool memory_saved;
// A missing item here stands for a fresh install: nothing was saved before.
void guest_policy_test_store(NSData *data, OSStatus status) {
    memory_item = data;
    memory_status = status;
    if (status == errSecItemNotFound)
        memory_saved = false;
}
// The item disappears but the record that one was saved stays, as after
// signing the app again under another team.
void guest_policy_test_lose_item(void) {
    memory_item = nil;
    memory_status = errSecItemNotFound;
}
static bool store_saved_before(void) {
    return memory_saved;
}
static void store_mark_saved(void) {
    memory_saved = true;
}
NSData *guest_policy_test_stored(void) {
    return memory_item;
}
static void load_locked(void);
void guest_policy_test_reload(void) {
    pthread_mutex_lock(&policy_lock);
    load_locked();
    pthread_mutex_unlock(&policy_lock);
}
static OSStatus store_read(NSData **data) {
    if (memory_status == errSecSuccess)
        *data = memory_item;
    return memory_status;
}
static OSStatus store_write(NSData *data) {
    if (memory_status != errSecSuccess && memory_status != errSecItemNotFound)
        return memory_status;
    memory_item = data;
    memory_status = errSecSuccess;
    return errSecSuccess;
}
static NSString *store_group(void) {
    return @"test";
}
static bool test_before_first_unlock;
void guest_policy_test_before_first_unlock(bool value) {
    test_before_first_unlock = value;
}
static bool before_first_unlock(void) {
    return test_before_first_unlock;
}
static int test_unlock_markers;
static void ensure_unlock_marker(void) {
    test_unlock_markers++;
}
// How many times the marker below was made sure of.
int guest_policy_test_unlock_markers(void) {
    return test_unlock_markers;
}
#else
// The item is pinned to the app's own application identifier, so a team-wide
// access group added by a re-signing tool is never used.
static NSString *access_group;
static bool access_group_checked;

static NSMutableDictionary *item_query(void) {
    if (!access_group_checked) {
        access_group = CurrentAppIdentifier();
        access_group_checked = true;
    }
    NSMutableDictionary *query = [@{
        (__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
        (__bridge id) kSecAttrService: kPolicyService,
        (__bridge id) kSecAttrAccount: kPolicyAccount,
    } mutableCopy];
    if (access_group != nil)
        query[(__bridge id) kSecAttrAccessGroup] = access_group;
    return query;
}

static OSStatus store_read(NSData **data) {
    for (;;) {
        NSMutableDictionary *query = item_query();
        query[(__bridge id) kSecReturnData] = @YES;
        query[(__bridge id) kSecMatchLimit] = (__bridge id) kSecMatchLimitOne;
        CFTypeRef result = NULL;
        OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef) query, &result);
        if (status == KEYCHAIN_MISSING_ENTITLEMENT && access_group != nil) {
            access_group = nil;
            continue;
        }
        if (status == errSecSuccess) {
            id value = CFBridgingRelease(result);
            if (![value isKindOfClass:NSData.class])
                return errSecDecode;
            *data = value;
        }
        return status;
    }
}

static OSStatus store_write(NSData *data) {
    NSDictionary *attributes = @{
        (__bridge id) kSecValueData: data,
        (__bridge id) kSecAttrAccessible: (__bridge id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    for (;;) {
        NSMutableDictionary *query = item_query();
        OSStatus status = SecItemUpdate((__bridge CFDictionaryRef) query, (__bridge CFDictionaryRef) attributes);
        if (status == errSecItemNotFound) {
            [query addEntriesFromDictionary:attributes];
            status = SecItemAdd((__bridge CFDictionaryRef) query, NULL);
        }
        if (status == KEYCHAIN_MISSING_ENTITLEMENT && access_group != nil) {
            access_group = nil;
            continue;
        }
        return status;
    }
}

static NSString *store_group(void) {
    return access_group ?: @"the app's default group";
}

// Whether a policy was ever saved or read on this installation. Kept beside
// the app's other settings, which go with the app's data (a guest program
// cannot change it), while the item itself is in the Keychain.
static NSString *const kPolicySavedKey = @"GuestPolicySaved";

static bool store_saved_before(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:kPolicySavedKey];
}

static void store_mark_saved(void) {
    if (!store_saved_before())
        [NSUserDefaults.standardUserDefaults setBool:YES forKey:kPolicySavedKey];
}

// Before the first unlock after a restart the Keychain may answer "not found"
// for an item it cannot read yet. A file of the item's protection class tells
// that state apart: it cannot be opened until that unlock. It is made
// whenever it is missing while it can be made: when the policy is read,
// whatever the answer, and when protected data becomes available.
static NSString *unlock_marker_path(void) {
    NSString *library = NSSearchPathForDirectoriesInDomains(NSLibraryDirectory, NSUserDomainMask, YES).firstObject;
    return library != nil ? [library stringByAppendingPathComponent:@"guest-policy-unlock-check"] : nil;
}

static void ensure_unlock_marker(void) {
    NSString *path = unlock_marker_path();
    struct stat status;
    if (path == nil || lstat(path.fileSystemRepresentation, &status) == 0 || errno != ENOENT)
        return;
    [NSFileManager.defaultManager createFileAtPath:path contents:[NSData data]
            attributes:@{NSFileProtectionKey: NSFileProtectionCompleteUntilFirstUserAuthentication}];
}

static bool before_first_unlock(void) {
    NSString *path = unlock_marker_path();
    if (path == nil)
        return false;
    int fd = open(path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        close(fd);
        return false;
    }
    if (errno == EPERM || errno == EACCES)
        return true;
    if (errno == ENOENT)
        ensure_unlock_marker();
    return false;
}
#endif

static void describe_storage_locked(void) {
    switch (storage) {
        case GUEST_POLICY_STORED:
#ifndef GUEST_POLICY_STANDALONE
            if (access_group == nil && CurrentAppIdentifier() != nil) {
                snprintf(storage_text, sizeof(storage_text), "Stored in the Keychain's default group, not the app's "
                        "own: another app signed by the same team may be able to read or replace it.");
                break;
            }
#endif
            snprintf(storage_text, sizeof(storage_text),
                    "Stored in the Keychain on this device only (%s).", store_group().UTF8String);
            break;
        case GUEST_POLICY_DEFAULTS:
            snprintf(storage_text, sizeof(storage_text), "Defaults; nothing has been changed yet.");
            break;
        case GUEST_POLICY_UNREADABLE:
            snprintf(storage_text, sizeof(storage_text),
                    "The stored policy could not be read (error %d); safe mode is on until it can.",
                    (int) storage_status);
            break;
        case GUEST_POLICY_UNSAVED:
            snprintf(storage_text, sizeof(storage_text),
                    "The latest change could not be saved (error %d); it applies until Termios quits.",
                    (int) storage_status);
            break;
        case GUEST_POLICY_MISSING:
            snprintf(storage_text, sizeof(storage_text), "The saved policy is gone from the Keychain (Termios may "
                    "have been signed again or moved to another device); safe mode is on until the settings are "
                    "saved again.");
            break;
    }
}

// Kernel switches that follow the policy; called whenever it changes.
static void apply_switches_locked(void) {
    sock_set_device_services_allowed(
            guest_policy_effective_level(&policy, GUEST_CAP_DEVICE_SERVICES) == GUEST_LEVEL_ALWAYS);
    sock_set_net_listen_allowed(guest_policy_effective_level(&policy, GUEST_CAP_NET_LISTEN) == GUEST_LEVEL_ALWAYS);
}

// A missing item means defaults on a new installation. An item that exists
// but cannot be read or parsed means safe mode, since it may have held
// stricter settings, and so does an item that is missing although one was
// saved before (the Keychain group changed when the app was signed again
// under another team, or the app's data was restored to another device).
// Every status but success and "not found" counts as unreadable, the
// documented answer before the first unlock (errSecInteractionNotAllowed)
// among them; "not found" before that unlock counts as unreadable too.
static void load_locked(void) {
    last_load = now();
    NSData *data = nil;
    OSStatus status = store_read(&data);
    struct guest_policy *decoded = malloc(sizeof(*decoded));
    storage_status = status;
    if (status == errSecSuccess && decoded != NULL && guest_policy_decode(data, decoded)) {
        policy = *decoded;
        storage = GUEST_POLICY_STORED;
        store_mark_saved();
        // A phone whose policy is stored needs the marker as much as a new
        // installation: the next restart may answer "not found".
        ensure_unlock_marker();
    } else if (status == errSecItemNotFound && before_first_unlock()) {
        guest_policy_defaults(&policy);
        policy.safe_mode = true;
        storage = GUEST_POLICY_UNREADABLE;
    } else if (status == errSecItemNotFound && !store_saved_before()) {
        guest_policy_defaults(&policy);
        storage = GUEST_POLICY_DEFAULTS;
    } else if (status == errSecItemNotFound) {
        guest_policy_defaults(&policy);
        policy.safe_mode = true;
        storage = GUEST_POLICY_MISSING;
    } else {
        guest_policy_defaults(&policy);
        policy.safe_mode = true;
        storage = GUEST_POLICY_UNREADABLE;
    }
    free(decoded);
    loaded = true;
    apply_switches_locked();
    describe_storage_locked();
}

static void ensure_loaded_locked(void) {
    if (!loaded || ((storage == GUEST_POLICY_UNREADABLE || storage == GUEST_POLICY_MISSING) &&
            now() - last_load > RELOAD_INTERVAL))
        load_locked();
}

static void post_changed(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:GuestPolicyChangedNotification object:nil];
    });
}

void guest_policy_reload_if_unreadable(void) {
    pthread_mutex_lock(&policy_lock);
    bool reload = !loaded || storage == GUEST_POLICY_UNREADABLE || storage == GUEST_POLICY_MISSING;
    if (reload)
        load_locked();
    pthread_mutex_unlock(&policy_lock);
    if (reload)
        post_changed();
}

// --- JSON ---

NSData *guest_policy_encode(const struct guest_policy *value) {
    NSMutableDictionary *levels = [NSMutableDictionary dictionary];
    NSMutableDictionary *lists = [NSMutableDictionary dictionary];
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        const struct guest_capability_info *info = guest_capability_get(i);
        NSString *identifier = @(info->id);
        levels[identifier] = @(guest_level_id(value->levels[i]));
        int index = guest_policy_list_index(i);
        if (index < 0)
            continue;
        NSMutableDictionary *entries = [NSMutableDictionary dictionary];
        const struct guest_policy_list *list = &value->lists[index];
        for (unsigned j = 0; j < list->count; j++) {
            NSString *key = [NSString stringWithUTF8String:list->entries[j].key];
            if (key != nil)
                entries[key] = @(guest_level_id(list->entries[j].level));
        }
        lists[identifier] = entries;
    }
    NSDictionary *object = @{
        @"version": @(POLICY_FORMAT_VERSION),
        @"safe_mode": @(value->safe_mode),
        @"levels": levels,
        @"lists": lists,
    };
    return [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys error:nil];
}

// Structure errors fail the whole decode; unknown capabilities and invalid
// levels or entries are skipped, leaving the defaults.
bool guest_policy_decode(NSData *data, struct guest_policy *value) {
    if (data == nil)
        return false;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![object isKindOfClass:NSDictionary.class])
        return false;
    NSDictionary *root = object;
    id version = root[@"version"], safe = root[@"safe_mode"], levels = root[@"levels"], lists = root[@"lists"];
    if (![version isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef) version) == CFBooleanGetTypeID() ||
            [version intValue] != POLICY_FORMAT_VERSION ||
            ![safe isKindOfClass:NSNumber.class] || (levels != nil && ![levels isKindOfClass:NSDictionary.class]) ||
            (lists != nil && ![lists isKindOfClass:NSDictionary.class]))
        return false;
    guest_policy_defaults(value);
    value->safe_mode = [safe boolValue];
    for (id name in levels) {
        id level = levels[name];
        int capability = [name isKindOfClass:NSString.class] ? guest_capability_from_id([name UTF8String]) : -1;
        int parsed = [level isKindOfClass:NSString.class] ? guest_level_from_id([level UTF8String]) : -1;
        if (capability >= 0 && parsed >= 0)
            guest_policy_set_level(value, capability, parsed);
    }
    for (id name in lists) {
        id entries = lists[name];
        int capability = [name isKindOfClass:NSString.class] ? guest_capability_from_id([name UTF8String]) : -1;
        if (capability < 0 || ![entries isKindOfClass:NSDictionary.class])
            continue;
        for (id key in entries) {
            id level = entries[key];
            int parsed = [level isKindOfClass:NSString.class] ? guest_level_from_id([level UTF8String]) : -1;
            if ([key isKindOfClass:NSString.class] && parsed >= 0)
                guest_policy_set_entry(value, capability, [key UTF8String], parsed);
        }
    }
    return true;
}

// --- Requests ---

static NSString *claimed_process(void) {
    if (requester != NULL)
        return display(requester->process != NULL ? requester->process : "unknown program", 160);
#ifndef GUEST_POLICY_STANDALONE
    struct task *task = current;
    if (task == NULL)
        return @"Termios";
    char name[sizeof(task->comm) + 1] = {0}, parent_name[sizeof(task->comm) + 1] = {0};
    memcpy(name, task->comm, sizeof(task->comm));
    int pid = task->pid, parent_pid = 0;
    lock(&pids_lock);
    struct task *parent = task->parent;
    if (parent != NULL) {
        memcpy(parent_name, parent->comm, sizeof(parent->comm));
        parent_pid = parent->pid;
    }
    unlock(&pids_lock);
    NSString *text = [NSString stringWithFormat:@"%@ (pid %d)", display(name, 32), pid];
    if (parent_pid != 0)
        text = [text stringByAppendingFormat:@", started by %@ (pid %d)", display(parent_name, 32), parent_pid];
    return text;
#else
    return @"test";
#endif
}

NSString *guest_policy_program(void) {
    return claimed_process();
}

static void deny_text(enum guest_capability capability, const char *key, const char *why) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    snprintf(last_denial, sizeof(last_denial), "%s%s%.200s: %s", info != NULL ? info->id : "unknown",
            key != NULL && key[0] != '\0' ? " " : "", key != NULL ? key : "", why);
}

static void record_activity(const struct guest_capability_info *info, const char *key, const char *detail,
        NSString *decision, NSString *process, bool allowed, bool test) {
    NSString *target = display(key != NULL && key[0] != '\0' ? key : (detail != NULL ? detail : ""),
            DISPLAY_TARGET_CHARS);
    // Labelled rows read as one line in the log.
    target = [target stringByReplacingOccurrencesOfString:@"\\u{001E}" withString:@"; "];
    if (test)
        decision = [@"test, " stringByAppendingString:decision];
    // Allowed device facts and haptics are routine and cheap to repeat; left
    // out so they cannot flush what matters from the log.
    if (allowed && !test && (info == guest_capability_get(GUEST_CAP_INFO) ||
            info == guest_capability_get(GUEST_CAP_HAPTIC)))
        return;
    guest_activity_record(@(info->title), target, decision, process, allowed);
}

static bool acquire_prompt_lock(enum guest_answer *answer) {
    for (double waited = 0;; waited += PROMPT_QUEUE_POLL_US / 1e6) {
        if (pthread_mutex_trylock(&prompt_lock) == 0)
            return true;
        if (cancelled_now()) {
            *answer = GUEST_ANSWER_CANCELLED;
            return false;
        }
        if (waited >= (requester != NULL ? REQUESTER_QUEUE_LIMIT : PROMPT_QUEUE_LIMIT)) {
            *answer = GUEST_ANSWER_UNAVAILABLE;
            return false;
        }
        usleep(PROMPT_QUEUE_POLL_US);
    }
}

// Status and message for an answer that did not allow.
static int answer_status(enum guest_capability capability, const char *key, enum guest_answer answer) {
    deny_text(capability, key, guest_answer_text(answer));
    switch (answer) {
        case GUEST_ANSWER_UNAVAILABLE: return GUEST_EXIT_BACKGROUND;
        case GUEST_ANSWER_TIMEOUT: return GUEST_EXIT_TIMEOUT;
        case GUEST_ANSWER_CANCELLED: return 1;
        default: return GUEST_EXIT_DENIED;
    }
}

// Sleeps up to seconds in short slices; false when the command is cancelled.
static bool wait_cancellable(double seconds) {
    for (double waited = 0; waited < seconds; waited += PROMPT_QUEUE_POLL_US / 1e6) {
        if (cancelled_now())
            return false;
        usleep(PROMPT_QUEUE_POLL_US);
    }
    return true;
}

// What became of an "Always Allow" answer (apply_always).
enum always_result { ALWAYS_NOT_MADE, ALWAYS_SAVED, ALWAYS_NOT_SAVED };
static enum always_result apply_always(enum guest_capability capability, const char *key, bool authenticated);

static int request(enum guest_capability capability, const char *target, const char *detail, bool test,
        bool *prompted) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (prompted != NULL)
        *prompted = false;
    thread_requests++;
    request_departures = departures;
    last_status_text[0] = '\0';
    if (info == NULL) {
        snprintf(last_denial, sizeof(last_denial), "unknown capability");
        return GUEST_EXIT_DENIED;
    }
    @autoreleasepool {
        NSString *process = claimed_process();
        char key[GUEST_POLICY_KEY_MAX];
        if (!guest_policy_canonical_key(capability, target != NULL ? target : "", key, sizeof(key))) {
            deny_text(capability, target, guest_reason_text(GUEST_REASON_INVALID));
            record_activity(info, target, detail, @"denied: not a valid target", process, false, test);
            return GUEST_EXIT_DENIED;
        }

        enum guest_answer answer = GUEST_ANSWER_UNAVAILABLE;
        bool asked = false, queue_full = false;
        // Set when Always Allow fell back to once or could not be saved: the
        // activity entry says so.
        NSString *always_note = nil;
        // A refusal under "Deny for now" goes in the activity log once per hold.
        bool hold_logged = false;
        struct guest_decision decision;
        for (;;) {
            pthread_mutex_lock(&policy_lock);
            ensure_loaded_locked();
            decision = guest_policy_decide_signed_in(&policy, &session, capability, key, requester_id(), request_scope,
                    url_context.saved_signins, now());
            if (decision.verdict == GUEST_VERDICT_ALLOW && !test)
                guest_session_record_signed_in(&session, capability, key, requester_id(), request_scope,
                        url_context.saved_signins, true, false, GUEST_ANSWER_ONCE, now());
            if (decision.reason == GUEST_REASON_HELD)
                hold_logged = !guest_session_hold_refused(&session, capability, key, now());
            pthread_mutex_unlock(&policy_lock);
            // Short rate-limit waits are waited out rather than refused, except
            // on the main thread, which must never sleep: refused there.
            bool limited = decision.reason == GUEST_REASON_RATE_LIMITED || decision.reason == GUEST_REASON_PROMPT_LIMIT;
            if (decision.verdict != GUEST_VERDICT_DENY || !limited || decision.retry_after > RATE_WAIT_LIMIT ||
                    [NSThread isMainThread])
                break;
            if (!wait_cancellable(decision.retry_after + 0.05)) {
                answer = GUEST_ANSWER_CANCELLED;
                asked = true;
                break;
            }
        }
        if (!asked && decision.verdict == GUEST_VERDICT_PROMPT) {
            asked = true;
            if ([NSThread isMainThread] || prompt_handler == NULL) {
                answer = GUEST_ANSWER_UNAVAILABLE;
            } else if (!acquire_prompt_lock(&answer)) {
                queue_full = answer == GUEST_ANSWER_UNAVAILABLE;
            } else {
                // Another prompt may have decided this target meanwhile.
                pthread_mutex_lock(&policy_lock);
                ensure_loaded_locked();
                unsigned long epoch = grant_epoch;
                decision = guest_policy_decide_signed_in(&policy, &session, capability, key, requester_id(),
                        request_scope, url_context.saved_signins, now());
                if (decision.verdict == GUEST_VERDICT_ALLOW && !test)
                    guest_session_record_signed_in(&session, capability, key, requester_id(), request_scope,
                            url_context.saved_signins, true, false, GUEST_ANSWER_ONCE, now());
                if (decision.reason == GUEST_REASON_HELD)
                    hold_logged = !guest_session_hold_refused(&session, capability, key, now());
                pthread_mutex_unlock(&policy_lock);
                if (decision.verdict == GUEST_VERDICT_PROMPT && guest_policy_requester_gone()) {
                    // The program stopped waiting (canceled, closed, exited)
                    // while another prompt was open: no prompt for it.
                    answer = GUEST_ANSWER_CANCELLED;
                } else if (decision.verdict == GUEST_VERDICT_PROMPT) {
                    NSString *processText = process;
                    // Whether the change "Always Allow" makes needs
                    // authentication, decided as in Settings.
                    bool always_needs_auth = true;
                    if (decision.offer_always && !test) {
                        pthread_mutex_lock(&policy_lock);
                        struct guest_policy changed = policy;
                        if (guest_policy_set_always(&changed, capability, key))
                            always_needs_auth = guest_policy_change_needs_auth(&policy, &changed);
                        pthread_mutex_unlock(&policy_lock);
                    }
                    struct guest_prompt prompt = {
                        .capability = capability,
                        .target = key,
                        .detail = detail,
                        .process = processText.UTF8String,
                        .offer_session = decision.offer_session && !test,
                        // The prompt has one refusal, Deny: no "Deny for Now".
                        .offer_hold = false,
                        .offer_always = decision.offer_always && !test,
                        .always_needs_auth = always_needs_auth,
                        .needs_auth = decision.needs_auth,
                        .idn = url_context.idn,
                        .insecure = url_context.insecure,
                        .test = test,
                        .rows = url_context.rows,
                        .saved_signins = url_context.saved_signins,
                    };
                    answer = prompt_handler(&prompt);
                    // Only a prompt that offered it can answer Always Allow.
                    if (answer == GUEST_ANSWER_ALWAYS && !prompt.offer_always) {
                        answer = GUEST_ANSWER_ONCE;
                    } else if (answer == GUEST_ANSWER_ALWAYS) {
                        switch (apply_always(capability, key, prompt.always_needs_auth)) {
                            case ALWAYS_NOT_MADE:
                                answer = GUEST_ANSWER_ONCE;
                                always_note = @"allowed once by the user: Always Allow changed nothing (the "
                                        "allow-list is full, or safe mode is on)";
                                break;
                            case ALWAYS_NOT_SAVED:
                                always_note = @"always allowed by the user, but not saved: the change lasts until "
                                        "Termios quits";
                                break;
                            case ALWAYS_SAVED:
                                break;
                        }
                    }
                    bool shown = answer != GUEST_ANSWER_UNAVAILABLE;
                    bool allowed = answer == GUEST_ANSWER_ONCE || answer == GUEST_ANSWER_SESSION ||
                            answer == GUEST_ANSWER_ALWAYS;
                    // Recorded before the next prompt may start. A test
                    // takes a prompt token and starts a cooldown like a real
                    // request, but is never granted anything.
                    pthread_mutex_lock(&policy_lock);
                    // Grants and holds ended while the prompt was up (the
                    // app went to the background, a setting changed): the answer counts for
                    // this request only.
                    enum guest_answer kept = answer;
                    if (grant_epoch != epoch && answer == GUEST_ANSWER_SESSION)
                        kept = GUEST_ANSWER_ONCE;
                    else if (grant_epoch != epoch && answer == GUEST_ANSWER_HOLD)
                        kept = GUEST_ANSWER_DENY;
                    if (!test)
                        guest_session_record_signed_in(&session, capability, key, requester_id(), request_scope,
                                url_context.saved_signins, allowed, shown, kept, now());
                    else
                        guest_session_record_signed_in(&session, capability, key, requester_id(), request_scope,
                                url_context.saved_signins, false, shown, allowed ? GUEST_ANSWER_CANCELLED : answer, now());
                    pthread_mutex_unlock(&policy_lock);
                } else {
                    asked = false;
                }
                pthread_mutex_unlock(&prompt_lock);
            }
        }

        if (!asked) {
            bool allowed = decision.verdict == GUEST_VERDICT_ALLOW;
            NSString *text = allowed ? @(guest_reason_text(decision.reason)) :
                    [@"denied: " stringByAppendingString:@(guest_reason_text(decision.reason))];
            if (decision.reason == GUEST_REASON_HELD)
                text = @"denied for now by the user; further requests are refused without a prompt or entry";
            if (!hold_logged)
                record_activity(info, key, detail, text, process, allowed, test);
            if (allowed)
                return 0;
            deny_text(capability, key, guest_reason_text(decision.reason));
            if (decision.reason == GUEST_REASON_RATE_LIMITED || decision.reason == GUEST_REASON_PROMPT_LIMIT ||
                    decision.reason == GUEST_REASON_DIALOG_BACKOFF) {
                snprintf(last_status_text, sizeof(last_status_text), "%s; try again in %.0f s",
                        guest_reason_text(decision.reason), decision.retry_after + 0.5);
                return GUEST_EXIT_LATER;
            }
            if (decision.reason == GUEST_REASON_DIALOG_BUSY) {
                snprintf(last_status_text, sizeof(last_status_text), "another dialog is open; try again");
                return GUEST_EXIT_BUSY;
            }
            return GUEST_EXIT_DENIED;
        }

        if (prompted != NULL)
            *prompted = answer != GUEST_ANSWER_UNAVAILABLE && answer != GUEST_ANSWER_CANCELLED;
        bool allowed = answer == GUEST_ANSWER_ONCE || answer == GUEST_ANSWER_SESSION || answer == GUEST_ANSWER_ALWAYS;
        record_activity(info, key, detail, queue_full ? @"another permission prompt stayed open" :
                always_note ?: @(guest_answer_text(answer)), process, allowed, test);
        if (allowed)
            return 0;
        if (queue_full) {
            deny_text(capability, key, "another permission prompt stayed open");
            snprintf(last_status_text, sizeof(last_status_text), "another permission prompt is open; try again");
            return GUEST_EXIT_BUSY;
        }
        int status = answer_status(capability, key, answer);
        if (status == GUEST_EXIT_BACKGROUND)
            snprintf(last_status_text, sizeof(last_status_text), "Termios is not in the foreground to ask");
        else if (status == GUEST_EXIT_TIMEOUT)
            snprintf(last_status_text, sizeof(last_status_text), "no answer to the permission prompt");
        return status;
    }
}

int guest_policy_request(enum guest_capability capability, const char *target, const char *detail) {
    int status = request(capability, target, detail, false, NULL);
    url_context.idn = url_context.insecure = url_context.rows = url_context.saved_signins = false;
    return status;
}

int guest_policy_request_for(enum guest_capability capability, const char *target, const char *rows,
        const struct guest_requester *who) {
    requester = who;
    url_context.rows = true;
    int status = guest_policy_request(capability, target, rows);
    requester = NULL;
    return status;
}

int guest_policy_check_rows(int fd, const char *name, enum guest_capability capability, const char *target,
        const char *rows) {
    url_context.rows = true;
    return guest_policy_check(fd, name, capability, target, rows);
}

int guest_policy_check(int fd, const char *name, enum guest_capability capability, const char *target,
        const char *detail) {
    int status = guest_policy_request(capability, target, detail);
    if (status == GUEST_EXIT_DENIED && fd >= 0)
        dprintf(fd, "%s: denied by policy (%s)\n", name, last_denial);
    else if (status != 0 && fd >= 0)
        dprintf(fd, "%s: %s (%s)\n", name, last_status_text[0] != '\0' ? last_status_text : "not allowed now",
                guest_capability_get(capability) != NULL ? guest_capability_get(capability)->id : "");
    return status;
}

const char *guest_policy_last_status(void) {
    return last_status_text;
}

const char *guest_policy_last_denial(void) {
    return last_denial;
}

// saved_signins: for a page that uses them (guest_policy_decide_signed_in).
static bool allowed_now(enum guest_capability capability, const char *target, bool saved_signins) {
    char key[GUEST_POLICY_KEY_MAX];
    if (!guest_policy_canonical_key(capability, target != NULL ? target : "", key, sizeof(key)))
        return false;
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    bool allowed = guest_policy_decide_signed_in(&policy, &session, capability, key, requester_id(), request_scope,
            saved_signins, now()).verdict == GUEST_VERDICT_ALLOW;
    pthread_mutex_unlock(&policy_lock);
    return allowed;
}

bool guest_policy_allowed_now(enum guest_capability capability, const char *target) {
    return allowed_now(capability, target, false);
}

bool guest_policy_allowed_always(enum guest_capability capability, const char *target) {
    char key[GUEST_POLICY_KEY_MAX];
    if (!guest_policy_canonical_key(capability, target != NULL ? target : "", key, sizeof(key)))
        return false;
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    struct guest_decision decision = guest_policy_decide_scoped(&policy, &session, capability, key, requester_id(),
            request_scope, now());
    pthread_mutex_unlock(&policy_lock);
    return decision.verdict == GUEST_VERDICT_ALLOW && decision.reason == GUEST_REASON_ALWAYS;
}

bool guest_policy_still_allowed(enum guest_capability capability, bool without_asking) {
    return without_asking ? guest_policy_allowed_now(capability, "") :
            guest_policy_level_now(capability) != GUEST_LEVEL_OFF;
}

int guest_policy_request_web_page(const char *text, bool persistent) {
    // Checked for every action, so turning it off ends what open sessions
    // with saved sign-ins can do; a switch, so it never prompts.
    // Only a refusal goes in the activity log: the host request below logs
    // each action.
    if (persistent && !guest_policy_allowed_now(GUEST_CAP_WEB_PERSISTENT, "")) {
        int status = guest_policy_request(GUEST_CAP_WEB_PERSISTENT, "", NULL);
        if (status != 0)
            return status;
    }
    struct guest_url *url = malloc(sizeof(*url));
    if (url == NULL)
        return GUEST_EXIT_DENIED;
    int status = 0;
    if (text != NULL && guest_url_parse(text, url, NULL) && guest_scheme_is_web(url->scheme)) {
        bool local = url->host_class == GUEST_HOST_LOOPBACK;
        url_context.idn = url->idn;
        url_context.insecure = strcmp(url->scheme, "http") == 0 && !local;
        url_context.saved_signins = persistent;
        status = guest_policy_request(local ? GUEST_CAP_WEB_LOCAL : GUEST_CAP_WEB_REMOTE, local ? "" : url->host,
                url->canonical);
    }
    free(url);
    return status;
}

bool guest_policy_web_page_device_allowed(bool camera, bool microphone, bool motion, const char *origin) {
    const enum guest_capability wanted[] = {GUEST_CAP_CAMERA, GUEST_CAP_RECORD, GUEST_CAP_SENSOR};
    const bool asked[] = {camera, microphone, motion};
    bool allowed = camera || microphone || motion;
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
        if (!asked[i] || guest_policy_allowed_now(wanted[i], ""))
            continue;
        allowed = false;
        @autoreleasepool {
            NSString *page = [@"web page " stringByAppendingString:display(origin != NULL ? origin : "", 120)];
            record_activity(guest_capability_get(wanted[i]), "", page.UTF8String,
                    @"denied: a web page asked; allowed only while this is allowed without a prompt",
                    @"web page", false, false);
        }
    }
    return allowed;
}

#define COMMAND_DETAIL_LIMIT 400

int guest_policy_command_gate(const char *command, int argc, char **argv, int fd) {
    char buffer[64];
    const char *subcommand = guest_command_subcommand(command, buffer, sizeof(buffer));
    const struct guest_command_rule *rule = guest_command_rule_find(subcommand);
    const char *name = argc > 0 && argv[0] != NULL ? argv[0] : (command != NULL ? command : "termios");
    const char *slash = strrchr(name, '/');
    name = slash != NULL ? slash + 1 : name;
    thread_requests = 0;
    struct guest_command_plan *plan = malloc(sizeof(*plan));
    if (plan == NULL)
        return GUEST_EXIT_DENIED;
    guest_command_plan(rule, argc, argv, plan);
    int status = 0;
    if (!plan->mapped) {
        const char *action = rule != NULL && argc >= 2 ? argv[1] : "";
        snprintf(last_denial, sizeof(last_denial), "%.60s%s%.60s: no permission rule for this %s", subcommand,
                action[0] != '\0' ? " " : "", action, rule == NULL ? "command" : "use");
        @autoreleasepool {
            guest_activity_record(@"Unknown command", display(last_denial, DISPLAY_TARGET_CHARS),
                    @"denied: no permission rule", claimed_process(), NO);
        }
        if (fd >= 0)
            dprintf(fd, "%s: denied by policy (%s)\n", name, last_denial);
        status = GUEST_EXIT_DENIED;
    } else if (plan->capability < GUEST_CAP_COUNT) {
        char detail[COMMAND_DETAIL_LIMIT + 1] = "";
        size_t used = 0;
        for (int i = 0; i < argc && argv[i] != NULL && used < COMMAND_DETAIL_LIMIT; i++)
            used += (size_t) snprintf(detail + used, sizeof(detail) - used, "%s%s", i > 0 ? " " : "",
                    i == 0 ? name : argv[i]);
        status = guest_policy_check(fd, name, plan->capability, "", detail);
    }
    free(plan);
    thread_requests = 0;
    return status;
}

int guest_policy_command_done(const char *command, int status) {
    char buffer[64];
    const struct guest_command_rule *rule = guest_command_rule_find(guest_command_subcommand(command, buffer,
            sizeof(buffer)));
    if (rule != NULL && rule->check == GUEST_CHECK_HANDLER && rule->every_run && status == 0 &&
            thread_requests == 0) {
        NSLog(@"guest policy: %s finished without a policy check", command);
        @autoreleasepool {
            guest_activity_record(@"Unchecked command", display(command, DISPLAY_TARGET_CHARS),
                    @"finished without a policy check", claimed_process(), YES);
        }
    }
    return status;
}

void guest_policy_used(enum guest_capability capability) {
    pthread_mutex_lock(&policy_lock);
    guest_session_grant_used(&session, capability, "", now());
    pthread_mutex_unlock(&policy_lock);
}

unsigned long guest_policy_departures(void) {
    return departures;
}

unsigned long guest_policy_departures_at_request(void) {
    return request_departures;
}

int guest_policy_device_open(enum guest_capability capability) {
    // An open file goes on being read, which the question's buttons do not say.
    const char *detail = capability == GUEST_CAP_LOCATION ?
            "Opens /dev/location. Allow Once lasts until the program closes it or you leave Termios." : NULL;
    return guest_policy_request(capability, "", detail) == 0 ? 0 : _EACCES;
}

int guest_policy_dialog_begin(int fd, const char *name) {
    int status = guest_policy_check(fd, name, GUEST_CAP_DIALOG, "", NULL);
    if (status != 0)
        return status;
    pthread_mutex_lock(&policy_lock);
    guest_session_dialog_begin(&session);
    pthread_mutex_unlock(&policy_lock);
    return 0;
}

void guest_policy_dialog_end(bool cancelled) {
    pthread_mutex_lock(&policy_lock);
    guest_session_dialog_end(&session, cancelled, now());
    pthread_mutex_unlock(&policy_lock);
}

// The host as NSURL reports it: without brackets for IPv6.
static NSString *bare_host(const struct guest_url *url) {
    NSString *host = @(url->host);
    if ([host hasPrefix:@"["] && [host hasSuffix:@"]"])
        host = [host substringWithRange:NSMakeRange(1, host.length - 2)];
    return host;
}

// Parses text and checks that NSURL reads the canonical form with the same
// scheme and host. Prints the reason and returns nil when it does not.
static NSURL *parse_url(int fd, const char *name, const char *text, struct guest_url *url) {
    const char *error = NULL;
    if (!guest_url_parse(text, url, &error)) {
        dprintf(fd, "%s: %s: %s\n", name, error, display(text, DISPLAY_TARGET_CHARS).UTF8String);
        return nil;
    }
    NSURL *result = [NSURL URLWithString:@(url->canonical)];
    bool same = result != nil && [result.scheme.lowercaseString isEqualToString:@(url->scheme)];
    if (same && guest_scheme_is_web(url->scheme))
        same = [result.host.lowercaseString isEqualToString:bare_host(url)];
    if (!same) {
        dprintf(fd, "%s: the URL cannot be read unambiguously: %s\n", name, display(text, DISPLAY_TARGET_CHARS).UTF8String);
        return nil;
    }
    return result;
}

int guest_policy_check_open_url(int fd, const char *name, const char *text, bool allow_other_schemes, NSURL **url) {
    struct guest_url *parsed = malloc(sizeof(*parsed));
    if (parsed == NULL)
        return 1;
    int status;
    // Kept outside the pool below, so the URL outlives it.
    NSURL *chosen = nil;
    @autoreleasepool {
        NSURL *result = parse_url(fd, name, text, parsed);
        bool web = result != nil && guest_scheme_is_web(parsed->scheme);
        if (result == nil) {
            status = 2;
        } else if (!web && !allow_other_schemes) {
            dprintf(fd, "%s: only http and https URLs can be opened without -a\n", name);
            status = 2;
        } else {
            url_context.idn = parsed->idn;
            url_context.insecure = strcmp(parsed->scheme, "http") == 0 && parsed->host_class != GUEST_HOST_LOOPBACK;
            status = guest_policy_check(fd, name, web ? GUEST_CAP_OPEN_WEB : GUEST_CAP_OPEN_SCHEME,
                    web ? parsed->host : parsed->scheme, parsed->canonical);
            if (status == 0)
                chosen = result;
        }
    }
    free(parsed);
    if (status == 0 && url != NULL)
        *url = chosen;
    return status;
}

// http and https URLs for a capability pair: local is used for loopback
// hosts (with no target when local_keyed is false), remote for the rest,
// keyed by host. On 0, *url is the canonical URL the prompt showed.
static int check_web_url(int fd, const char *name, const char *text, enum guest_capability local,
        bool local_keyed, enum guest_capability remote, const char *what, bool persistent, NSURL **url) {
    if (persistent) {
        int status = guest_policy_check(fd, name, GUEST_CAP_WEB_PERSISTENT, "", NULL);
        if (status != 0)
            return status;
    }
    struct guest_url *parsed = malloc(sizeof(*parsed));
    if (parsed == NULL)
        return 1;
    int status;
    // Kept outside the pool below, so the URL outlives it.
    NSURL *chosen = nil;
    @autoreleasepool {
        NSURL *result = parse_url(fd, name, text, parsed);
        if (result == nil) {
            status = 2;
        } else if (!guest_scheme_is_web(parsed->scheme)) {
            dprintf(fd, "%s: only http and https URLs can be %s\n", name, what);
            status = 2;
        } else {
            bool is_local = parsed->host_class == GUEST_HOST_LOOPBACK;
            url_context.idn = parsed->idn;
            url_context.insecure = strcmp(parsed->scheme, "http") == 0 && !is_local;
            url_context.saved_signins = persistent;
            status = guest_policy_check(fd, name, is_local ? local : remote,
                    is_local && !local_keyed ? "" : parsed->host, parsed->canonical);
            if (status == 0)
                chosen = result;
        }
    }
    free(parsed);
    if (status == 0 && url != NULL)
        *url = chosen;
    return status;
}

int guest_policy_check_preview_url(int fd, const char *name, const char *text, bool persistent, NSURL **url) {
    return check_web_url(fd, name, text, GUEST_CAP_PREVIEW_LOOPBACK, false, GUEST_CAP_PREVIEW_REMOTE, "previewed",
            persistent, url);
}

int guest_policy_check_web_url(int fd, const char *name, const char *text, bool persistent, NSURL **url) {
    return check_web_url(fd, name, text, GUEST_CAP_WEB_LOCAL, false, GUEST_CAP_WEB_REMOTE, "loaded", persistent,
            url);
}

int guest_policy_check_download_url(int fd, const char *name, const char *text, NSURL **url) {
    return check_web_url(fd, name, text, GUEST_CAP_DOWNLOAD, true, GUEST_CAP_DOWNLOAD, "downloaded", false, url);
}

bool guest_policy_download_redirect_allowed(const char *from, const char *to) {
    struct guest_url *source = malloc(sizeof(*source)), *target = malloc(sizeof(*target));
    bool allowed = false;
    if (source != NULL && target != NULL && from != NULL && to != NULL && guest_url_parse(to, target, NULL) &&
            guest_scheme_is_web(target->scheme)) {
        // The host the request was approved for, or one allowed now.
        allowed = (guest_url_parse(from, source, NULL) && strcmp(source->host, target->host) == 0) ||
                guest_policy_allowed_now(GUEST_CAP_DOWNLOAD, target->host);
    }
    free(source);
    free(target);
    return allowed;
}

static bool navigation_allowed(const char *text, bool preview, bool saved_signins) {
    enum guest_capability capability = GUEST_CAP_COUNT;
    char key[GUEST_POLICY_KEY_MAX];
    switch (guest_navigation_needs(text, preview, &capability, key, sizeof(key))) {
        case GUEST_NAVIGATION_FREE:
            return true;
        case GUEST_NAVIGATION_CHECK:
            // A host that is always allowed can be navigated to with the
            // saved sign-ins as well; acting on it then asks.
            return allowed_now(capability, key, saved_signins) || guest_policy_allowed_always(capability, key);
        case GUEST_NAVIGATION_REFUSE:
            break;
    }
    return false; // only http, https and about: in the main frame
}

bool guest_policy_web_navigation_allowed(const char *text, bool persistent) {
    return navigation_allowed(text, false, persistent);
}

bool guest_policy_preview_navigation_allowed(const char *text, bool persistent) {
    return navigation_allowed(text, true, persistent);
}

int guest_policy_check_shortcut(int fd, const char *name, NSString *shortcut, NSString *input) {
    @autoreleasepool {
        NSString *detail;
        if (input.length == 0) {
            detail = @"No input";
        } else {
            NSString *preview = input;
            if (input.length > SHORTCUT_PREVIEW_CHARS) {
                NSRange range = [input rangeOfComposedCharacterSequenceAtIndex:SHORTCUT_PREVIEW_CHARS];
                preview = [[input substringToIndex:range.location] stringByAppendingString:@"…"];
            }
            detail = [NSString stringWithFormat:@"Input, %lu characters: %@", (unsigned long) input.length, preview];
        }
        return guest_policy_check(fd, name, GUEST_CAP_SHORTCUT, shortcut.UTF8String ?: "", detail.UTF8String);
    }
}

int guest_policy_check_file(int fd, const char *name, enum guest_capability capability, NSString *file,
        unsigned long long size) {
    @autoreleasepool {
        NSString *detail = [NSString stringWithFormat:@"%@, %@", file ?: @"",
                [NSByteCountFormatter stringFromByteCount:(long long) size countStyle:NSByteCountFormatterCountStyleFile]];
        return guest_policy_check(fd, name, capability, "", detail.UTF8String);
    }
}

// --- Settings ---

void guest_policy_set_prompt_handler(guest_prompt_handler handler, bool (*cancelled)(void)) {
    prompt_handler = handler;
    prompt_cancelled = cancelled;
}

void guest_policy_copy(struct guest_policy *out) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    *out = policy;
    pthread_mutex_unlock(&policy_lock);
}

enum guest_level guest_policy_level_now(enum guest_capability capability) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    enum guest_level level = guest_policy_effective_level(&policy, capability);
    pthread_mutex_unlock(&policy_lock);
    return level;
}

bool guest_policy_safe_mode(void) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    bool result = policy.safe_mode;
    pthread_mutex_unlock(&policy_lock);
    return result;
}

bool guest_policy_password_route_now(void) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    bool result = guest_policy_password_route(&policy);
    pthread_mutex_unlock(&policy_lock);
    return result;
}

// Under policy_lock.
static bool apply_locked(const struct guest_policy *value) {
    NSData *data = guest_policy_encode(value);
    // An answer given under the old setting ends with it, also one to a
    // question that is still open.
    if (guest_session_policy_changed(&session, &policy, value))
        grant_epoch++;
    policy = *value;
    loaded = true;
    apply_switches_locked();
    OSStatus status = data != nil ? store_write(data) : errSecParam;
    storage_status = status;
    storage = status == errSecSuccess ? GUEST_POLICY_STORED : GUEST_POLICY_UNSAVED;
    if (status == errSecSuccess)
        store_mark_saved();
    describe_storage_locked();
    return status == errSecSuccess;
}

bool guest_policy_apply(const struct guest_policy *value) {
    pthread_mutex_lock(&policy_lock);
    bool saved = apply_locked(value);
    pthread_mutex_unlock(&policy_lock);
    post_changed();
    return saved;
}

// "Always Allow" on a prompt, after the authentication the prompt asked for:
// the change Settings offers (guest_policy_set_always), made to the policy in
// force now. False when it could not be made (safe mode came on, the list is
// full, or it needs authentication now and the prompt did not ask for it);
// the request is then allowed once.
static enum always_result apply_always(enum guest_capability capability, const char *key, bool authenticated) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    struct guest_policy changed = policy;
    bool made = guest_policy_set_always(&changed, capability, key) &&
            (authenticated || !guest_policy_change_needs_auth(&policy, &changed));
    bool saved = made && apply_locked(&changed);
    if (made && !saved)
        NSLog(@"guest policy: Always Allow applies until Termios quits: %s", storage_text);
    pthread_mutex_unlock(&policy_lock);
    if (made)
        post_changed();
    return !made ? ALWAYS_NOT_MADE : saved ? ALWAYS_SAVED : ALWAYS_NOT_SAVED;
}

enum guest_policy_storage guest_policy_storage_state(void) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    enum guest_policy_storage result = storage;
    pthread_mutex_unlock(&policy_lock);
    return result;
}

const char *guest_policy_storage_description(void) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    pthread_mutex_unlock(&policy_lock);
    return storage_text;
}

void guest_policy_clear_session(void) {
    pthread_mutex_lock(&policy_lock);
    grant_epoch++;
    departures++;
    guest_session_reset(&session);
    pthread_mutex_unlock(&policy_lock);
    post_changed();
}

void guest_policy_end_session_grants(void) {
    pthread_mutex_lock(&policy_lock);
    grant_epoch++;
    departures++;
    guest_session_end_grants(&session);
    pthread_mutex_unlock(&policy_lock);
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:GuestPolicyChangedNotification object:nil];
    });
}

bool guest_policy_self_test_grant(enum guest_capability capability, const char *target) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    char key[GUEST_POLICY_KEY_MAX];
    if (info == NULL || !guest_policy_canonical_key(capability, target != NULL ? target : "", key, sizeof(key)))
        return false;
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    guest_session_add_grant(&session, capability, key, now(), true);
    pthread_mutex_unlock(&policy_lock);
    NSLog(@"guest policy: self-test mode granted %s%s%s until Termios quits", info->id, key[0] != '\0' ? " " : "",
            key);
    @autoreleasepool {
        record_activity(info, key, NULL, @"granted until Termios quits by self-test mode", @"Termios self-test",
                true, false);
    }
    return true;
}

bool guest_policy_test_requests_enabled(void) {
    return test_requests;
}

void guest_policy_set_test_requests_enabled(bool enabled) {
    test_requests = enabled;
}

int guest_policy_test_request(enum guest_capability capability, const char *target, const char *detail,
        bool *prompted) {
    if (prompted != NULL)
        *prompted = false;
    if (!test_requests) {
        snprintf(last_denial, sizeof(last_denial),
                "test requests are off; turn them on in Settings, Permissions");
        return GUEST_EXIT_DENIED;
    }
    return request(capability, target, detail, true, prompted);
}

NSDictionary *guest_policy_status(void) {
    struct guest_policy *value = malloc(sizeof(*value));
    if (value == NULL)
        return @{};
    guest_policy_copy(value);
    enum guest_policy_storage state = guest_policy_storage_state();
    NSMutableDictionary *capabilities = [NSMutableDictionary dictionary];
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        const struct guest_capability_info *info = guest_capability_get(i);
        NSMutableArray *levels = [NSMutableArray array];
        for (int level = 0; level < GUEST_LEVEL_COUNT; level++) {
            if (info->levels & GUEST_LEVEL_BIT(level))
                [levels addObject:@(guest_level_id(level))];
        }
        NSMutableDictionary *entry = [@{
            @"level": @(guest_level_id(guest_policy_effective_level(value, i))),
            @"setting": @(guest_level_id(value->levels[i])),
            @"levels": levels,
            @"title": @(info->title),
        } mutableCopy];
        int index = guest_policy_list_index(i);
        // The number of entries only: which Shortcut names or hosts run
        // without asking is not for programs to learn.
        if (index >= 0)
            entry[@"listed"] = @(value->lists[index].count);
        capabilities[@(info->id)] = entry;
    }
    // Coarse names for clients that know only the subcommands.
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        NSString *group = @(guest_capability_get(i)->group);
        if (capabilities[group] == nil)
            capabilities[group] = @(guest_level_id(guest_policy_group_level(value, group.UTF8String)));
    }
    NSMutableArray *denied = [NSMutableArray array];
    for (const char *const *scheme = guest_hard_denied_schemes(); *scheme != NULL; scheme++)
        [denied addObject:@(*scheme)];
    static NSString *const storage_names[] = {
        [GUEST_POLICY_STORED] = @"keychain", [GUEST_POLICY_DEFAULTS] = @"defaults",
        [GUEST_POLICY_UNREADABLE] = @"unreadable", [GUEST_POLICY_UNSAVED] = @"unsaved",
        [GUEST_POLICY_MISSING] = @"missing",
    };
    NSDictionary *result = @{
        @"schema": @(STATUS_SCHEMA),
        @"safe_mode": @(value->safe_mode),
        @"storage": storage_names[state],
        @"capabilities": capabilities,
        @"hard_denied_schemes": denied,
        @"denied_exit_status": @(GUEST_EXIT_DENIED),
    };
    free(value);
    return result;
}

// --- Host directories ---

#ifndef GUEST_POLICY_STANDALONE
// Guest programs may not mount host folders with "mount -t real": the app
// never reads back anything from a folder the guest can write, and it reads
// Documents/themes at launch, so even Documents stays out. Folders reach the
// guest only through the Files picker (the Mounts screen, termios files), where
// the user chooses them.
static int realfs_mount_policy(const char *host_path) {
    @autoreleasepool {
        // Runs with mounts_lock held: see the lock order in fs/real.h. So no
        // process name and no prompt; the activity log takes only its own
        // lock and posts to the main queue without waiting.
        guest_activity_record(@"Mount a host folder", display(host_path, DISPLAY_TARGET_CHARS),
                @"denied: use the Files picker (termios files --in-place)", @"", NO);
    }
    return _EPERM;
}

// A bind or multicast join the kernel refused while net.listen is off
// (fs/sock.c), on the guest thread that asked.
static void listen_refused(const char *what) {
    @autoreleasepool {
        guest_activity_record(@(guest_capability_get(GUEST_CAP_NET_LISTEN)->title), display(what, DISPLAY_TARGET_CHARS),
                @"refused: Allow servers on the local network is off", claimed_process(), NO);
    }
}

// Keep-alive status shows location data as allowed when a request would be
// allowed without asking; opening /dev/location asks the broker itself.
static bool location_permission(void) {
    return guest_policy_allowed_now(GUEST_CAP_LOCATION, "");
}
#endif

void guest_policy_init(void) {
    pthread_mutex_lock(&policy_lock);
    ensure_loaded_locked();
    pthread_mutex_unlock(&policy_lock);
#ifndef GUEST_POLICY_STANDALONE
    realfs_guest_mount_policy = realfs_mount_policy;
    sock_listen_refused_hook = listen_refused;
    location_data_permission = location_permission;
    // A keep-alive restored from the previous run does not survive safe mode.
    if (guest_policy_safe_mode())
        keepalive_set_disabled(true);
    guest_consent_install();
    guest_permissions_command_init();
    guest_sudo_init();
    // Before the first unlock the Keychain item cannot be read, so the policy
    // is in safe mode; it is read again as soon as the phone is unlocked.
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationProtectedDataDidBecomeAvailable object:nil
                                                     queue:nil usingBlock:^(NSNotification *note) {
        ensure_unlock_marker();
        guest_policy_reload_if_unreadable();
    }];
    // "Allow for This Session" lasts while Termios stays in the foreground
    // (and is used at least every GUEST_SESSION_IDLE_SECONDS).
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil
                                                     queue:nil usingBlock:^(NSNotification *note) {
        guest_policy_end_session_grants();
    }];
#endif
}

#endif
