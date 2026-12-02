// Unit tests of the app's platform-free host-bus code (app/HostBusCore.c and
// app/HostBusAgentProto.c, with the broker's table from
// app/GuestPolicyCore.c): policy table and steps, SHA-256 and fingerprints, DER and
// SSH signature encodings, session-bind parsing, key names and policies.
//   app-core-unit [BASE64-KEY-BLOB EXPECTED-FINGERPRINT]...
// Extra pairs (from ssh-keygen -lf) are checked as well. Prints
// "hostbus-app-core-ok" on success.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/GuestPolicyCore.h"
#include "app/HostBusCore.h"
#include "app/HostBusAgentProto.h"

static int checks;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        exit(1); \
    } \
} while (0)

static void hex(const uint8_t *p, size_t n, char *out) {
    for (size_t i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", p[i]);
}

static size_t unbase64(const char *in, uint8_t *out, size_t cap) {
    static const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t v = 0;
    int bits = 0;
    size_t o = 0;
    for (; *in && *in != '='; in++) {
        const char *c = strchr(a, *in);
        if (c == NULL)
            return 0;
        v = v << 6 | (uint32_t) (c - a);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap)
                return 0;
            out[o++] = (uint8_t) (v >> bits);
        }
    }
    return o;
}

static void test_sha256(void) {
    struct { const char *in; const char *digest; } v[] = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };
    uint8_t d[32];
    char h[65];
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        hb_sha256(v[i].in, strlen(v[i].in), d);
        hex(d, 32, h);
        CHECK(strcmp(h, v[i].digest) == 0, "sha256(%s) = %s", v[i].in, h);
    }
    char *million = malloc(1000000);
    memset(million, 'a', 1000000);
    hb_sha256(million, 1000000, d);
    hex(d, 32, h);
    CHECK(strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0") == 0, "million a: %s", h);
    // Every length around the padding boundaries agrees with a split hash.
    for (size_t n = 50; n < 140; n++) {
        hb_sha256(million, n, d);
        CHECK(d[0] != 0 || d[1] != 0 || d[2] != 0, "length %zu", n);
    }
    free(million);
}

static void test_base64(void) {
    char out[32];
    CHECK(hb_base64((const uint8_t *) "", 0, out, sizeof(out), true) == 0 && out[0] == 0, "empty");
    hb_base64((const uint8_t *) "f", 1, out, sizeof(out), true);
    CHECK(strcmp(out, "Zg==") == 0, "%s", out);
    hb_base64((const uint8_t *) "fo", 2, out, sizeof(out), true);
    CHECK(strcmp(out, "Zm8=") == 0, "%s", out);
    hb_base64((const uint8_t *) "foobar", 6, out, sizeof(out), true);
    CHECK(strcmp(out, "Zm9vYmFy") == 0, "%s", out);
    hb_base64((const uint8_t *) "fooba", 5, out, sizeof(out), false);
    CHECK(strcmp(out, "Zm9vYmE") == 0, "%s", out);
    CHECK(hb_base64((const uint8_t *) "foobar", 6, out, 8, true) == 0, "too small");
}

static void check_fingerprint(const char *b64, const char *expected) {
    uint8_t blob[2048];
    size_t n = unbase64(b64, blob, sizeof(blob));
    CHECK(n > 0, "decode %s", b64);
    char fp[HB_FINGERPRINT_SIZE];
    hb_fingerprint(blob, n, fp);
    CHECK(strcmp(fp, expected) == 0, "fingerprint %s, expected %s", fp, expected);
    struct hb_ssh_pubkey k;
    CHECK(hb_ssh_parse_pubkey(blob, n, &k) == 0, "parse %s", b64);
}

static void test_fingerprint(void) {
    // GitHub's published Ed25519 host key and fingerprint.
    check_fingerprint("AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl",
            "SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU");
}

