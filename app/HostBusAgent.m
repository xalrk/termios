// SSH agent backed by Secure Enclave keys: the "ssh-agent" host-bus service
// and the `termios ssh-key` command (docs/HOST_BUS.md).
//
// Keys are P-256 keys created in the Secure Enclave; the private key never
// leaves it. Every signature needs, in this order: a consent tap in the
// broker's prompt (capability ssh.sign: off by default, ask or off), then the
// system's Face ID, Touch ID or passcode prompt from the key's access
// control, with a fresh authentication context each time. There are no
// approval windows.
//
// Only two things are ever signed (HostBusAgentProto.h): a login on a
// connection whose session-bind (one per connection) names the same session,
// and an SSHSIG document in a namespace the key's policy names (git commits
// and tags are "git"). A signature is checked against the very bind, server
// state and name its prompt showed (agent_sessions_check). The server a
// prompt names comes from the app's pins (HostBusCore.h), never from the
// guest: a host key pinned for a name, a key not approved before, or a
// claimed name pinned to another key, which is refused.
//
// Simulator builds have no Secure Enclave: they create software keys in the
// Keychain instead, marked "simulator-software" everywhere they are shown.
// Device builds use Secure Enclave keys only.
#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#import "AppGroup.h"
#import "GuestActivity.h"
#import "GuestPolicy.h"
#import "GuestCommandsSupport.h"
#import "HostBus.h"
#include "HostBusCore.h"
#include "HostBusAgentProto.h"
#include "HostBusVerify.h"

#if TARGET_OS_SIMULATOR
#define SOFTWARE_KEYS 1
#else
#define SOFTWARE_KEYS 0
#endif

static NSString *const tag_prefix = @"dev.termios.ssh-key.";
static NSString *const settings_service = @"termios-ssh-keys";
static NSString *const pins_service = @"termios-ssh-host-pins";
// Pins the user approved: names, and host keys per name.
#define MAX_PIN_NAMES 256
#define MAX_PIN_KEYS 4

@interface HBKey : NSObject
@property (copy) NSString *name;
@property (copy) NSData *blob;
@property (copy) NSString *fingerprint;
@property BOOL software;
@property (copy) NSString *namespaces; // SSHSIG namespaces it may sign in; "" for none
@property BOOL biometryOnly;
@end
@implementation HBKey
@end

static dispatch_queue_t agent_queue;
static NSLock *state_lock;
static NSArray<HBKey *> *key_cache;
static struct agent_sessions *sessions; // binds and what prompts showed (HostBusAgentProto.h)
static NSMutableDictionary<NSValue *, LAContext *> *in_flight;     // chan -> context
// Approved pins: name -> [{"key": fingerprint, "approved": "YYYY-MM-DD"}], nil
// until they could be read.
static NSMutableDictionary<NSString *, NSArray<NSDictionary *> *> *pins;
// The last mismatch notice shown for a name, so a program cannot keep the
// alarm flashing.
static NSMutableDictionary<NSString *, NSNumber *> *notices;

// --- The app's own Keychain access group ---
//
// Keys and pins are kept under the app's own application identifier. When
// Termios runs inside another app (a container app such as LiveContainer),
// the Keychain is that app's and is shared with every app it hosts: no key
// is created or used then.

static NSString *own_group;

static NSString *find_access_group(void) {
#if SOFTWARE_KEYS
    return nil; // the simulator: no entitlements to check
#else
    NSString *identifier = CurrentAppIdentifier();
    NSString *bundle = NSBundle.mainBundle.bundleIdentifier;
    if (identifier == nil || bundle == nil || ![identifier hasSuffix:[@"." stringByAppendingString:bundle]])
        return nil;
    // The group must also be usable: a probe item written there.
    NSDictionary *probe = @{(__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
            (__bridge id) kSecAttrService: @"termios-ssh-group-probe", (__bridge id) kSecAttrAccount: @"probe",
            (__bridge id) kSecAttrAccessGroup: identifier};
    SecItemDelete((__bridge CFDictionaryRef) probe);
    NSMutableDictionary *item = [probe mutableCopy];
    item[(__bridge id) kSecValueData] = [NSData data];
    item[(__bridge id) kSecAttrAccessible] = (__bridge id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    if (SecItemAdd((__bridge CFDictionaryRef) item, NULL) != errSecSuccess)
        return nil;
    SecItemDelete((__bridge CFDictionaryRef) probe);
    return identifier;
#endif
}

static bool group_looked_for; // with own_group, under @synchronized(HBKey.class)

static NSString *access_group(void) {
    @synchronized (HBKey.class) {
        if (!group_looked_for) {
            own_group = find_access_group();
            group_looked_for = true;
        }
        return own_group;
    }
}

static bool keychain_usable(void) {
    return SOFTWARE_KEYS || access_group() != nil;
}

static NSMutableDictionary *scoped(NSDictionary *query) {
    NSMutableDictionary *result = [query mutableCopy];
    if (access_group() != nil)
        result[(__bridge id) kSecAttrAccessGroup] = access_group();
    return result;
}

// Stores data in the item of query, new or in place: at no moment is there
// neither the old value nor the new one.
static bool save_item(NSDictionary *query, NSData *data) {
    NSDictionary *attributes = @{(__bridge id) kSecValueData: data,
            (__bridge id) kSecAttrAccessible: (__bridge id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly};
    OSStatus status = SecItemUpdate((__bridge CFDictionaryRef) query, (__bridge CFDictionaryRef) attributes);
    if (status == errSecItemNotFound) {
        NSMutableDictionary *item = [query mutableCopy];
        [item addEntriesFromDictionary:attributes];
        status = SecItemAdd((__bridge CFDictionaryRef) item, NULL);
    }
    return status == errSecSuccess;
}

// --- Settings per key (policy), a Keychain item beside the key ---

static NSDictionary *settings_query(NSString *name) {
    return scoped(@{(__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
            (__bridge id) kSecAttrService: settings_service, (__bridge id) kSecAttrAccount: name});
}

static NSDictionary *read_settings(NSString *name) {
    NSMutableDictionary *query = [settings_query(name) mutableCopy];
    query[(__bridge id) kSecReturnData] = @YES;
    CFTypeRef result = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef) query, &result) != errSecSuccess)
        return @{};
    NSData *data = (__bridge_transfer NSData *) result;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [object isKindOfClass:NSDictionary.class] ? object : @{};
}

static bool write_settings(NSString *name, NSDictionary *settings) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:settings options:0 error:nil];
    return data != nil && save_item(settings_query(name), data);
}

