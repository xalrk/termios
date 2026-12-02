// SSH agent backed by Secure Enclave keys: the "ssh-agent" host-bus service
// and the `termios ssh-key` command (docs/HOST_BUS.md).
//
// Keys are P-256 keys created in the Secure Enclave; the private key never
// leaves it. Every signature needs, in this order: a consent tap in the
// broker's prompt (capability ssh.sign: off by default, ask or off), then the
// system's Face ID, Touch ID or passcode prompt from the key's access
// control. A key's approval window ("window:N") skips both for N minutes
// after one approved signature by reusing the evaluated context.
//
// Simulator builds have no Secure Enclave: they create software keys in the
// Keychain instead, marked "simulator-software" everywhere they are shown.
#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>
#include <errno.h>
#include <string.h>
#import "HostBus.h"
#import "GuestPolicy.h"
#import "GuestCommandsSupport.h"
#include "HostBusCore.h"
#include "HostBusAgentProto.h"

#if TARGET_OS_SIMULATOR
#define SOFTWARE_KEYS 1
#else
#define SOFTWARE_KEYS 0
#endif

static NSString *const tag_prefix = @"dev.termios.ssh-key.";
// Session-binds need no prompt, so what a guest can make the app keep from
// them is bounded: bindings of live agent connections, and host key
// fingerprints seen (the oldest are forgotten first).
#define MAX_BINDINGS 64
#define MAX_KNOWN_HOSTS 512
static NSString *const settings_service = @"termios-ssh-keys";

@interface HBKey : NSObject
@property (copy) NSString *name;
@property (copy) NSData *blob;
@property (copy) NSString *fingerprint;
@property BOOL software;
@property unsigned windowMinutes;
@property BOOL biometryOnly;
@end
@implementation HBKey
@end

// What a session-bind told us about the server of one agent connection.
@interface HBBinding : NSObject
@property (copy) NSString *fingerprint;
@property (copy) NSString *hint;     // from the guest's known_hosts; a claim
@property (copy) NSString *checked;  // "checked", "not checked (...)" or "bad signature"
@property (copy) NSData *sessionID;  // the session's identifier: signatures must be for it
@property BOOL seenBefore;
@property BOOL forwarding;
@property (copy) NSDate *date;
@end
@implementation HBBinding
@end

static dispatch_queue_t agent_queue;
static NSLock *state_lock;
static NSArray<HBKey *> *key_cache;
static NSMutableDictionary<NSNumber *, HBBinding *> *bindings;     // conn_id, at most MAX_BINDINGS
static NSMutableDictionary<NSString *, NSDictionary *> *windows;   // name -> context, expiry
static NSMutableDictionary<NSValue *, LAContext *> *in_flight;     // chan -> context

// --- Settings per key (policy), a Keychain item beside the key ---