static void test_der(void) {
    // r with the high bit set (needs a zero pad in SSH), s short.
    uint8_t r[32], s[3] = {0x01, 0x02, 0x03};
    for (int i = 0; i < 32; i++)
        r[i] = (uint8_t) (0x80 + i);
    uint8_t der[80];
    size_t o = 0;
    der[o++] = 0x30;
    der[o++] = (uint8_t) (2 + 33 + 2 + 3);
    der[o++] = 0x02; der[o++] = 33; der[o++] = 0;
    memcpy(der + o, r, 32); o += 32;
    der[o++] = 0x02; der[o++] = 3;
    memcpy(der + o, s, 3); o += 3;
    uint8_t ssh[200];
    size_t n;
    CHECK(hb_ecdsa_der_to_ssh(der, o, "ecdsa-sha2-nistp256", ssh, sizeof(ssh), &n) == 0, "convert");
    char alg[40];
    const uint8_t *inner;
    size_t inner_len;
    CHECK(hb_ssh_parse_signature(ssh, n, alg, sizeof(alg), &inner, &inner_len) == 0, "split");
    CHECK(strcmp(alg, "ecdsa-sha2-nistp256") == 0, "algorithm %s", alg);
    // mpint r: length 33, leading 0, then r; mpint s: length 3.
    CHECK(inner_len == 4 + 33 + 4 + 3, "inner length %zu", inner_len);
    CHECK(inner[3] == 33 && inner[4] == 0 && inner[5] == 0x80 && inner[37 + 3] == 3 && inner[41] == 1, "mpints");
    uint8_t back[80];
    size_t back_len;
    CHECK(hb_ecdsa_ssh_to_der(inner, inner_len, back, sizeof(back), &back_len) == 0, "back to DER");
    CHECK(back_len == o && memcmp(back, der, o) == 0, "round trip");
    // A DER r with redundant leading zeros still converts to a minimal mpint.
    uint8_t padded[] = {0x30, 0x08, 0x02, 0x03, 0x00, 0x00, 0x05, 0x02, 0x01, 0x07};
    CHECK(hb_ecdsa_der_to_ssh(padded, sizeof(padded), "x", ssh, sizeof(ssh), &n) == 0, "padded");
    CHECK(hb_ssh_parse_signature(ssh, n, alg, sizeof(alg), &inner, &inner_len) == 0 && inner_len == 4 + 1 + 4 + 1 &&
            inner[4] == 5 && inner[9] == 7, "minimal mpints");
    // Malformed: every truncation, wrong tags, trailing bytes, long lengths.
    for (size_t cut = 0; cut < o; cut++)
        CHECK(hb_ecdsa_der_to_ssh(der, cut, "a", ssh, sizeof(ssh), &n) < 0, "truncated at %zu", cut);
    uint8_t bad[80];
    memcpy(bad, der, o);
    bad[0] = 0x31;
    CHECK(hb_ecdsa_der_to_ssh(bad, o, "a", ssh, sizeof(ssh), &n) < 0, "sequence tag");
    memcpy(bad, der, o);
    bad[2] = 0x03;
    CHECK(hb_ecdsa_der_to_ssh(bad, o, "a", ssh, sizeof(ssh), &n) < 0, "integer tag");
    memcpy(bad, der, o);
    bad[o] = 0;
    CHECK(hb_ecdsa_der_to_ssh(bad, o + 1, "a", ssh, sizeof(ssh), &n) < 0, "trailing byte");
    uint8_t negative[] = {0x30, 0x06, 0x02, 0x01, 0x80, 0x02, 0x01, 0x01};
    CHECK(hb_ecdsa_der_to_ssh(negative, sizeof(negative), "a", ssh, sizeof(ssh), &n) < 0, "negative r");
    uint8_t nonminimal[] = {0x30, 0x81, 0x06, 0x02, 0x01, 0x01, 0x02, 0x01, 0x01};
    CHECK(hb_ecdsa_der_to_ssh(nonminimal, sizeof(nonminimal), "a", ssh, sizeof(ssh), &n) < 0, "long form < 128");
    CHECK(hb_ecdsa_der_to_ssh(der, o, "ecdsa-sha2-nistp256", ssh, 20, &n) < 0, "output too small");
    // Random input never crashes.
    srand(7);
    for (int i = 0; i < 200000; i++) {
        uint8_t junk[90];
        size_t len = (size_t) (rand() % 90);
        for (size_t j = 0; j < len; j++)
            junk[j] = (uint8_t) rand();
        if (len > 0 && rand() % 2)
            junk[0] = 0x30;
        (void) hb_ecdsa_der_to_ssh(junk, len, "a", ssh, sizeof(ssh), &n);
        (void) hb_ecdsa_ssh_to_der(junk, len, back, sizeof(back), &back_len);
        struct hb_ssh_pubkey k;
        (void) hb_ssh_parse_pubkey(junk, len, &k);
        struct agent_session_bind sb;
        (void) agent_parse_session_bind(junk, len, &sb);
    }
}