static struct hb_key_policy policy_from(NSDictionary *settings) {
    struct hb_key_policy policy;
    id text = settings[@"policy"], flag = settings[@"sshsig"], list = settings[@"sshsig_namespaces"];
    hb_key_policy_stored([text isKindOfClass:NSString.class] ? [text UTF8String] : NULL,
            [flag isKindOfClass:NSNumber.class] ? ([flag boolValue] ? 1 : 0) : -1,
            [list isKindOfClass:NSString.class] ? [list UTF8String] : NULL, &policy);
    return policy;
}

// --- Keys ---

static NSData *tag_for(NSString *name) {
    return [[tag_prefix stringByAppendingString:name] dataUsingEncoding:NSUTF8StringEncoding];
}

static NSData *public_blob(SecKeyRef private_key) {
    SecKeyRef public_key = SecKeyCopyPublicKey(private_key);
    if (public_key == NULL)
        return nil;
    CFDataRef point = SecKeyCopyExternalRepresentation(public_key, NULL);
    CFRelease(public_key);
    if (point == NULL)
        return nil;
    uint8_t blob[HB_P256_BLOB_SIZE];
    size_t len = hb_p256_blob(CFDataGetBytePtr(point), (size_t) CFDataGetLength(point), blob);
    CFRelease(point);
    return len ? [NSData dataWithBytes:blob length:len] : nil;
}

// Reads every key from the Keychain and refreshes the cache. Any thread.
static NSArray<HBKey *> *load_keys(void) {
    NSMutableArray<HBKey *> *keys = [NSMutableArray array];
    CFTypeRef result = NULL;
    if (keychain_usable() && SecItemCopyMatching((__bridge CFDictionaryRef) scoped(@{
            (__bridge id) kSecClass: (__bridge id) kSecClassKey,
            (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
            (__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeECSECPrimeRandom,
            (__bridge id) kSecReturnAttributes: @YES, (__bridge id) kSecReturnRef: @YES,
            (__bridge id) kSecMatchLimit: (__bridge id) kSecMatchLimitAll}), &result) == errSecSuccess) {
        for (NSDictionary *item in (__bridge_transfer NSArray *) result) {
            NSData *tag = item[(__bridge id) kSecAttrApplicationTag];
            NSString *text = tag != nil ? [[NSString alloc] initWithData:tag encoding:NSUTF8StringEncoding] : nil;
            if (![text hasPrefix:tag_prefix])
                continue;
            NSString *name = [text substringFromIndex:tag_prefix.length];
            BOOL software = ![item[(__bridge id) kSecAttrTokenID] isEqual:(__bridge id) kSecAttrTokenIDSecureEnclave];
            // On a device only Secure Enclave keys are offered: a software key
            // with the tag could only have been put there by another app.
            if (software && !SOFTWARE_KEYS)
                continue;
            SecKeyRef ref = (__bridge SecKeyRef) item[(__bridge id) kSecValueRef];
            NSData *blob = ref != NULL ? public_blob(ref) : nil;
            if (blob == nil || !hb_key_name_valid(name.UTF8String))
                continue;
            HBKey *key = [HBKey new];
            key.name = name;
            key.blob = blob;
            char fp[HB_FINGERPRINT_SIZE];
            hb_fingerprint(blob.bytes, blob.length, fp);
            key.fingerprint = @(fp);
            key.software = software;
            NSDictionary *settings = read_settings(name);
            key.namespaces = @(policy_from(settings).namespaces);
            key.biometryOnly = [settings[@"biometry_only"] boolValue];
            [keys addObject:key];
        }
    }
    [keys sortUsingComparator:^NSComparisonResult(HBKey *a, HBKey *b) { return [a.name compare:b.name]; }];
    [state_lock lock];
    key_cache = [keys copy];
    [state_lock unlock];
    return keys;
}

static HBKey *cached_key_for_blob(const uint8_t *blob, size_t len) {
    NSData *wanted = [NSData dataWithBytes:blob length:len];
    [state_lock lock];
    HBKey *found = nil;
    for (HBKey *key in key_cache) {
        if ([key.blob isEqualToData:wanted])
            found = key;
    }
    [state_lock unlock];
    return found;
}

static HBKey *key_named(NSString *name) {
    for (HBKey *key in load_keys()) {
        if ([key.name isEqualToString:name])
            return key;
    }
    return nil;
}

static NSString *public_line(HBKey *key) {
    char b64[200];
    hb_base64(key.blob.bytes, key.blob.length, b64, sizeof(b64), true);
    return [NSString stringWithFormat:@"ecdsa-sha2-nistp256 %s %@@termios%@", b64, key.name,
            key.software ? @"-simulator" : @""];
}

static NSString *storage_text(HBKey *key) {
    return key.software ? @"simulator-software" : @"secure-enclave";
}

// --- Pins the user approved (the Keychain, out of the guest's reach) ---

static NSDictionary *pins_query(void) {
    return scoped(@{(__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
            (__bridge id) kSecAttrService: pins_service, (__bridge id) kSecAttrAccount: @"pins"});
}

// state_lock held. Loaded at registration on the agent queue, so the bus
// thread reads the Keychain only when that failed. False when the pins cannot
// be read or understood, which is not the same as having none: nothing may be
// signed or saved then, and the next call tries again.
static bool pins_load_locked(void) {
    if (pins != nil)
        return true;
    if (!keychain_usable())
        return false;
    NSMutableDictionary *query = [pins_query() mutableCopy];
    query[(__bridge id) kSecReturnData] = @YES;
    CFTypeRef result = NULL;
    OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef) query, &result);
    if (status == errSecItemNotFound) {
        pins = [NSMutableDictionary dictionary];
        return true;
    }
    if (status != errSecSuccess)
        return false;
    NSData *data = CFBridgingRelease(result);
    if (![data isKindOfClass:NSData.class])
        return false;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![object isKindOfClass:NSDictionary.class])
        return false;
    NSMutableDictionary *loaded = [NSMutableDictionary dictionary];
    for (id name in object) {
        id list = object[name];
        if (![list isKindOfClass:NSArray.class])
            return false;
        NSMutableArray *entries = [NSMutableArray array];
        for (id entry in list) {
            if (![entry isKindOfClass:NSDictionary.class])
                return false;
            id fp = entry[@"key"], approved = entry[@"approved"];
            if (![fp isKindOfClass:NSString.class] || !hb_fingerprint_valid([fp UTF8String]) ||
                    ![approved isKindOfClass:NSString.class] || [approved length] != 10)
                return false;
            [entries addObject:@{@"key": fp, @"approved": approved}];
        }
        if (entries.count > 0)
            loaded[name] = entries;
    }
    pins = loaded;
    return true;
}