static NSDictionary *settings_query(NSString *name) {
    return @{(__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
            (__bridge id) kSecAttrService: settings_service, (__bridge id) kSecAttrAccount: name};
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
    if (data == nil)
        return false;
    SecItemDelete((__bridge CFDictionaryRef) settings_query(name));
    NSMutableDictionary *item = [settings_query(name) mutableCopy];
    item[(__bridge id) kSecValueData] = data;
    item[(__bridge id) kSecAttrAccessible] = (__bridge id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    return SecItemAdd((__bridge CFDictionaryRef) item, NULL) == errSecSuccess;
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
    NSDictionary *query = @{(__bridge id) kSecClass: (__bridge id) kSecClassKey,
            (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
            (__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeECSECPrimeRandom,
            (__bridge id) kSecReturnAttributes: @YES, (__bridge id) kSecReturnRef: @YES,
            (__bridge id) kSecMatchLimit: (__bridge id) kSecMatchLimitAll};
    CFTypeRef result = NULL;
    NSMutableArray<HBKey *> *keys = [NSMutableArray array];
    if (SecItemCopyMatching((__bridge CFDictionaryRef) query, &result) == errSecSuccess) {
        for (NSDictionary *item in (__bridge_transfer NSArray *) result) {
            NSData *tag = item[(__bridge id) kSecAttrApplicationTag];
            NSString *text = tag != nil ? [[NSString alloc] initWithData:tag encoding:NSUTF8StringEncoding] : nil;
            if (![text hasPrefix:tag_prefix])
                continue;
            NSString *name = [text substringFromIndex:tag_prefix.length];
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
            key.software = ![item[(__bridge id) kSecAttrTokenID] isEqual:(__bridge id) kSecAttrTokenIDSecureEnclave];
            NSDictionary *settings = read_settings(name);
            unsigned minutes = 0;
            if ([settings[@"policy"] isKindOfClass:NSString.class])
                hb_key_policy_parse([settings[@"policy"] UTF8String], &minutes);
            key.windowMinutes = minutes;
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

// --- Approval windows ---

static bool window_active(NSString *name) {
    [state_lock lock];
    NSDictionary *window = windows[name];
    bool active = window != nil && [window[@"expiry"] timeIntervalSinceNow] > 0;
    [state_lock unlock];
    return active;
}

static LAContext *window_context(NSString *name) {
    [state_lock lock];
    NSDictionary *window = windows[name];
    LAContext *context = window != nil && [window[@"expiry"] timeIntervalSinceNow] > 0 ? window[@"context"] : nil;
    [state_lock unlock];
    return context;
}

static void end_window(NSString *name, LAContext *only) {
    [state_lock lock];
    NSDictionary *window = windows[name];
    LAContext *context = window[@"context"];
    if (context != nil && (only == nil || context == only))
        [windows removeObjectForKey:name];
    else
        context = nil;
    [state_lock unlock];
    [context invalidate];
}

static void open_window(HBKey *key, LAContext *context) {
    if (key.windowMinutes == 0)
        return;
    NSDate *expiry = [NSDate dateWithTimeIntervalSinceNow:key.windowMinutes * 60.0];
    [state_lock lock];
    windows[key.name] = @{@"context": context, @"expiry": expiry};
    [state_lock unlock];
    NSString *name = key.name;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (key.windowMinutes * 60.0 * NSEC_PER_SEC)),
            agent_queue, ^{
        end_window(name, context);
    });
}

// --- Known hosts (host key fingerprints seen in session-bind) ---

static NSURL *known_hosts_url(void) {
    NSURL *base = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
            inDomains:NSUserDomainMask].firstObject;
    NSURL *dir = [base URLByAppendingPathComponent:@"HostBus" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return [dir URLByAppendingPathComponent:@"known-hosts.plist"];
}

// Agent queue. Returns whether the fingerprint was known, and records it.
static BOOL remember_host(NSString *fingerprint) {
    NSURL *url = known_hosts_url();
    NSMutableDictionary *hosts = [[NSDictionary dictionaryWithContentsOfURL:url] mutableCopy] ?:
            [NSMutableDictionary dictionary];
    for (id key in hosts.allKeys) {
        if (![key isKindOfClass:NSString.class] || ![hosts[key] isKindOfClass:NSDate.class])
            [hosts removeObjectForKey:key];
    }
    BOOL seen = hosts[fingerprint] != nil;
    hosts[fingerprint] = NSDate.date;
    while (hosts.count > MAX_KNOWN_HOSTS) {
        NSString *oldest = nil;
        for (NSString *key in hosts) {
            if (oldest == nil || [(NSDate *) hosts[key] compare:hosts[oldest]] == NSOrderedAscending)
                oldest = key;
        }
        [hosts removeObjectForKey:oldest];
    }
    [hosts writeToURL:url atomically:YES];
    return seen;
}

// --- Session-bind verification with the Security framework ---

static NSString *check_host_signature(const struct agent_session_bind *sb) {
    struct hb_ssh_pubkey key;
    char algorithm[40];
    const uint8_t *sig;
    size_t sig_len;
    if (hb_ssh_parse_pubkey(sb->host_key, sb->host_key_len, &key) < 0 ||
            hb_ssh_parse_signature(sb->signature, sb->signature_len, algorithm, sizeof(algorithm), &sig, &sig_len) < 0)
        return @"bad signature";
    NSData *message = [NSData dataWithBytes:sb->session_id length:sb->session_id_len];
    SecKeyRef public_key = NULL;
    SecKeyAlgorithm verify = NULL;
    NSData *signature = nil;
    if (strncmp(key.type, "ecdsa-sha2-", 11) == 0 && strcmp(algorithm, key.type) == 0) {
        verify = strcmp(key.curve, "nistp256") == 0 ? kSecKeyAlgorithmECDSASignatureMessageX962SHA256 :
                strcmp(key.curve, "nistp384") == 0 ? kSecKeyAlgorithmECDSASignatureMessageX962SHA384 :
                strcmp(key.curve, "nistp521") == 0 ? kSecKeyAlgorithmECDSASignatureMessageX962SHA512 : NULL;
        uint8_t der[160];
        size_t der_len;
        if (verify == NULL || hb_ecdsa_ssh_to_der(sig, sig_len, der, sizeof(der), &der_len) < 0)
            return @"not checked (unsupported curve)";
        signature = [NSData dataWithBytes:der length:der_len];
        public_key = SecKeyCreateWithData((__bridge CFDataRef) [NSData dataWithBytes:key.a length:key.a_len],
                (__bridge CFDictionaryRef) @{(__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeECSECPrimeRandom,
                        (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPublic}, NULL);
    } else if (strcmp(key.type, "ssh-rsa") == 0 &&
            (strcmp(algorithm, "rsa-sha2-256") == 0 || strcmp(algorithm, "rsa-sha2-512") == 0)) {
        verify = strcmp(algorithm, "rsa-sha2-256") == 0 ? kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA256 :
                kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA512;
        uint8_t der[2200];
        size_t der_len;
        if (hb_rsa_public_der(key.b, key.b_len, key.a, key.a_len, der, sizeof(der), &der_len) < 0)
            return @"not checked (key too large)";
        signature = [NSData dataWithBytes:sig length:sig_len];
        public_key = SecKeyCreateWithData((__bridge CFDataRef) [NSData dataWithBytes:der length:der_len],
                (__bridge CFDictionaryRef) @{(__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeRSA,
                        (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPublic}, NULL);
    } else if (strcmp(key.type, "ssh-ed25519") == 0) {
        // The Security framework has no Ed25519; CryptoKit's is Swift-only.
        return @"not checked (Ed25519)";
    } else {
        return @"not checked (unsupported key type)";
    }
    if (public_key == NULL)
        return @"bad signature";
    Boolean ok = SecKeyVerifySignature(public_key, verify, (__bridge CFDataRef) message,
            (__bridge CFDataRef) signature, NULL);
    CFRelease(public_key);
    return ok ? @"checked" : @"bad signature";
}

// --- The prompt's description (bus thread) ---

#define ROW @GUEST_POLICY_ROW

// The binding of the connection, when the data to sign is not for its
// session: such a signature is refused, as OpenSSH's own agent does.
static bool outside_session(HBBinding *binding, const uint8_t *data, size_t data_len) {
    return binding != nil && !agent_sign_data_in_session(data, data_len, binding.sessionID.bytes,
            binding.sessionID.length);
}

static NSString *describe_sign(const struct hostbus_policy_request *req, bool *preapproved, bool *refused) {
    const uint8_t *blob, *data;
    size_t blob_len, data_len;
    uint32_t flags;
    if (req->params == NULL || agent_parse_sign(req->params, req->params_len, &blob, &blob_len, &data, &data_len,
            &flags) < 0) {
        *refused = true;
        return nil;
    }
    HBKey *key = cached_key_for_blob(blob, blob_len);
    if (key == nil) {
        *refused = true;
        return nil;
    }
    [state_lock lock];
    HBBinding *binding = bindings[@(req->caller->conn_id)];
    [state_lock unlock];
    if (outside_session(binding, data, data_len)) {
        *refused = true;
        return nil;
    }
    *preapproved = window_active(key.name);
    NSMutableString *text = [NSMutableString stringWithFormat:@"Key: %@ (%@)%@", key.name, key.fingerprint,
            key.software ? @", simulator software key" : @""];
    if (binding == nil) {
        [text appendString:ROW @"Server: not named (no session-bind from ssh; for example ssh-keygen -Y sign)"];
    } else {
        if (binding.hint.length > 0)
            [text appendFormat:ROW @"Server: %@ (as named by the guest's known_hosts)", binding.hint];
        else
            [text appendString:ROW @"Server: not in the guest's known_hosts"];
        [text appendFormat:ROW @"Host key: %@, signature %@, %@", binding.fingerprint, binding.checked,
                binding.seenBefore ? @"seen before" : @"first time seen"];
        if (binding.forwarding)
            [text appendString:ROW @"Forwarded: the request comes from another machine"];
    }
    return text;
}

// --- Agent provider ---

static void reply_message(struct hostbus_chan *chan, const uint8_t *msg, size_t len) {
    hostbus_reply(chan, 0, msg, len);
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
    if (agent_parse_session_bind_call(params.bytes, params.length, &hint, &hint_len, &msg, &msg_len) < 0 ||
            agent_parse_session_bind(msg, msg_len, &sb) < 0) {
        reply_message(chan, out, agent_failure(out));
        return;
    }
    char fp[HB_FINGERPRINT_SIZE];
    hb_fingerprint(sb.host_key, sb.host_key_len, fp);
    HBBinding *binding = [HBBinding new];
    binding.fingerprint = @(fp);
    binding.hint = [[NSString alloc] initWithBytes:hint length:hint_len encoding:NSASCIIStringEncoding] ?: @"";
    binding.checked = check_host_signature(&sb);
    binding.sessionID = [NSData dataWithBytes:sb.session_id length:sb.session_id_len];
    binding.forwarding = sb.forwarding;
    binding.date = NSDate.date;
    const struct hostbus_caller *caller = hostbus_chan_caller(chan);
    if ([binding.checked isEqualToString:@"bad signature"]) {
        host_bus_record(@"SSH session-bind", binding.fingerprint, @"refused: the host's signature does not match",
                caller, NO);
        reply_message(chan, out, agent_failure(out));
        return;
    }
    binding.seenBefore = remember_host(binding.fingerprint);
    [state_lock lock];
    // Bindings of connections that ended long ago are dropped, and the
    // oldest when there are too many.
    for (NSNumber *conn in bindings.allKeys) {
        if ([bindings[conn].date timeIntervalSinceNow] < -3600)
            [bindings removeObjectForKey:conn];
    }
    bindings[@(caller->conn_id)] = binding;
    while (bindings.count > MAX_BINDINGS) {
        NSNumber *oldest = nil;
        for (NSNumber *conn in bindings) {
            if (oldest == nil || [bindings[conn].date compare:bindings[oldest].date] == NSOrderedAscending)
                oldest = conn;
        }
        [bindings removeObjectForKey:oldest];
    }
    [state_lock unlock];
    reply_message(chan, out, agent_success(out));
}

static void do_sign(struct hostbus_chan *chan, NSData *params) {
    const uint8_t *blob, *data;
    size_t blob_len, data_len;
    uint32_t flags;
    uint8_t failure[1];
    agent_failure(failure);
    if (agent_parse_sign(params.bytes, params.length, &blob, &blob_len, &data, &data_len, &flags) < 0) {
        reply_message(chan, failure, 1);
        return;
    }
    load_keys();
    HBKey *key = cached_key_for_blob(blob, blob_len);
    if (key == nil) {
        reply_message(chan, failure, 1);
        return;
    }
    const struct hostbus_caller *caller = hostbus_chan_caller(chan);
    [state_lock lock];
    HBBinding *binding = bindings[@(caller->conn_id)];
    [state_lock unlock];
    if (outside_session(binding, data, data_len)) {
        host_bus_record(@"SSH signature", key.name, @"refused: not for the login this connection named",
                caller, NO);
        reply_message(chan, failure, 1);
        return;
    }
    LAContext *context = window_context(key.name);
    bool reused = context != nil;
    if (context == nil)
        context = [LAContext new];
    context.localizedReason = binding.hint.length > 0 ?
            [NSString stringWithFormat:@"sign in to %@ with SSH key %@", binding.hint, key.name] :
            binding != nil ? [NSString stringWithFormat:@"sign in to the server %@ with SSH key %@",
                    binding.fingerprint, key.name] :
            [NSString stringWithFormat:@"sign with SSH key %@", key.name];
    NSValue *chan_key = [NSValue valueWithPointer:chan];
    [state_lock lock];
    in_flight[chan_key] = context;
    [state_lock unlock];

    NSDictionary *query = @{(__bridge id) kSecClass: (__bridge id) kSecClassKey,
            (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
            (__bridge id) kSecAttrApplicationTag: tag_for(key.name),
            (__bridge id) kSecReturnRef: @YES,
            (__bridge id) kSecUseAuthenticationContext: context};
    CFTypeRef ref = NULL;
    CFDataRef der = NULL;
    CFErrorRef error = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef) query, &ref) == errSecSuccess && ref != NULL) {
        // Shows the system prompt unless the context is already evaluated.
        der = SecKeyCreateSignature((SecKeyRef) ref, kSecKeyAlgorithmECDSASignatureMessageX962SHA256,
                (__bridge CFDataRef) [NSData dataWithBytes:data length:data_len], &error);
        CFRelease(ref);
    }
    [state_lock lock];
    [in_flight removeObjectForKey:chan_key];
    [state_lock unlock];

    uint8_t sig[200], out[260];
    size_t sig_len = 0;
    if (der != NULL && hb_ecdsa_der_to_ssh(CFDataGetBytePtr(der), (size_t) CFDataGetLength(der),
            "ecdsa-sha2-nistp256", sig, sizeof(sig), &sig_len) == 0) {
        reply_message(chan, out, agent_sign_response(sig, sig_len, out, sizeof(out)));
        if (!reused)
            open_window(key, context);
        host_bus_record(@"SSH signature", key.name, reused ? @"signed within the approval window" : @"signed",
                caller, YES);
    } else {
        NSString *why = error != NULL ? ((__bridge NSError *) error).localizedDescription : @"key unavailable";
        host_bus_record(@"SSH signature", key.name, [@"not signed: " stringByAppendingString:why], caller, NO);
        if (reused)
            end_window(key.name, context);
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
        }
        hostbus_chan_release(chan);
    });
    return 0;
}

static void cancel_signature(struct hostbus_chan *chan) {
    [state_lock lock];
    LAContext *context = in_flight[[NSValue valueWithPointer:chan]];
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

static void agent_lifecycle(void *ctx, int event) {
    (void) ctx;
    if (event != HOSTBUS_SUSPEND)
        return;
    // Approval windows do not survive the app leaving the screen unattended.
    [state_lock lock];
    NSArray *names = windows.allKeys;
    [state_lock unlock];
    for (NSString *name in names)
        end_window(name, nil);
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
    .lifecycle = agent_lifecycle,
};

static const struct hostbus_service agent_service = {
    .name = "ssh-agent",
    .version = 1,
    .capabilities = "[\"ssh-agent\",\"ecdsa-sha2-nistp256\",\"session-bind\",\"secure-enclave\"]",
    .methods = agent_methods,
    .n_methods = sizeof(agent_methods) / sizeof(agent_methods[0]),
    .ops = &agent_ops,
};

int host_bus_agent_register(void) {
    agent_queue = dispatch_queue_create("dev.termios.ssh-agent", DISPATCH_QUEUE_SERIAL);
    state_lock = [NSLock new];
    bindings = [NSMutableDictionary dictionary];
    windows = [NSMutableDictionary dictionary];
    in_flight = [NSMutableDictionary dictionary];
    key_cache = @[];
    dispatch_async(agent_queue, ^{
        load_keys();
    });
    host_bus_set_describer("ssh-agent", ^NSString *(const struct hostbus_policy_request *req, bool *preapproved,
            bool *refused) {
        if (strcmp(req->method, "sign") != 0)
            return nil;
        return describe_sign(req, preapproved, refused);
    });
    return hostbus_register(&agent_service);
}

// --- termios ssh-key ---

static void ssh_key_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s create NAME [--approve-for MINUTES] [--biometry-only]\n"
            "       %s list [--json]\n"
            "       %s public NAME\n"
            "       %s policy NAME ask|window:MINUTES\n"
            "       %s delete NAME\n", name, name, name, name, name);
}

// Asks the broker for ssh.key with the consent window. 0 when allowed.
static int consent(int fd, const char *name, NSString *detail) {
    int capability = guest_capability_from_id("ssh.key");
    if (capability < 0) {
        dprintf(fd, "%s: denied by policy (ssh.key: this build's broker has no such capability)\n", name);
        return GUEST_EXIT_DENIED;
    }
    return guest_policy_check(fd, name, (enum guest_capability) capability, "", detail.UTF8String);
}

static int create_key(int stdout_fd, int stderr_fd, const char *cmd, NSString *name, unsigned minutes,
        bool biometry_only) {
    if (key_named(name) != nil) {
        dprintf(stderr_fd, "%s: a key named %s exists\n", cmd, name.UTF8String);
        return 1;
    }
    LAContext *probe = [LAContext new];
    NSError *la_error = nil;
    LAPolicy needed = biometry_only ? LAPolicyDeviceOwnerAuthenticationWithBiometrics :
            LAPolicyDeviceOwnerAuthentication;
    if (!SOFTWARE_KEYS && ![probe canEvaluatePolicy:needed error:&la_error]) {
        dprintf(stderr_fd, "%s: %s\n", cmd, biometry_only ?
                "Face ID or Touch ID is not set up; create the key without --biometry-only" :
                "this device has no passcode; set one in Settings, Face ID & Passcode");
        return 1;
    }
    char policy[16];
    hb_key_policy_format(minutes, policy, sizeof(policy));
    NSString *detail = [NSString stringWithFormat:@"Create the SSH key \"%@\" in the Secure Enclave. Signing with it "
            "will ask %@; %s.", name, biometry_only ? @"for Face ID or Touch ID only" :
            @"for Face ID, Touch ID or the passcode", minutes ? "after one approval, no prompt for the minutes set" :
            "every time"];
    int denied = consent(stderr_fd, cmd, detail);
    if (denied)
        return denied;

    CFErrorRef error = NULL;
    NSMutableDictionary *private_attrs = [@{(__bridge id) kSecAttrIsPermanent: @YES,
            (__bridge id) kSecAttrApplicationTag: tag_for(name), (__bridge id) kSecAttrLabel: name} mutableCopy];
    NSMutableDictionary *attrs = [@{(__bridge id) kSecAttrKeyType: (__bridge id) kSecAttrKeyTypeECSECPrimeRandom,
            (__bridge id) kSecAttrKeySizeInBits: @256} mutableCopy];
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
        dprintf(stderr_fd, "%s: cannot set up access control: %s\n", cmd,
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
        dprintf(stderr_fd, "%s: the key was not created: %s\n", cmd,
                error != NULL ? ((__bridge NSError *) error).localizedDescription.UTF8String : "unknown error");
        if (error != NULL)
            CFRelease(error);
        return 1;
    }
    CFRelease(key);
    write_settings(name, @{@"policy": @(policy), @"biometry_only": @(biometry_only)});
    HBKey *created = key_named(name);
    if (created == nil) {
        dprintf(stderr_fd, "%s: the key was created but cannot be read back\n", cmd);
        return 1;
    }
    dprintf(stdout_fd, "%s\n", public_line(created).UTF8String);
    return 0;
}

int guest_ssh_key_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *cmd = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        ssh_key_usage(stdout_fd, cmd);
        dprintf(stdout_fd, "Keys live in the Secure Enclave of this device and cannot be exported, backed up or\n"
                "restored. termios ssh-agent offers them to ssh. Creating, deleting and changing the\n"
                "policy of a key needs your consent and authentication; signing needs ssh.sign turned on\n"
                "in the permission settings (termios permissions open).\n");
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
                char policy[16];
                hb_key_policy_format(key.windowMinutes, policy, sizeof(policy));
                [list addObject:@{@"name": key.name, @"type": @"ecdsa-sha2-nistp256", @"fingerprint": key.fingerprint,
                        @"policy": @(policy), @"storage": storage_text(key), @"biometry_only": @(key.biometryOnly),
                        @"public_key": public_line(key)}];
            }
            guest_print_json(stdout_fd, @{@"keys": list});
        } else {
            for (HBKey *key in keys) {
                char policy[16];
                hb_key_policy_format(key.windowMinutes, policy, sizeof(policy));
                dprintf(stdout_fd, "%s\t%s\t%s\t%s\n", key.name.UTF8String, key.fingerprint.UTF8String, policy,
                        storage_text(key).UTF8String);
            }
        }
        return 0;
    }
    if (argc < 3 || !hb_key_name_valid(argv[2])) {
        ssh_key_usage(stderr_fd, cmd);
        if (argc >= 3)
            dprintf(stderr_fd, "%s: NAME is 1 to 32 letters, digits, '.', '_' or '-'\n", cmd);
        return GUEST_EXIT_USAGE;
    }
    NSString *name = guest_string(argv[2]);
    if (strcmp(action, "create") == 0) {
        unsigned minutes = 0;
        bool biometry_only = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--biometry-only") == 0) {
                biometry_only = true;
            } else if (strcmp(argv[i], "--approve-for") == 0 && i + 1 < argc) {
                char text[24];
                snprintf(text, sizeof(text), "window:%s", argv[++i]);
                if (hb_key_policy_parse(text, &minutes) < 0) {
                    dprintf(stderr_fd, "%s: --approve-for takes 1 to %d minutes\n", cmd, HB_WINDOW_MAX_MINUTES);
                    return GUEST_EXIT_USAGE;
                }
            } else {
                ssh_key_usage(stderr_fd, cmd);
                return GUEST_EXIT_USAGE;
            }
        }
        return create_key(stdout_fd, stderr_fd, cmd, name, minutes, biometry_only);
    }
    HBKey *key = key_named(name);
    if (key == nil && (strcmp(action, "public") == 0 || strcmp(action, "delete") == 0 ||
            strcmp(action, "policy") == 0)) {
        dprintf(stderr_fd, "%s: no key named %s\n", cmd, name.UTF8String);
        return 1;
    }
    if (strcmp(action, "public") == 0 && argc == 3) {
        dprintf(stdout_fd, "%s\n", public_line(key).UTF8String);
        return 0;
    }
    if (strcmp(action, "policy") == 0 && argc == 4) {
        unsigned minutes;
        if (hb_key_policy_parse(argv[3], &minutes) < 0) {
            dprintf(stderr_fd, "%s: the policy is ask or window:1 to window:%d\n", cmd, HB_WINDOW_MAX_MINUTES);
            return GUEST_EXIT_USAGE;
        }
        int denied = consent(stderr_fd, cmd, [NSString stringWithFormat:@"Change when the SSH key \"%@\" asks: %s.",
                name, minutes ? "after one approval, no prompt for the minutes set" : "every time"]);
        if (denied)
            return denied;
        char policy[16];
        hb_key_policy_format(minutes, policy, sizeof(policy));
        NSMutableDictionary *settings = [read_settings(name) mutableCopy];
        settings[@"policy"] = @(policy);
        if (!write_settings(name, settings)) {
            dprintf(stderr_fd, "%s: the policy was not saved\n", cmd);
            return 1;
        }
        end_window(name, nil);
        load_keys();
        return 0;
    }
    if (strcmp(action, "delete") == 0 && argc == 3) {
        int denied = consent(stderr_fd, cmd, [NSString stringWithFormat:@"Delete the SSH key \"%@\" (%@) from the "
                "Secure Enclave. It cannot be recovered; servers that trust it will refuse it.", name, key.fingerprint]);
        if (denied)
            return denied;
        end_window(name, nil);
        NSDictionary *query = @{(__bridge id) kSecClass: (__bridge id) kSecClassKey,
                (__bridge id) kSecAttrKeyClass: (__bridge id) kSecAttrKeyClassPrivate,
                (__bridge id) kSecAttrApplicationTag: tag_for(name)};
        OSStatus status = SecItemDelete((__bridge CFDictionaryRef) query);
        SecItemDelete((__bridge CFDictionaryRef) settings_query(name));
        load_keys();
        if (status != errSecSuccess) {
            dprintf(stderr_fd, "%s: the key was not deleted (status %d)\n", cmd, (int) status);
            return 1;
        }
        return 0;
    }
    ssh_key_usage(stderr_fd, cmd);
    return GUEST_EXIT_USAGE;
}