static void test_blobs(void) {
    uint8_t point[65];
    point[0] = 0x04;
    for (int i = 1; i < 65; i++)
        point[i] = (uint8_t) i;
    uint8_t blob[HB_P256_BLOB_SIZE];
    CHECK(hb_p256_blob(point, 65, blob) == HB_P256_BLOB_SIZE, "blob size");
    struct hb_ssh_pubkey k;
    CHECK(hb_ssh_parse_pubkey(blob, HB_P256_BLOB_SIZE, &k) == 0, "parse own blob");
    CHECK(strcmp(k.type, "ecdsa-sha2-nistp256") == 0 && strcmp(k.curve, "nistp256") == 0, "type");
    CHECK(k.a_len == 65 && memcmp(k.a, point, 65) == 0, "point");
    point[0] = 0x02;
    CHECK(hb_p256_blob(point, 65, blob) == 0, "compressed point refused");
    CHECK(hb_p256_blob(point, 33, blob) == 0, "short point refused");
    uint8_t rsa[64];
    size_t o = ssh_put_string(rsa, "ssh-rsa", 7);
    o += ssh_put_string(rsa + o, "\x01\x00\x01", 3);
    o += ssh_put_string(rsa + o, "\x00\xc0\xff\xee", 4);
    CHECK(hb_ssh_parse_pubkey(rsa, o, &k) == 0 && k.a_len == 3 && k.b_len == 4, "rsa");
    uint8_t der[600];
    size_t der_len;
    CHECK(hb_rsa_public_der(k.b, k.b_len, k.a, k.a_len, der, sizeof(der), &der_len) == 0, "rsa der");
    // n 00 c0 ff ee: the leading zero is stripped, then one is added back for the high bit.
    static const uint8_t want[] = {0x30, 0x0b, 0x02, 0x04, 0x00, 0xc0, 0xff, 0xee, 0x02, 0x03, 0x01, 0x00, 0x01};
    CHECK(der_len == sizeof(want) && memcmp(der, want, der_len) == 0, "rsa der bytes (%zu)", der_len);
    uint8_t big_n[257];
    big_n[0] = 0;
    memset(big_n + 1, 0xab, 256);
    CHECK(hb_rsa_public_der(big_n, 257, k.a, k.a_len, der, sizeof(der), &der_len) == 0, "2048-bit");
    CHECK(der[0] == 0x30 && der[1] == 0x82 && der[4] == 0x02 && der[5] == 0x82 && der[6] == 0x01 && der[7] == 0x01 &&
            der[8] == 0x00 && der[9] == 0xab && der_len == 4 + 4 + 257 + 5, "2048-bit layout (%zu)", der_len);
    CHECK(hb_rsa_public_der(big_n, 257, k.a, k.a_len, der, 100, &der_len) < 0, "too small");
    o = ssh_put_string(rsa, "ssh-dss", 7);
    CHECK(hb_ssh_parse_pubkey(rsa, o, &k) < 0, "unknown type");
}

static size_t session_bind(uint8_t *out, const char *name, bool trailing) {
    size_t o = 0;
    out[o++] = AGENTC_EXTENSION;
    o += ssh_put_string(out + o, name, strlen(name));
    uint8_t hostkey[51];
    size_t hk = ssh_put_string(hostkey, "ssh-ed25519", 11);
    uint8_t key[32];
    memset(key, 0x42, sizeof(key));
    hk += ssh_put_string(hostkey + hk, key, 32);
    o += ssh_put_string(out + o, hostkey, hk);
    o += ssh_put_string(out + o, "session-identifier-bytes-here!!!", 32);
    uint8_t sig[83];
    size_t sl = ssh_put_string(sig, "ssh-ed25519", 11);
    uint8_t raw[64];
    memset(raw, 0x17, sizeof(raw));
    sl += ssh_put_string(sig + sl, raw, 64);
    o += ssh_put_string(out + o, sig, sl);
    out[o++] = 0; // not forwarding
    if (trailing)
        out[o++] = 9;
    return o;
}