// state_lock held.
static bool pins_save_locked(void) {
    if (pins == nil || !keychain_usable())
        return false;
    NSData *data = [NSJSONSerialization dataWithJSONObject:pins options:0 error:nil];
    return data != nil && save_item(pins_query(), data);
}

static const char *const pins_unreadable = "the approved server keys cannot be read from the Keychain now; try again";

// The server state of a host key and claimed name against the shipped and
// approved pins: *known is the pinned name and *source where the trust comes
// from, for HB_SERVER_KNOWN. *unreadable is set when the approved pins cannot
// be read, with HB_SERVER_MISMATCH: refuse.
static enum hb_server_state server_state(const char *fingerprint, const char *claimed, bool claimed_cut,
        NSString **known, NSString **source, bool *unreadable) {
    *known = nil;
    *source = nil;
    [state_lock lock];
    *unreadable = !pins_load_locked();
    if (*unreadable) {
        [state_lock unlock];
        return HB_SERVER_MISMATCH;
    }
    NSMutableArray<NSString *> *names = [NSMutableArray array], *keys = [NSMutableArray array],
            *dates = [NSMutableArray array];
    for (NSString *name in pins) {
        for (NSDictionary *entry in pins[name]) {
            [names addObject:name];
            [keys addObject:entry[@"key"]];
            [dates addObject:entry[@"approved"]];
        }
    }
    [state_lock unlock];
    struct hb_pin *user = calloc(names.count + 1, sizeof(*user));
    if (user == NULL)
        return HB_SERVER_MISMATCH; // fail closed
    for (NSUInteger i = 0; i < names.count; i++)
        user[i] = (struct hb_pin) {names[i].UTF8String, keys[i].UTF8String, dates[i].UTF8String};
    const struct hb_pin *pin = NULL;
    // A name cut for display is never looked up.
    enum hb_server_state state = hb_server_state(user, names.count, claimed_cut ? "" : claimed, fingerprint, &pin);
    if (pin != NULL) {
        *known = @(pin->name);
        *source = pin->approved != NULL ? [NSString stringWithFormat:@"approved by you on %s", pin->approved] :
                @"built into Termios";
    }
    free(user);
    return state;
}

static NSString *today(void) {
    NSDateFormatter *format = [NSDateFormatter new];
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    format.dateFormat = @"yyyy-MM-dd";
    return [format stringFromDate:NSDate.date];
}

// Pins the claimed name of an approved, signed login to that bind's host key.
// Called only when its prompt showed the key as not approved before
// (agent_pin_allowed).
static void pin_approved(const struct agent_bind *bind) {
    NSString *name = @(bind->claimed), *fp = @(bind->fingerprint);
    [state_lock lock];
    if (!pins_load_locked()) {
        [state_lock unlock];
        return;
    }
    NSMutableArray *entries = [pins[name] mutableCopy] ?: [NSMutableArray array];
    bool present = false;
    for (NSDictionary *entry in entries)
        present = present || [entry[@"key"] isEqualToString:fp];
    if (!present && entries.count < MAX_PIN_KEYS && (pins[name] != nil || pins.count < MAX_PIN_NAMES)) {
        [entries addObject:@{@"key": fp, @"approved": today()}];
        pins[name] = entries;
        pins_save_locked();
    }
    [state_lock unlock];
}

// Tells the user, not only the program: a server that presents another key
// under a pinned name is what an impersonation looks like. Logged every
// time; flashed at most once a minute per name, so a program cannot wear the
// alarm out.
static void mismatch_notice(const char *claimed, const char *fingerprint, const struct hostbus_caller *caller) {
    NSString *name = @(claimed);
    host_bus_record(@"SSH server key mismatch", name, [NSString stringWithFormat:
            @"refused: %@ is pinned to other host keys, this one is %s", name, fingerprint], caller, NO);
    NSDate *now = NSDate.date;
    [state_lock lock];
    NSNumber *last = notices[name];
    bool flash = last == nil || now.timeIntervalSince1970 - last.doubleValue > 60;
    if (flash)
        notices[name] = @(now.timeIntervalSince1970);
    if (notices.count > 64)
        [notices removeAllObjects];
    [state_lock unlock];
    if (flash)
        guest_activity_flash([NSString stringWithFormat:@"SSH: a server claiming to be %@ presented another host "
                "key; refused", name]);
}

static double monotonic_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

// --- What a signature request is (bus thread and agent queue) ---

struct sign_plan {
    HBKey *key;
    bool has_bind;
    struct agent_bind bind; // a copy of the connection's bind
    struct agent_sign_data data;
    enum agent_sign_verdict verdict;
    enum hb_server_state server;
    NSString *known, *source;
    const char *why;
};

// Fills plan for a SIGN_REQUEST from the connection conn_id. False with
// plan->why when it is refused without a prompt. plan->data points into
// params.
static bool plan_sign(const uint8_t *params, size_t len, uint64_t conn_id, struct sign_plan *plan) {
    const uint8_t *blob, *data;
    size_t blob_len, data_len;
    uint32_t flags;
    plan->key = nil;
    plan->known = plan->source = nil;
    plan->has_bind = false;
    plan->verdict = AGENT_SIGN_REFUSE;
    plan->server = HB_SERVER_UNKNOWN;
    plan->why = NULL;
    if (params == NULL || agent_parse_sign(params, len, &blob, &blob_len, &data, &data_len, &flags) < 0) {
        plan->why = "not a signature request";
        return false;
    }
    plan->key = cached_key_for_blob(blob, blob_len);
    if (plan->key == nil) {
        plan->why = "not one of the keys Termios holds";
        return false;
    }
    [state_lock lock];
    const struct agent_bind *bind = agent_sessions_find(sessions, conn_id, monotonic_seconds());
    if (bind != NULL) {
        plan->bind = *bind;
        plan->has_bind = true;
    }
    [state_lock unlock];
    agent_classify_sign_data(data, data_len, &plan->data);
    struct agent_bound_session bound = {0};
    if (plan->has_bind)
        bound = (struct agent_bound_session) {plan->bind.session_id, plan->bind.session_id_len, plan->bind.host_key,
                plan->bind.host_key_len};
    plan->verdict = agent_check_sign(&plan->data, plan->key.blob.bytes, plan->key.blob.length,
            plan->has_bind ? &bound : NULL, plan->key.namespaces.UTF8String, &plan->why);
    if (plan->verdict == AGENT_SIGN_REFUSE)
        return false;
    if (plan->verdict == AGENT_SIGN_LOGIN) {
        NSString *known = nil, *source = nil;
        bool unreadable;
        plan->server = server_state(plan->bind.fingerprint, plan->bind.claimed, plan->bind.claimed_cut, &known,
                &source, &unreadable);
        plan->known = known;
        plan->source = source;
        if (plan->server == HB_SERVER_MISMATCH) {
            plan->why = unreadable ? pins_unreadable : "the server's name is pinned to another host key";
            return false;
        }
    }
    return true;
}

// Printable ASCII of at most max characters, for prompt rows.
static NSString *printable(const uint8_t *bytes, size_t len, size_t max) {
    NSMutableString *text = [NSMutableString string];
    for (size_t i = 0; i < len && i < max; i++)
        [text appendFormat:@"%c", bytes[i] >= 0x21 && bytes[i] <= 0x7e ? bytes[i] : '?'];
    if (len > max)
        [text appendString:@"..."];
    return text;
}

#define ROW @GUEST_POLICY_ROW

// The prompt's rows: exactly what an approval allows.
// The row that says a request was forwarded, or "".
static NSString *forwarded_row(const struct sign_plan *plan) {
    if (!plan->has_bind || !plan->bind.forwarding)
        return @"";
    NSString *known = plan->known;
    if (plan->verdict == AGENT_SIGN_DOCUMENT) {
        // Only the key decides here: the plan of a document has no server,
        // and the name the program claims does not count.
        NSString *source;
        bool unreadable;
        server_state(plan->bind.fingerprint, "", false, &known, &source, &unreadable);
    }
    char text[2 * AGENT_NAME_MAX + 128];
    agent_forwarded_text(&plan->bind, known.UTF8String, text, sizeof(text));
    return [ROW stringByAppendingString:@(text) ?: @"Forwarded: the request comes from another computer"];
}

static NSString *describe_plan(const struct sign_plan *plan) {
    NSMutableString *text = [NSMutableString stringWithFormat:@"Key: %@ (%@)%@", plan->key.name,
            plan->key.fingerprint, plan->key.software ? @", simulator software key" : @""];
    if (plan->verdict == AGENT_SIGN_DOCUMENT) {
        NSString *ns = printable(plan->data.namespace_, plan->data.namespace_len, 32);
        [text appendFormat:ROW @"Allows: one signature over a document, not a login, in namespace \"%@\"%@", ns,
                [ns isEqualToString:@"git"] ? @" (a git commit or tag)" : @""];
        [text appendString:forwarded_row(plan)];
        return text;
    }
    NSString *user = printable(plan->data.user, plan->data.user_len, 32);
    const struct agent_bind *bind = &plan->bind;
    if (plan->server == HB_SERVER_KNOWN) {
        [text appendFormat:ROW @"Allows: this program may log in as %@ to %@ (known key), once", user, plan->known];
        [text appendFormat:ROW @"Server: %@ (known key, %@)", plan->known, plan->source];
    } else {
        [text appendFormat:ROW @"Allows: this program may log in as %@ to the server holding host key %s, once",
                user, bind->fingerprint];
        [text appendFormat:ROW @"Server key %s has not been approved before", bind->fingerprint];
        if (bind->claimed[0] != '\0')
            [text appendFormat:ROW @"Name claimed by the program: %s", bind->claimed];
        if (bind->claimed[0] != '\0' && !bind->claimed_cut)
            [text appendFormat:ROW @"Trust: approving also trusts this host key as %s from now on: later logins to "
                    "%s show it as a known key, and another key for %s is refused (termios ssh-key forget-host %s "
                    "undoes it)", bind->claimed, bind->claimed, bind->claimed, bind->claimed];
        else
            [text appendString:ROW @"Trust: approving does not remember this host key (the program named no server)"];
    }
    [text appendString:forwarded_row(plan)];
    return text;
}

static NSString *reason_for(const struct sign_plan *plan) {
    if (plan->verdict == AGENT_SIGN_DOCUMENT)
        return [NSString stringWithFormat:@"sign a document with SSH key %@", plan->key.name];
    if (plan->server == HB_SERVER_KNOWN)
        return [NSString stringWithFormat:@"sign in to %@ with SSH key %@", plan->known, plan->key.name];
    return [NSString stringWithFormat:@"sign in to an unverified server with SSH key %@", plan->key.name];
}

// --- The prompt's description (bus thread) ---

static NSString *describe_sign(const struct hostbus_policy_request *req, bool *refused, dispatch_block_t *admitted,
        dispatch_block_t *declined) {
    struct sign_plan plan;
    if (!plan_sign(req->params, req->params_len, req->caller->conn_id, &plan)) {
        *refused = true;
        if (plan.has_bind && plan.verdict == AGENT_SIGN_LOGIN)
            mismatch_notice(plan.bind.claimed, plan.bind.fingerprint, req->caller);
        host_bus_record(@"SSH signature", plan.key.name ?: @"", [@"refused: " stringByAppendingString:@(plan.why)],
                req->caller, NO);
        return nil;
    }
    // What this prompt shows is what the signature will be checked against.
    // Recorded only once the request is admitted to wait for its decision,
    // so a refused burst cannot push the record of another prompt out
    // (review NR1), and dropped again when the decision is not to allow.
    uint64_t token = req->token, conn = req->caller->conn_id, serial = plan.has_bind ? plan.bind.serial : 0;
    int verdict = plan.verdict, server = plan.server;
    NSString *known = plan.known;
    *admitted = ^{
        struct agent_bind shown_bind = {.serial = serial};
        [state_lock lock];
        agent_sessions_show(sessions, token, conn, serial != 0 ? &shown_bind : NULL, verdict, server,
                known.UTF8String, monotonic_seconds());
        [state_lock unlock];
    };
    *declined = ^{
        [state_lock lock];
        agent_sessions_drop(sessions, token);
        [state_lock unlock];
    };
    return describe_plan(&plan);
}

// --- Agent provider ---

// Whether the program still waited for it.
static bool reply_message(struct hostbus_chan *chan, const uint8_t *msg, size_t len) {
    return hostbus_reply(chan, 0, msg, len) == 0;
}