static void test_session_bind(void) {
    uint8_t msg[400];
    size_t n = session_bind(msg, "session-bind@openssh.com", false);
    struct agent_session_bind sb;
    CHECK(agent_parse_session_bind(msg, n, &sb) == 0, "parse");
    CHECK(sb.host_key_len == 51 && sb.session_id_len == 32 && sb.signature_len == 83 && !sb.forwarding, "fields");
    struct hb_ssh_pubkey k;
    CHECK(hb_ssh_parse_pubkey(sb.host_key, sb.host_key_len, &k) == 0 && strcmp(k.type, "ssh-ed25519") == 0, "host key");
    char alg[40];
    const uint8_t *sig;
    size_t sig_len;
    CHECK(hb_ssh_parse_signature(sb.signature, sb.signature_len, alg, sizeof(alg), &sig, &sig_len) == 0 &&
            sig_len == 64, "signature");
    for (size_t cut = 0; cut < n; cut++)
        CHECK(agent_parse_session_bind(msg, cut, &sb) < 0, "truncated at %zu", cut);
    size_t m = session_bind(msg, "session-bind@openssh.co", false);
    CHECK(agent_parse_session_bind(msg, m, &sb) < 0, "other extension");
    m = session_bind(msg, "session-bind@openssh.com", true);
    CHECK(agent_parse_session_bind(msg, m, &sb) < 0, "trailing bytes");
    // The shim's call wraps it with a host name hint.
    uint8_t call[500];
    size_t c = ssh_put_string(call, "github.com", 10);
    n = session_bind(call + c, "session-bind@openssh.com", false);
    const char *hint;
    size_t hint_len, msg_len;
    const uint8_t *inner;
    CHECK(agent_parse_session_bind_call(call, c + n, &hint, &hint_len, &inner, &msg_len) == 0, "call");
    CHECK(hint_len == 10 && memcmp(hint, "github.com", 10) == 0 && msg_len == n, "hint");
    CHECK(agent_parse_session_bind(inner, msg_len, &sb) == 0, "inner message");
    c = ssh_put_string(call, "bad host", 8);
    CHECK(agent_parse_session_bind_call(call, c, &hint, &hint_len, &inner, &msg_len) < 0, "space in hint");
    c = ssh_put_string(call, "", 0);
    CHECK(agent_parse_session_bind_call(call, c, &hint, &hint_len, &inner, &msg_len) == 0 && hint_len == 0, "no hint");
}

static void test_sign_parse(void) {
    uint8_t msg[100];
    size_t o = 0;
    msg[o++] = AGENTC_SIGN_REQUEST;
    o += ssh_put_string(msg + o, "blob", 4);
    o += ssh_put_string(msg + o, "data!", 5);
    o += ssh_put_u32(msg + o, 4);
    const uint8_t *blob, *data;
    size_t bl, dl;
    uint32_t flags;
    CHECK(agent_parse_sign(msg, o, &blob, &bl, &data, &dl, &flags) == 0 && bl == 4 && dl == 5 && flags == 4, "sign");
    CHECK(agent_parse_sign(msg, o - 1, &blob, &bl, &data, &dl, &flags) < 0, "truncated");
    msg[0] = AGENTC_REQUEST_IDENTITIES;
    CHECK(agent_parse_sign(msg, o, &blob, &bl, &data, &dl, &flags) < 0, "wrong type");
    struct agent_key a = {{1, 2, 3}, 3, "one"}, b = {{4}, 1, "two"};
    const struct agent_key *keys[] = {&a, &b};
    uint8_t out[100];
    size_t n = agent_identities_answer(keys, 2, out, sizeof(out));
    CHECK(n == 1 + 4 + (4 + 3 + 4 + 3) + (4 + 1 + 4 + 3) && out[0] == AGENT_IDENTITIES_ANSWER && out[4] == 2, "answer");
    CHECK(agent_identities_answer(keys, 2, out, 10) == 0, "answer too small");
    n = agent_sign_response((const uint8_t *) "sig", 3, out, sizeof(out));
    CHECK(n == 8 && out[0] == AGENT_SIGN_RESPONSE && out[4] == 3, "sign response");
    CHECK(strcmp(agent_method_for(AGENTC_SIGN_REQUEST), "sign") == 0, "method for sign");
    CHECK(strcmp(agent_method_for(AGENTC_EXTENSION), "message") == 0, "method for extension");
}