static void do_identities(struct hostbus_chan *chan) {
    NSArray<HBKey *> *keys = load_keys();
    struct agent_key list[16];
    const struct agent_key *pointers[16];
    size_t n = 0;
    for (HBKey *key in keys) {
        if (n == 16 || key.blob.length > sizeof(list[n].blob))
            break;
        memcpy(list[n].blob, key.blob.bytes, key.blob.length);
        list[n].blob_len = key.blob.length;
        snprintf(list[n].comment, sizeof(list[n].comment), "%s@termios%s", key.name.UTF8String,
                key.software ? "-simulator" : "");
        pointers[n] = &list[n];
        n++;
    }
    uint8_t out[4096];
    size_t len = agent_identities_answer(pointers, n, out, sizeof(out));
    if (len == 0)
        len = agent_failure(out);
    reply_message(chan, out, len);
}

static void do_session_bind(struct hostbus_chan *chan, NSData *params) {
    const char *hint;
    size_t hint_len, msg_len;
    const uint8_t *msg;
    struct agent_session_bind sb;
    uint8_t out[1];
    const struct hostbus_caller *caller = hostbus_chan_caller(chan);
    if (agent_parse_session_bind_call(params.bytes, params.length, &hint, &hint_len, &msg, &msg_len) < 0 ||
            agent_parse_session_bind(msg, msg_len, &sb) < 0) {
        reply_message(chan, out, agent_failure(out));
        return;
    }
    char fp[HB_FINGERPRINT_SIZE];
    hb_fingerprint(sb.host_key, sb.host_key_len, fp);
    // Every key type is checked; a bind that does not verify is refused.
    if (!hb_verify_host_signature(sb.host_key, sb.host_key_len, sb.session_id, sb.session_id_len, sb.signature,
            sb.signature_len)) {
        host_bus_record(@"SSH session-bind", @(fp), @"refused: the host signature does not verify", caller, NO);
        hostbus_fail(chan, 0, EACCES, "denied", "the server's signature over the session does not verify");
        return;
    }
    char clean[HB_HOST_NAME_MAX + 8];
    int cleaned = hb_host_name_clean(hint, hint_len, clean, sizeof(clean));
    NSString *known = nil, *source = nil;
    bool unreadable;
    if (server_state(fp, clean, cleaned == 1, &known, &source, &unreadable) == HB_SERVER_MISMATCH) {
        if (unreadable) {
            host_bus_record(@"SSH session-bind", @(fp), @"refused: the approved server keys cannot be read", caller, NO);
            hostbus_fail(chan, 0, EACCES, "denied", pins_unreadable);
            return;
        }
        mismatch_notice(clean, fp, caller);
        char message[200];
        snprintf(message, sizeof(message), "%s is pinned to other host keys; this server's key is %s. If the "
                "server's key really changed: termios ssh-key forget-host %s", clean, fp, clean);
        hostbus_fail(chan, 0, EACCES, "denied", message);
        return;
    }
    // In memory only, one per connection: nothing about a bind is written
    // anywhere until the user approves a signature for it.
    [state_lock lock];
    enum agent_bind_result added = agent_sessions_bind(sessions, caller->conn_id, &sb, fp, clean, cleaned == 1,
            monotonic_seconds());
    if (added == AGENT_BIND_SECOND)
        agent_sessions_forget(sessions, caller->conn_id);
    [state_lock unlock];
    if (added == AGENT_BIND_SECOND) {
        // ssh sends one session-bind per agent connection. A second is a
        // protocol error: the connection ends, and with it every request and
        // prompt that named its first bind.
        host_bus_record(@"SSH session-bind", @(fp), @"refused: a second session-bind on one connection; the "
                "connection was ended", caller, NO);
        hostbus_break_connection(chan);
        return;
    }
    if (added != AGENT_BIND_ADDED) {
        reply_message(chan, out, agent_failure(out));
        return;
    }
    reply_message(chan, out, agent_success(out));
}

static void do_sign(struct hostbus_chan *chan, NSData *params) {
    uint8_t failure[1];
    agent_failure(failure);
    const struct hostbus_caller *caller = hostbus_chan_caller(chan);
    load_keys();
    // The same checks as for the prompt, again (pins or the key's policy may
    // have changed while the prompt was open), and then the very bind, state
    // and name the prompt showed.
    struct sign_plan plan;
    if (!plan_sign(params.bytes, params.length, caller->conn_id, &plan)) {
        host_bus_record(@"SSH signature", plan.key.name ?: @"", [@"refused: " stringByAppendingString:@(plan.why)],
                caller, NO);
        reply_message(chan, failure, 1);
        return;
    }
    struct agent_shown shown;
    [state_lock lock];
    enum agent_sign_check check = agent_sessions_check(sessions, hostbus_chan_policy_token(chan), caller->conn_id,
            plan.verdict, plan.server, plan.known.UTF8String, monotonic_seconds(), &shown);
    [state_lock unlock];
    if (check != AGENT_CHECK_OK) {
        host_bus_record(@"SSH signature", plan.key.name, check == AGENT_CHECK_BIND_CHANGED ?
                @"refused: the session-bind is not the one the prompt showed" : check == AGENT_CHECK_TRUST_CHANGED ?
                @"refused: the server's trust changed while the prompt was open" :
                @"refused: no prompt showed this request", caller, NO);
        reply_message(chan, failure, 1);
        return;
    }
    // A fresh context for every signature, made by agent_open: the key's own
    // access control asks each time. It is gone when the program has canceled
    // since its approval, and then nothing may ask or sign any more.
    NSValue *chan_key = [NSValue valueWithPointer:chan];
    [state_lock lock];
    LAContext *context = in_flight[chan_key];
    [state_lock unlock];
    if (context == nil) {
        host_bus_record(@"SSH signature", plan.key.name, @"not signed: the program stopped waiting", caller, NO);
        reply_message(chan, failure, 1);
        return;
    }
    context.localizedReason = reason_for(&plan);

    const uint8_t *blob, *data;
    size_t blob_len, data_len;
    uint32_t flags;
    agent_parse_sign(params.bytes, params.length, &blob, &blob_len, &data, &data_len, &flags);
    CFTypeRef ref = NULL;
    CFDataRef der = NULL;
    CFErrorRef error = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef) scoped(@{(__bridge id) kSecClass: (__bridge id) kSecClassKey,
            (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
            (__bridge id) kSecAttrApplicationTag: tag_for(plan.key.name), (__bridge id) kSecReturnRef: @YES,
            (__bridge id) kSecUseAuthenticationContext: context}), &ref) == errSecSuccess && ref != NULL) {
        der = SecKeyCreateSignature((SecKeyRef) ref, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                (__bridge CFDataRef) [NSData dataWithBytes:data length:data_len], &error);
        CFRelease(ref);
    }
    // A cancel up to here wins over the user's answer: no signature leaves
    // the app and no server key is remembered. A later one finds nothing.
    [state_lock lock];
    bool wanted = in_flight[chan_key] != nil;
    [in_flight removeObjectForKey:chan_key];
    [state_lock unlock];
    [context invalidate];

    uint8_t sig[200], out[260];
    size_t sig_len = 0;
    if (wanted && der != NULL && hb_ecdsa_der_to_ssh(CFDataGetBytePtr(der), (size_t) CFDataGetLength(der),
            "ecdsa-sha2-nistp256", sig, sizeof(sig), &sig_len) == 0 &&
            (wanted = reply_message(chan, out, agent_sign_response(sig, sig_len, out, sizeof(out))))) {
        if (plan.has_bind && agent_pin_allowed(&shown, &plan.bind))
            pin_approved(&plan.bind);
        host_bus_record(@"SSH signature", plan.key.name, plan.verdict == AGENT_SIGN_DOCUMENT ? @"signed a document" :
                [NSString stringWithFormat:@"signed a login to %@", plan.known ?: @(plan.bind.fingerprint)],
                caller, YES);
    } else {
        NSString *why = !wanted ? @"the program stopped waiting" : error != NULL ?
                ((__bridge NSError *) error).localizedDescription : @"key unavailable";
        host_bus_record(@"SSH signature", plan.key.name, [@"not signed: " stringByAppendingString:why], caller, NO);
        reply_message(chan, failure, 1);
    }
    if (der != NULL)
        CFRelease(der);
    if (error != NULL)
        CFRelease(error);
}