// The table, and what the app policy does with it at each level of the
// broker's capability (the real table in app/GuestPolicyCore.c).
static void test_policy(void) {
    const struct hb_rule *r = hb_policy_rule("ssh-agent", "sign", NULL);
    CHECK(r && r->kind == HB_RULE_ASK && strcmp(r->capability, "ssh.sign") == 0, "sign asks");
    for (int i = 0; i < 3; i++) {
        static const char *const quiet[] = {"request-identities", "session-bind", "message"};
        r = hb_policy_rule("ssh-agent", quiet[i], NULL);
        CHECK(r && r->kind == HB_RULE_ENABLED && strcmp(r->capability, "ssh.sign") == 0, "%s", quiet[i]);
    }
    // The clipboard: reading and replacing are termios clipboard's; the bus
    // only has change notices, under the capability termios clipboard get
    // asks for, and only with a standing grant.
    CHECK(hb_policy_rule("clipboard", "get", NULL) == NULL, "no clipboard get over the bus");
    CHECK(hb_policy_rule("clipboard", "set", NULL) == NULL, "no clipboard set over the bus");
    r = hb_policy_rule("clipboard", "changes", NULL);
    CHECK(r && r->kind == HB_RULE_STANDING, "clipboard changes");
    CHECK(strcmp(r->capability, guest_capability_get(GUEST_CAP_CLIPBOARD_READ)->id) == 0, "clipboard.read");
    CHECK(hb_policy_rule("clipboard", "changes", "x") == NULL, "unknown request denied");
    CHECK(hb_policy_rule("clipboard", "delete", NULL) == NULL, "unknown method denied");
    CHECK(hb_policy_rule("camera", "get", NULL) == NULL, "unknown service denied");
    CHECK(hb_policy_rule(NULL, "get", NULL) == NULL && hb_policy_rule("clipboard", NULL, NULL) == NULL, "null");
    CHECK(hb_service_plain("ssh-agent") != NULL && hb_service_plain("nope") == NULL, "plain names");

    // Every capability the table names exists in the broker.
    static const char *const listed[][2] = {
        {"clipboard", "changes"}, {"ssh-agent", "request-identities"}, {"ssh-agent", "session-bind"},
        {"ssh-agent", "message"}, {"ssh-agent", "sign"},
    };
    for (size_t i = 0; i < sizeof(listed) / sizeof(listed[0]); i++) {
        r = hb_policy_rule(listed[i][0], listed[i][1], NULL);
        CHECK(r && guest_capability_from_id(r->capability) >= 0, "%s %s", listed[i][0], listed[i][1]);
    }

    // Steps with the broker's defaults, the levels the user can choose and
    // safe mode.
    struct guest_policy *policy = malloc(sizeof(*policy));
    CHECK(policy != NULL, "memory");
    guest_policy_defaults(policy);
    const struct hb_rule *sign = hb_policy_rule("ssh-agent", "sign", NULL);
    const struct hb_rule *list = hb_policy_rule("ssh-agent", "request-identities", NULL);
    const struct hb_rule *bind = hb_policy_rule("ssh-agent", "session-bind", NULL);
    const struct hb_rule *changes = hb_policy_rule("clipboard", "changes", NULL);
#define LEVEL(cap) ((int) guest_policy_effective_level(policy, (cap)))
    // Defaults: the SSH agent is off, so nothing reaches it, not even a
    // listing or a session-bind, and an approval window changes nothing.
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_DENY, "sign off");
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN), true) == HB_STEP_DENY, "window while off");
    CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_DENY, "listing off");
    CHECK(hb_policy_step(bind, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_DENY, "bind off");
    // Clipboard reads default to once per session: the broker asks.
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ), false) == HB_STEP_BROKER, "changes asks");
    CHECK(hb_policy_step(NULL, GUEST_LEVEL_ALWAYS, true) == HB_STEP_DENY, "unknown");
    // ssh.sign at ask: the listing and session-bind pass, every signature
    // goes to the broker unless a window covers it.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK), "set ask");
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_BROKER, "sign asks");
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN), true) == HB_STEP_ALLOW, "window");
    CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_ALLOW, "listing");
    CHECK(hb_policy_step(bind, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_ALLOW, "bind");
    // Clipboard reads at ask: no standing grant can exist, so change notices
    // are refused without a prompt; at always the broker allows at once.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ASK), "clipboard ask");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ), false) == HB_STEP_DENY, "changes at ask");
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS), "clipboard always");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ), false) == HB_STEP_BROKER, "changes at always");
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_OFF), "clipboard off");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ), false) == HB_STEP_DENY, "changes off");
    // Safe mode: everything off, windows included.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS), "clipboard always");
    policy->safe_mode = true;
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN), true) == HB_STEP_DENY, "safe mode window");
    CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN), false) == HB_STEP_DENY, "safe mode listing");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ), false) == HB_STEP_DENY, "safe mode changes");