static int agent_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    NSData *copy = [NSData dataWithBytes:params length:len];
    NSString *name = @(method);
    hostbus_chan_retain(chan);
    NSValue *chan_key = [NSValue valueWithPointer:chan];
    if ([name isEqualToString:@"sign"]) {
        // Here, before a cancel of this call can arrive on this thread.
        [state_lock lock];
        in_flight[chan_key] = [LAContext new];
        [state_lock unlock];
    }
    dispatch_async(agent_queue, ^{
        @autoreleasepool {
            const uint8_t *msg = copy.bytes;
            uint8_t out[1];
            if ([name isEqualToString:@"session-bind"])
                do_session_bind(chan, copy);
            else if (copy.length < 1 || strcmp(agent_method_for(msg[0]), name.UTF8String) != 0 ||
                    [name isEqualToString:@"message"])
                // A message under the wrong method is refused, so a policy
                // decision on the method always covers what is signed.
                reply_message(chan, out, agent_failure(out));
            else if ([name isEqualToString:@"request-identities"])
                do_identities(chan);
            else
                do_sign(chan, copy);
            [state_lock lock];
            [in_flight removeObjectForKey:chan_key];
            [state_lock unlock];
        }
        hostbus_chan_release(chan);
    });
    return 0;
}

static void cancel_signature(struct hostbus_chan *chan) {
    [state_lock lock];
    LAContext *context = in_flight[[NSValue valueWithPointer:chan]];
    [in_flight removeObjectForKey:[NSValue valueWithPointer:chan]];
    [state_lock unlock];
    // Dismisses the system prompt; SecKeyCreateSignature then fails.
    [context invalidate];
}

static void agent_cancel(void *ctx, struct hostbus_chan *chan, uint32_t id) {
    (void) ctx;
    (void) id;
    cancel_signature(chan);
}

static void agent_close(void *ctx, struct hostbus_chan *chan, int reason) {
    (void) ctx;
    if (reason != HOSTBUS_CLOSE_DONE)
        cancel_signature(chan);
}

static const struct hostbus_method agent_methods[] = {
    {"request-identities", HOSTBUS_CALL},
    {"sign", HOSTBUS_CALL},
    {"session-bind", HOSTBUS_CALL},
    {"message", HOSTBUS_CALL},
};

static const struct hostbus_service_ops agent_ops = {
    .open = agent_open,
    .cancel = agent_cancel,
    .close = agent_close,
};

static const struct hostbus_service agent_service = {
    .name = "ssh-agent",
    .version = 3,
    .capabilities = "[\"ssh-agent\",\"ecdsa-sha2-nistp256\",\"session-bind\",\"secure-enclave\",\"pins\"]",
    .methods = agent_methods,
    .n_methods = sizeof(agent_methods) / sizeof(agent_methods[0]),
    .ops = &agent_ops,
};

int host_bus_agent_register(void) {
    agent_queue = dispatch_queue_create("dev.termios.ssh-agent", DISPATCH_QUEUE_SERIAL);
    state_lock = [NSLock new];
    sessions = calloc(1, sizeof(*sessions));
    if (sessions == NULL)
        return -ENOMEM;
    agent_sessions_init(sessions);
    in_flight = [NSMutableDictionary dictionary];
    notices = [NSMutableDictionary dictionary];
    key_cache = @[];
    dispatch_async(agent_queue, ^{
        load_keys();
        [state_lock lock];
        pins_load_locked();
        [state_lock unlock];
        // Earlier builds recorded every bind's host key in a file; binds are
        // no longer written anywhere.
        NSURL *base = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                inDomains:NSUserDomainMask].firstObject;
        [NSFileManager.defaultManager removeItemAtURL:[base URLByAppendingPathComponent:@"HostBus" isDirectory:YES]
                error:nil];
    });
    // Before the first unlock after a restart the Keychain cannot be read, and
    // the app may have been started by then: look again once it can.
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationProtectedDataDidBecomeAvailable object:nil
            queue:nil usingBlock:^(NSNotification *note) {
        dispatch_async(agent_queue, ^{
            @synchronized (HBKey.class) {
                if (own_group == nil)
                    group_looked_for = false;
            }
            [state_lock lock];
            bool loaded = pins != nil;
            if (!loaded)
                pins_load_locked();
            [state_lock unlock];
            if (!loaded)
                load_keys();
        });
    }];
    host_bus_set_describer("ssh-agent", ^NSString *(const struct hostbus_policy_request *req, bool *refused,
            dispatch_block_t *admitted, dispatch_block_t *declined) {
        if (strcmp(req->method, "sign") != 0)
            return nil;
        return describe_sign(req, refused, admitted, declined);
    });
    return hostbus_register(&agent_service);
}

// --- termios ssh-key ---

static void ssh_key_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s create NAME [--biometry-only]\n"
            "       %s list [--json]\n"
            "       %s public NAME\n"
            "       %s policy NAME sshsig:off|sshsig:NAMESPACE[,NAMESPACE...]\n"
            "       %s delete NAME\n"
            "       %s forget-host HOST\n", name, name, name, name, name, name);
}

// Asks the broker for ssh.key. 0 when allowed.
static int consent(int fd, const char *name, NSString *detail) {
    return guest_policy_check(fd, name, GUEST_CAP_SSH_KEY, "", detail.UTF8String);
}

static int refuse_shared_keychain(int fd, const char *cmd) {
    if (keychain_usable())
        return 0;
    guest_printf(fd, "%s: Termios is not running under its own Keychain access group (for example inside a container "
            "app); SSH keys would be shared with the other apps there, so none are created or used\n", cmd);
    return 1;
}

static int create_key(int stdout_fd, int stderr_fd, const char *cmd, NSString *name, bool biometry_only) {
    int shared = refuse_shared_keychain(stderr_fd, cmd);
    if (shared)
        return shared;
    if (key_named(name) != nil) {
        guest_printf(stderr_fd, "%s: a key named %s exists\n", cmd, name.UTF8String);
        return 1;
    }
    LAContext *probe = [LAContext new];
    NSError *la_error = nil;
    LAPolicy needed = biometry_only ? LAPolicyDeviceOwnerAuthenticationWithBiometrics :
            LAPolicyDeviceOwnerAuthentication;
    if (!SOFTWARE_KEYS && ![probe canEvaluatePolicy:needed error:&la_error]) {
        guest_printf(stderr_fd, "%s: %s\n", cmd, biometry_only ?
                "Face ID or Touch ID is not set up; create the key without --biometry-only" :
                "this device has no passcode; set one in Settings, Face ID & Passcode");
        return 1;
    }
    NSString *detail = [NSString stringWithFormat:@"Create the SSH key \"%@\" in the Secure Enclave. Every signature "
            "with it will ask here, then for %@. It signs logins only; signing documents (git commits) can be "
            "turned on later.", name, biometry_only ? @"Face ID or Touch ID" : @"Face ID, Touch ID or the passcode"];
    int denied = consent(stderr_fd, cmd, detail);
    if (denied)
        return denied;

    CFErrorRef error = NULL;
    NSMutableDictionary *private_attrs = [@{(__bridge id) kSecAttrIsPermanent: @YES,
            (__bridge id) kSecAttrApplicationTag: tag_for(name), (__bridge id) kSecAttrLabel: name} mutableCopy];
    NSMutableDictionary *attrs = [@{(__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeECSECPrimeRandom,
            (__bridge id) kSecAttrKeySizeInBits: @256} mutableCopy];
    if (access_group() != nil)
        private_attrs[(__bridge id) kSecAttrAccessGroup] = access_group();
#if SOFTWARE_KEYS
    // Simulator only: a software key in the Keychain, never on a device.
    SecAccessControlRef access = SecAccessControlCreateWithFlags(kCFAllocatorDefault,
            kSecAttrAccessibleWhenUnlockedThisDeviceOnly, 0, &error);
#else
    // Private-key usage with user presence: biometry or the passcode by
    // default; --biometry-only binds the key to the enrolled faces or fingers
    // (a change of enrolment makes it unusable) with no passcode fallback.
    SecAccessControlCreateFlags access_flags = kSecAccessControlPrivateKeyUsage |
            (biometry_only ? kSecAccessControlBiometryCurrentSet : kSecAccessControlUserPresence);
    SecAccessControlRef access = SecAccessControlCreateWithFlags(kCFAllocatorDefault,
            kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, access_flags, &error);
    attrs[(__bridge id) kSecAttrTokenID] = (__bridge id) kSecAttrTokenIDSecureEnclave;
#endif
    if (access == NULL) {
        guest_printf(stderr_fd, "%s: cannot set up access control: %s\n", cmd,
                ((__bridge NSError *) error).localizedDescription.UTF8String);
        if (error != NULL)
            CFRelease(error);
        return 1;
    }
    private_attrs[(__bridge id) kSecAttrAccessControl] = (__bridge id) access;
    attrs[(__bridge id) kSecPrivateKeyAttrs] = private_attrs;
    SecKeyRef key = SecKeyCreateRandomKey((__bridge CFDictionaryRef) attrs, &error);
    CFRelease(access);
    if (key == NULL) {
        guest_printf(stderr_fd, "%s: the key was not created: %s\n", cmd,
                error != NULL ? ((__bridge NSError *) error).localizedDescription.UTF8String : "unknown error");
        if (error != NULL)
            CFRelease(error);
        return 1;
    }
    CFRelease(key);
    write_settings(name, @{@"sshsig_namespaces": @"", @"biometry_only": @(biometry_only)});
    HBKey *created = key_named(name);
    if (created == nil) {
        guest_printf(stderr_fd, "%s: the key was created but cannot be read back\n", cmd);
        return 1;
    }
    guest_printf(stdout_fd, "%s\n", public_line(created).UTF8String);
    return 0;
}

static int forget_host(int stderr_fd, const char *cmd, const char *host) {
    char clean[HB_HOST_NAME_MAX + 8];
    if (hb_host_name_clean(host, strlen(host), clean, sizeof(clean)) != 0 || clean[0] == '\0') {
        guest_printf(stderr_fd, "%s: HOST is a host name as known_hosts writes it\n", cmd);
        return GUEST_EXIT_USAGE;
    }
    size_t n;
    const struct hb_pin *builtin = hb_builtin_pins(&n);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(builtin[i].name, clean) == 0) {
            guest_printf(stderr_fd, "%s: the keys of %s ship with Termios and cannot be forgotten\n", cmd, clean);
            return 1;
        }
    }
    NSString *name = @(clean);
    [state_lock lock];
    bool readable = pins_load_locked();
    bool pinned = pins[name] != nil;
    [state_lock unlock];
    if (!readable) {
        guest_printf(stderr_fd, "%s: %s\n", cmd, pins_unreadable);
        return 1;
    }
    if (!pinned) {
        guest_printf(stderr_fd, "%s: no approved host key for %s\n", cmd, clean);
        return 1;
    }
    int denied = consent(stderr_fd, cmd, [NSString stringWithFormat:@"Forget the approved host keys of %@. The next "
            "login to a server under that name asks as for a server not approved before.", name]);
    if (denied)
        return denied;
    [state_lock lock];
    NSArray *forgotten = pins[name];
    [pins removeObjectForKey:name];
    bool saved = pins_save_locked();
    if (!saved && forgotten != nil)
        pins[name] = forgotten; // still in the Keychain, so still in force
    [state_lock unlock];
    if (!saved) {
        guest_printf(stderr_fd, "%s: the change was not saved\n", cmd);
        return 1;
    }
    return 0;
}