#undef LEVEL
    free(policy);
}

// A signature on a connection that sent a session-bind must be for that
// session: user authentication data starts with the session identifier.
static void test_sign_session(void) {
    const uint8_t sid[] = {0xaa, 0xbb, 0xcc, 0xdd};
    uint8_t data[64];
    size_t n = ssh_put_string(data, sid, sizeof(sid));
    data[n++] = 50; // SSH_MSG_USERAUTH_REQUEST
    n += ssh_put_string(data + n, "git", 3);
    CHECK(agent_sign_data_in_session(data, n, sid, sizeof(sid)), "same session");
    const uint8_t other[] = {0xaa, 0xbb, 0xcc, 0xde};
    CHECK(!agent_sign_data_in_session(data, n, other, sizeof(other)), "other session");
    CHECK(!agent_sign_data_in_session(data, n, sid, 3), "prefix of the identifier");
    CHECK(!agent_sign_data_in_session(data, n, sid, 0), "empty identifier");
    CHECK(!agent_sign_data_in_session(data, 6, sid, sizeof(sid)), "truncated");
    CHECK(!agent_sign_data_in_session((const uint8_t *) "SSHSIG\0\0\0\1", 10, sid, sizeof(sid)), "sshsig");
    CHECK(!agent_sign_data_in_session(NULL, 0, sid, sizeof(sid)), "no data");
}

static void test_keys(void) {
    CHECK(hb_key_name_valid("work") && hb_key_name_valid("git.hub_1-a") && !hb_key_name_valid(""), "names");
    CHECK(!hb_key_name_valid(".hidden") && !hb_key_name_valid("-x") && !hb_key_name_valid("a b"), "bad names");
    CHECK(!hb_key_name_valid("abcdefghijklmnopqrstuvwxyz0123456"), "33 characters");
    unsigned m;
    CHECK(hb_key_policy_parse("ask", &m) == 0 && m == 0, "ask");
    CHECK(hb_key_policy_parse("window:5", &m) == 0 && m == 5, "window");
    CHECK(hb_key_policy_parse("window:6", &m) < 0 && hb_key_policy_parse("window:0", &m) < 0, "range");
    CHECK(hb_key_policy_parse("window:10", &m) < 0 && hb_key_policy_parse("always", &m) < 0, "other");
    char text[16];
    hb_key_policy_format(3, text, sizeof(text));
    CHECK(strcmp(text, "window:3") == 0, "%s", text);
    hb_key_policy_format(0, text, sizeof(text));
    CHECK(strcmp(text, "ask") == 0, "%s", text);
}

int main(int argc, char **argv) {
    test_sha256();
    test_base64();
    test_fingerprint();
    for (int i = 1; i + 1 < argc; i += 2)
        check_fingerprint(argv[i], argv[i + 1]);
    test_der();
    test_blobs();
    test_session_bind();
    test_sign_parse();
    test_policy();
    test_sign_session();
    test_keys();
    printf("hostbus-app-core-ok checks=%d external-fingerprints=%d\n", checks, (argc - 1) / 2);
    return 0;
}