int guest_ssh_key_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *cmd = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        ssh_key_usage(stdout_fd, cmd);
        guest_printf(stdout_fd, "Keys live in the Secure Enclave of this device and cannot be exported, backed up or\n"
                "restored. termios ssh-agent offers them to ssh. Every signature asks for your consent, then\n"
                "Face ID, Touch ID or the passcode; a key signs logins only, and documents (git commits and\n"
                "tags) only in the namespaces its policy names (sshsig:git). Creating, deleting, changing the policy of a key and forgetting a\n"
                "host need your consent and authentication; signing needs ssh.sign turned on in the\n"
                "permission settings (termios permissions open).\n");
        return 0;
    }
    if (argc < 2) {
        ssh_key_usage(stderr_fd, cmd);
        return GUEST_EXIT_USAGE;
    }
    const char *action = argv[1];
    if (strcmp(action, "list") == 0) {
        bool as_json = argc == 3 && strcmp(argv[2], "--json") == 0;
        if (argc > 3 || (argc == 3 && !as_json)) {
            ssh_key_usage(stderr_fd, cmd);
            return GUEST_EXIT_USAGE;
        }
        NSArray<HBKey *> *keys = load_keys();
        if (as_json) {
            NSMutableArray *list = [NSMutableArray array];
            for (HBKey *key in keys) {
                [list addObject:@{@"name": key.name, @"type": @"ecdsa-sha2-nistp256", @"fingerprint": key.fingerprint,
                        @"sshsig": key.namespaces, @"storage": storage_text(key), @"biometry_only": @(key.biometryOnly),
                        @"public_key": public_line(key)}];
            }
            guest_print_json(stdout_fd, @{@"keys": list});
        } else {
            for (HBKey *key in keys) {
                char policy[HB_NAMESPACE_LIST_SIZE + 8];
                struct hb_key_policy parsed;
                snprintf(parsed.namespaces, sizeof(parsed.namespaces), "%s", key.namespaces.UTF8String);
                hb_key_policy_format(&parsed, policy, sizeof(policy));
                guest_printf(stdout_fd, "%s\t%s\t%s\t%s\n", key.name.UTF8String, key.fingerprint.UTF8String, policy,
                        storage_text(key).UTF8String);
            }
        }
        return 0;
    }
    if (strcmp(action, "forget-host") == 0) {
        if (argc != 3) {
            ssh_key_usage(stderr_fd, cmd);
            return GUEST_EXIT_USAGE;
        }
        int shared = refuse_shared_keychain(stderr_fd, cmd);
        return shared ? shared : forget_host(stderr_fd, cmd, argv[2]);
    }
    if (argc < 3 || !hb_key_name_valid(argv[2])) {
        ssh_key_usage(stderr_fd, cmd);
        if (argc >= 3)
            guest_printf(stderr_fd, "%s: NAME is 1 to 32 letters, digits, '.', '_' or '-'\n", cmd);
        return GUEST_EXIT_USAGE;
    }
    NSString *name = guest_string(argv[2]);
    if (strcmp(action, "create") == 0) {
        bool biometry_only = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--biometry-only") == 0) {
                biometry_only = true;
            } else {
                if (strcmp(argv[i], "--approve-for") == 0)
                    guest_printf(stderr_fd, "%s: approval windows no longer exist; every signature asks\n", cmd);
                ssh_key_usage(stderr_fd, cmd);
                return GUEST_EXIT_USAGE;
            }
        }
        return create_key(stdout_fd, stderr_fd, cmd, name, biometry_only);
    }
    HBKey *key = key_named(name);
    if (key == nil && (strcmp(action, "public") == 0 || strcmp(action, "delete") == 0 ||
            strcmp(action, "policy") == 0)) {
        guest_printf(stderr_fd, "%s: no key named %s\n", cmd, name.UTF8String);
        return 1;
    }
    if (strcmp(action, "public") == 0 && argc == 3) {
        guest_printf(stdout_fd, "%s\n", public_line(key).UTF8String);
        return 0;
    }
    if (strcmp(action, "policy") == 0 && argc == 4) {
        struct hb_key_policy policy;
        if (hb_key_policy_parse(argv[3], &policy) < 0) {
            guest_printf(stderr_fd, "%s: the policy is sshsig:off or sshsig:NAMESPACES, such as sshsig:git or "
                    "sshsig:git,file (approval windows no longer exist)\n", cmd);
            return GUEST_EXIT_USAGE;
        }
        bool on = policy.namespaces[0] != '\0';
        int denied = consent(stderr_fd, cmd, on ? [NSString stringWithFormat:@"Let the SSH key \"%@\" sign documents "
                "in the namespaces %s (git: commits and tags). Programs may then ask it for such signatures; each "
                "asks as for a login, and other namespaces stay refused.", name, policy.namespaces] :
                [NSString stringWithFormat:@"Turn off document signing with the SSH key \"%@\": it will sign logins "
                "only.", name]);
        if (denied)
            return denied;
        NSMutableDictionary *settings = [read_settings(name) mutableCopy];
        [settings removeObjectForKey:@"policy"];
        [settings removeObjectForKey:@"sshsig"];
        settings[@"sshsig_namespaces"] = @(policy.namespaces);
        if (!write_settings(name, settings)) {
            guest_printf(stderr_fd, "%s: the policy was not saved\n", cmd);
            return 1;
        }
        load_keys();
        return 0;
    }
    if (strcmp(action, "delete") == 0 && argc == 3) {
        int denied = consent(stderr_fd, cmd, [NSString stringWithFormat:@"Delete the SSH key \"%@\" (%@) from the "
                "Secure Enclave. It cannot be recovered; servers that trust it will refuse it.", name, key.fingerprint]);
        if (denied)
            return denied;
        OSStatus status = SecItemDelete((__bridge CFDictionaryRef) scoped(@{
                (__bridge id) kSecClass: (__bridge id) kSecClassKey,
                (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
                (__bridge id) kSecAttrApplicationTag: tag_for(name)}));
        SecItemDelete((__bridge CFDictionaryRef) settings_query(name));
        load_keys();
        if (status != errSecSuccess) {
            guest_printf(stderr_fd, "%s: the key was not deleted (status %d)\n", cmd, (int) status);
            return 1;
        }
        return 0;
    }
    ssh_key_usage(stderr_fd, cmd);
    return GUEST_EXIT_USAGE;
}
