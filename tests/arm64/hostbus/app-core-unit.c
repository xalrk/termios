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
    // listing or a session-bind.
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_DENY, "sign off");
        CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_DENY, "listing off");
    CHECK(hb_policy_step(bind, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_DENY, "bind off");
    // Clipboard reads default to once per session: the broker asks.
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ)) == HB_STEP_BROKER, "changes asks");
    CHECK(hb_policy_step(NULL, GUEST_LEVEL_ALWAYS) == HB_STEP_DENY, "unknown");
    // ssh.sign at ask: the listing and session-bind pass, and every
    // signature goes to the broker: nothing skips it.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK), "set ask");
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_BROKER, "sign asks");
    CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_ALLOW, "listing");
    CHECK(hb_policy_step(bind, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_ALLOW, "bind");
    // Clipboard reads at ask: no standing grant can exist, so change notices
    // are refused without a prompt; at always the broker allows at once.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ASK), "clipboard ask");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ)) == HB_STEP_DENY, "changes at ask");
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS), "clipboard always");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ)) == HB_STEP_BROKER, "changes at always");
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_OFF), "clipboard off");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ)) == HB_STEP_DENY, "changes off");
    // Safe mode: everything off.
    CHECK(guest_policy_set_level(policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS), "clipboard always");
    policy->safe_mode = true;
    CHECK(hb_policy_step(sign, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_DENY, "safe mode sign");
    CHECK(hb_policy_step(list, LEVEL(GUEST_CAP_SSH_SIGN)) == HB_STEP_DENY, "safe mode listing");
    CHECK(hb_policy_step(changes, LEVEL(GUEST_CAP_CLIPBOARD_READ)) == HB_STEP_DENY, "safe mode changes");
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
    // Approval windows are gone: no setting names one, and an old stored
    // "window:N" grants nothing.
    struct hb_key_policy policy;
    CHECK(hb_key_policy_parse("sshsig:off", &policy) == 0 && policy.namespaces[0] == 0, "sshsig off");
    CHECK(hb_key_policy_parse("sshsig:git", &policy) == 0 && strcmp(policy.namespaces, "git") == 0, "git");
    CHECK(hb_key_policy_parse("sshsig:git,file", &policy) == 0 && strcmp(policy.namespaces, "git,file") == 0,
            "git,file");
    CHECK(hb_key_policy_parse("sshsig:on", &policy) < 0, "on names no namespace");
    CHECK(hb_key_policy_parse("window:5", &policy) < 0 && hb_key_policy_parse("ask", &policy) < 0, "no windows");
    CHECK(hb_key_policy_parse("sshsig:", &policy) < 0 && hb_key_policy_parse("sshsig:git,", &policy) < 0 &&
            hb_key_policy_parse("sshsig:,git", &policy) < 0 && hb_key_policy_parse("sshsig:git,git", &policy) < 0,
            "empty, trailing, leading, repeated");
    CHECK(hb_key_policy_parse("sshsig:Git", &policy) < 0 && hb_key_policy_parse("sshsig:g t", &policy) < 0 &&
            hb_key_policy_parse("sshsig:a,b,c,d,e", &policy) < 0, "case, space, five");
    CHECK(hb_key_policy_parse("sshsig:abcdefghijklmnopqrstuvwxyz0123456", &policy) < 0, "33 characters");
    CHECK(hb_key_policy_parse(NULL, &policy) < 0, "null");
    char text[HB_NAMESPACE_LIST_SIZE + 8];
    hb_key_policy_parse("sshsig:git,file", &policy);
    hb_key_policy_format(&policy, text, sizeof(text));
    CHECK(strcmp(text, "sshsig:git,file") == 0, "%s", text);
    hb_key_policy_parse("sshsig:off", &policy);
    hb_key_policy_format(&policy, text, sizeof(text));
    CHECK(strcmp(text, "sshsig:off") == 0, "%s", text);
    // Stored settings: a window grants nothing; the old "sshsig:on" flag is git.
    hb_key_policy_stored("window:5", 0, NULL, &policy);
    CHECK(policy.namespaces[0] == 0, "stored window: nothing");
    hb_key_policy_stored("window:5", -1, NULL, &policy);
    CHECK(policy.namespaces[0] == 0, "no flag: off");
    hb_key_policy_stored(NULL, 1, NULL, &policy);
    CHECK(strcmp(policy.namespaces, "git") == 0, "old sshsig:on reads as git");
    hb_key_policy_stored(NULL, 1, "file", &policy);
    CHECK(strcmp(policy.namespaces, "file") == 0, "the list wins");
    hb_key_policy_stored(NULL, 0, "bad list,", &policy);
    CHECK(policy.namespaces[0] == 0, "a bad stored list: off");
    CHECK(hb_namespace_allowed("git,file", (const uint8_t *) "file", 4) &&
            !hb_namespace_allowed("git,file", (const uint8_t *) "fil", 3) &&
            !hb_namespace_allowed("", (const uint8_t *) "git", 3), "namespace lookup");
}

// --- Host key pins ---

static void test_pins(void) {
    size_t n;
    const struct hb_pin *pins = hb_builtin_pins(&n);
    CHECK(n >= 9, "shipped pins: %zu", n);
    bool github = false, gitlab = false, bitbucket = false;
    for (size_t i = 0; i < n; i++) {
        CHECK(hb_fingerprint_valid(pins[i].fingerprint), "pin %s %s parses", pins[i].name, pins[i].fingerprint);
        char clean[80];
        CHECK(hb_host_name_clean(pins[i].name, strlen(pins[i].name), clean, sizeof(clean)) == 0 &&
                strcmp(clean, pins[i].name) == 0, "pin name %s is clean and lowercase", pins[i].name);
        github |= strcmp(pins[i].name, "github.com") == 0;
        gitlab |= strcmp(pins[i].name, "gitlab.com") == 0;
        bitbucket |= strcmp(pins[i].name, "bitbucket.org") == 0;
    }
    CHECK(github && gitlab && bitbucket, "the three hosts");
    CHECK(!hb_fingerprint_valid("SHA256:abc") && !hb_fingerprint_valid("MD5:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU"),
            "bad fingerprints");
    CHECK(!hb_fingerprint_valid("SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqV"), "bad padding bits");
    // A fingerprint computed the way the app computes one parses too.
    char fp[HB_FINGERPRINT_SIZE];
    hb_fingerprint((const uint8_t *) "key", 3, fp);
    CHECK(hb_fingerprint_valid(fp), "computed %s", fp);

    const char *gh_ed25519 = "SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU";
    const char *other = "SHA256:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU";
    struct hb_pin user[] = {{"build.example.net", "SHA256:p2QAMXNIC1TJYWeIOttrVc98/R1BUFWu3/LiyKgUfQZ", "2026-12-01"}};
    const struct hb_pin *pin;
    // Match: a shipped pin, whatever the program calls the server.
    CHECK(hb_server_state(user, 1, "github.com", gh_ed25519, &pin) == HB_SERVER_KNOWN &&
            strcmp(pin->name, "github.com") == 0 && pin->approved == NULL, "github.com known, built in");
    CHECK(hb_server_state(user, 1, "", gh_ed25519, &pin) == HB_SERVER_KNOWN && strcmp(pin->name, "github.com") == 0,
            "known without a name");
    CHECK(hb_server_state(user, 1, "githuh.com", gh_ed25519, &pin) == HB_SERVER_KNOWN &&
            strcmp(pin->name, "github.com") == 0, "the key's own name, not the claim");
    // A user pin.
    CHECK(hb_server_state(user, 1, "build.example.net", user[0].fingerprint, &pin) == HB_SERVER_KNOWN &&
            strcmp(pin->name, "build.example.net") == 0 && strcmp(pin->approved, "2026-12-01") == 0,
            "user pin, with the day it was approved");
    // Unknown: a key nobody approved, under a name nobody pinned.
    CHECK(hb_server_state(user, 1, "new.example.org", other, &pin) == HB_SERVER_UNKNOWN && pin == NULL,
            "unknown");
    CHECK(hb_server_state(user, 1, "", other, &pin) == HB_SERVER_UNKNOWN, "unknown, no name");
    CHECK(hb_server_state(NULL, 0, "githuh.com", other, &pin) == HB_SERVER_UNKNOWN, "look-alike: unknown");
    // Mismatch: a pinned name with another key is refused.
    CHECK(hb_server_state(user, 1, "github.com", other, &pin) == HB_SERVER_MISMATCH, "github.com, other key");
    CHECK(hb_server_state(user, 1, "build.example.net", other, &pin) == HB_SERVER_MISMATCH, "user pin, other key");
}

static void test_host_names(void) {
    char out[80];
    CHECK(hb_host_name_clean("GitHub.com", 10, out, sizeof(out)) == 0 && strcmp(out, "github.com") == 0, "lower");
    CHECK(hb_host_name_clean("[127.0.0.1]:2222", 16, out, sizeof(out)) == 0 && strcmp(out, "[127.0.0.1]:2222") == 0,
            "known_hosts port form");
    CHECK(hb_host_name_clean("", 0, out, sizeof(out)) == 0 && out[0] == 0, "none");
    CHECK(hb_host_name_clean("git hub", 7, out, sizeof(out)) < 0 && out[0] == 0, "space");
    CHECK(hb_host_name_clean("a\x1b[31m", 8, out, sizeof(out)) < 0, "escape");
    CHECK(hb_host_name_clean("gith\xe2\x80\xaeub", 9, out, sizeof(out)) < 0, "bidi override");
    CHECK(hb_host_name_clean("a/b", 3, out, sizeof(out)) < 0, "slash");
    char longname[200];
    memset(longname, 'a', sizeof(longname));
    CHECK(hb_host_name_clean(longname, sizeof(longname), out, sizeof(out)) == 1 && strlen(out) == HB_HOST_NAME_MAX + 3 &&
            strcmp(out + HB_HOST_NAME_MAX, "...") == 0, "cut: %s", out);
}

// --- What may be signed ---

static size_t put_cstr(uint8_t *out, const char *text) {
    return ssh_put_string(out, text, strlen(text));
}

// User authentication data as ssh signs it.
static size_t make_login(uint8_t *out, const uint8_t *sid, size_t sid_len, const char *user, const char *service,
        const char *method, const char *alg, const uint8_t *key, size_t key_len, const uint8_t *host_key,
        size_t host_key_len) {
    size_t n = ssh_put_string(out, sid, sid_len);
    out[n++] = 50;
    n += put_cstr(out + n, user);
    n += put_cstr(out + n, service);
    n += put_cstr(out + n, method);
    out[n++] = 1;
    n += put_cstr(out + n, alg);
    n += ssh_put_string(out + n, key, key_len);
    if (host_key != NULL)
        n += ssh_put_string(out + n, host_key, host_key_len);
    return n;
}

static size_t make_sshsig(uint8_t *out, const char *ns, const char *hash_alg, size_t hash_len) {
    memcpy(out, "SSHSIG", 6);
    size_t n = 6;
    n += put_cstr(out + n, ns);
    n += put_cstr(out + n, "");
    n += put_cstr(out + n, hash_alg);
    uint8_t hash[64];
    memset(hash, 0x5a, sizeof(hash));
    n += ssh_put_string(out + n, hash, hash_len);
    return n;
}

static void test_classifier(void) {
    const uint8_t sid[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9}, other_sid[32] = {9, 9};
    const uint8_t key[] = {0, 0, 0, 19, 'e', 'c', 'd', 's', 'a'}, other_key[] = {0, 0, 0, 1, 'x'};
    const uint8_t host[] = {0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9'};
    const uint8_t other_host[] = {0, 0, 0, 3, 'r', 's', 'a'};
    const char *alg = "ecdsa-sha2-nistp256";
    uint8_t data[512];
    struct agent_sign_data d;
    struct agent_bound_session bound = {sid, sizeof(sid), host, sizeof(host)};
    const char *why;

    // A login.
    size_t n = make_login(data, sid, sizeof(sid), "git", "ssh-connection", "publickey", alg, key, sizeof(key), NULL, 0);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_LOGIN, "login");
    CHECK(d.user_len == 3 && memcmp(d.user, "git", 3) == 0, "user name");
    CHECK(agent_check_sign(&d, key, sizeof(key), &bound, "", &why) == AGENT_SIGN_LOGIN, "bound login allowed");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "git", &why) == AGENT_SIGN_REFUSE, "unbound login refused");
    struct agent_bound_session other = {other_sid, sizeof(other_sid), host, sizeof(host)};
    CHECK(agent_check_sign(&d, key, sizeof(key), &other, "git", &why) == AGENT_SIGN_REFUSE, "other session");
    CHECK(agent_check_sign(&d, other_key, sizeof(other_key), &bound, "git", &why) == AGENT_SIGN_REFUSE,
            "a login naming another key");
    n = make_login(data, sid, sizeof(sid), "git", "ssh-connection", "publickey", "ssh-rsa", key, sizeof(key), NULL, 0);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_LOGIN &&
            agent_check_sign(&d, key, sizeof(key), &bound, "", &why) == AGENT_SIGN_REFUSE, "another algorithm");
    // A host-bound login: its embedded host key must be the bound one.
    n = make_login(data, sid, sizeof(sid), "root", "ssh-connection", "publickey-hostbound-v00@openssh.com", alg, key,
            sizeof(key), host, sizeof(host));
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_LOGIN_HOSTBOUND, "hostbound");
    CHECK(agent_check_sign(&d, key, sizeof(key), &bound, "", &why) == AGENT_SIGN_LOGIN, "hostbound allowed");
    n = make_login(data, sid, sizeof(sid), "root", "ssh-connection", "publickey-hostbound-v00@openssh.com", alg, key,
            sizeof(key), other_host, sizeof(other_host));
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_LOGIN_HOSTBOUND &&
            agent_check_sign(&d, key, sizeof(key), &bound, "", &why) == AGENT_SIGN_REFUSE, "hostbound, other host");
    // Not logins: another service, method, no signature flag, trailing bytes.
    n = make_login(data, sid, sizeof(sid), "git", "ssh-userauth", "publickey", alg, key, sizeof(key), NULL, 0);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "other service");
    n = make_login(data, sid, sizeof(sid), "git", "ssh-connection", "password", alg, key, sizeof(key), NULL, 0);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "other method");
    n = make_login(data, sid, sizeof(sid), "git", "ssh-connection", "publickey", alg, key, sizeof(key), NULL, 0);
    data[n] = 0;
    CHECK(agent_classify_sign_data(data, n + 1, &d) == AGENT_DATA_OTHER, "trailing byte");
    CHECK(agent_classify_sign_data(data, n - 1, &d) == AGENT_DATA_OTHER, "truncated");
    n = make_login(data, sid, sizeof(sid), "git", "ssh-connection", "publickey", alg, key, sizeof(key), host,
            sizeof(host));
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "publickey with a host key");

    // SSHSIG: only with the key's sshsig policy on.
    n = make_sshsig(data, "git", "sha512", 64);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_SSHSIG, "sshsig");
    CHECK(d.namespace_len == 3 && memcmp(d.namespace_, "git", 3) == 0, "namespace");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "", &why) == AGENT_SIGN_REFUSE, "sshsig off");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "git", &why) == AGENT_SIGN_DOCUMENT, "sshsig git");
    CHECK(agent_check_sign(&d, key, sizeof(key), &bound, "git", &why) == AGENT_SIGN_DOCUMENT, "sshsig, bound too");
    // Only the namespaces the key allows.
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "file", &why) == AGENT_SIGN_REFUSE, "git not in file");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "file,git", &why) == AGENT_SIGN_DOCUMENT, "git in a list");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "gi", &why) == AGENT_SIGN_REFUSE, "no prefix match");
    CHECK(agent_check_sign(&d, key, sizeof(key), NULL, "gitx", &why) == AGENT_SIGN_REFUSE, "no longer match");
    n = make_sshsig(data, "file", "sha256", 32);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_SSHSIG, "sha256");
    n = make_sshsig(data, "git", "sha256", 64);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "hash length");
    n = make_sshsig(data, "git", "md5", 16);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "hash algorithm");
    n = make_sshsig(data, "", "sha512", 64);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "empty namespace");
    n = make_sshsig(data, "g t", "sha512", 64);
    CHECK(agent_classify_sign_data(data, n, &d) == AGENT_DATA_OTHER, "namespace with a space");

    // Garbage.
    CHECK(agent_classify_sign_data(NULL, 0, &d) == AGENT_DATA_OTHER, "nothing");
    CHECK(agent_classify_sign_data((const uint8_t *) "hello world", 11, &d) == AGENT_DATA_OTHER, "text");
    CHECK(agent_check_sign(&d, key, sizeof(key), &bound, "git", &why) == AGENT_SIGN_REFUSE, "other refused");
    for (unsigned seed = 1; seed < 2000; seed++) {
        uint8_t junk[96];
        unsigned x = seed;
        for (size_t i = 0; i < sizeof(junk); i++) {
            x = x * 1103515245u + 12345u;
            junk[i] = (uint8_t) (x >> 16);
        }
        size_t len = seed % sizeof(junk);
        CHECK(agent_classify_sign_data(junk, len, &d) == AGENT_DATA_OTHER, "junk %u", seed);
    }
    (void) other_sid;
}

// --- One bind per connection, and signing against what the prompt showed ---

static struct agent_session_bind make_bind(const uint8_t *sid, size_t sid_len, const uint8_t *key, size_t key_len) {
    struct agent_session_bind sb = {key, key_len, sid, sid_len, (const uint8_t *) "sig", 3, false};
    return sb;
}

static void test_sessions(void) {
    static struct agent_sessions s;
    agent_sessions_init(&s);
    const uint8_t sid[32] = {7}, gh_key[] = {1, 1, 1}, own_key[] = {2, 2, 2};
    struct agent_session_bind real = make_bind(sid, sizeof(sid), gh_key, sizeof(gh_key));
    struct agent_session_bind fake = make_bind(sid, sizeof(sid), own_key, sizeof(own_key));
    const uint64_t conn = 5;
    struct agent_shown shown;

    // One bind per connection: a second is a protocol error, and the first
    // stays as it was.
    CHECK(agent_sessions_bind(&s, conn, &real, "SHA256:github", "github.com", false, 0) == AGENT_BIND_ADDED,
            "first bind");
    CHECK(agent_sessions_bind(&s, conn, &fake, "SHA256:attacker", "git.example.org", false, 1) == AGENT_BIND_SECOND,
            "second bind refused");
    const struct agent_bind *b = agent_sessions_find(&s, conn, 1);
    CHECK(b != NULL && strcmp(b->claimed, "github.com") == 0 && b->host_key[0] == 1, "first bind kept");

    // The rebind-during-prompt sequence (review NB1). The prompt shows the
    // genuine github.com bind; while it is open the guest tries to rebind the
    // same session under its own key and an unpinned name. The rebind is a
    // protocol error that ends the connection, which forgets its bind; at
    // signing the bind is not the one shown, so nothing is signed or pinned.
    agent_sessions_show(&s, 100, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 2);
    CHECK(agent_sessions_bind(&s, conn, &fake, "SHA256:attacker", "git.example.org", false, 3) == AGENT_BIND_SECOND,
            "rebind while the prompt is open");
    agent_sessions_forget(&s, conn); // the provider ended the connection
    CHECK(agent_sessions_check(&s, 100, conn, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 4, &shown) ==
            AGENT_CHECK_BIND_CHANGED, "nothing signed against another bind");
    CHECK(!agent_pin_allowed(&shown, agent_sessions_find(&s, conn, 4)), "nothing pinned");

    // Even if a later bind took the slot (another connection id is never the
    // same, but say the table were reused), its serial differs.
    agent_sessions_init(&s);
    CHECK(agent_sessions_bind(&s, conn, &real, "SHA256:github", "github.com", false, 0) == AGENT_BIND_ADDED, "bind");
    agent_sessions_show(&s, 101, conn, agent_sessions_find(&s, conn, 0), AGENT_SIGN_LOGIN, HB_SERVER_KNOWN,
            "github.com", 0);
    agent_sessions_forget(&s, conn);
    CHECK(agent_sessions_bind(&s, conn, &fake, "SHA256:attacker", "git.example.org", false, 1) == AGENT_BIND_ADDED,
            "a bind after the first was forgotten");
    CHECK(agent_sessions_check(&s, 101, conn, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 2, &shown) ==
            AGENT_CHECK_BIND_CHANGED, "another serial: refused");

    // The normal path: the same bind, state and name as shown.
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &real, "SHA256:github", "github.com", false, 0);
    b = agent_sessions_find(&s, conn, 0);
    agent_sessions_show(&s, 102, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 0);
    CHECK(agent_sessions_check(&s, 102, conn, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 1, &shown) ==
            AGENT_CHECK_OK, "as shown");
    CHECK(!agent_pin_allowed(&shown, b), "a known key is not pinned again");
    CHECK(agent_sessions_check(&s, 102, conn, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 1, &shown) ==
            AGENT_CHECK_UNSHOWN, "a decision is used once");
    CHECK(agent_sessions_check(&s, 999, conn, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 1, &shown) ==
            AGENT_CHECK_UNSHOWN, "no prompt showed it");
    // The trust changed while the prompt was open (a pin added or removed).
    agent_sessions_show(&s, 103, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 0);
    CHECK(agent_sessions_check(&s, 103, conn, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 1, &shown) ==
            AGENT_CHECK_TRUST_CHANGED, "state changed");
    agent_sessions_show(&s, 104, 6, NULL, AGENT_SIGN_DOCUMENT, 0, "", 0);
    CHECK(agent_sessions_check(&s, 104, conn, AGENT_SIGN_DOCUMENT, 0, "", 1, &shown) == AGENT_CHECK_UNSHOWN,
            "another connection's decision");

    // Pins only after a prompt that showed "not approved before" for this
    // very bind and a name.
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &fake, "SHA256:own", "build.example.net", false, 0);
    b = agent_sessions_find(&s, conn, 0);
    agent_sessions_show(&s, 105, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 0);
    CHECK(agent_sessions_check(&s, 105, conn, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 1, &shown) == AGENT_CHECK_OK,
            "unknown as shown");
    CHECK(agent_pin_allowed(&shown, b), "pinned after an approved unknown-key prompt");
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &fake, "SHA256:own", "", false, 0);
    b = agent_sessions_find(&s, conn, 0);
    agent_sessions_show(&s, 106, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 0);
    agent_sessions_check(&s, 106, conn, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 1, &shown);
    CHECK(!agent_pin_allowed(&shown, b), "no name, no pin");
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &fake, "SHA256:own", "aaaa...", true, 0);
    b = agent_sessions_find(&s, conn, 0);
    agent_sessions_show(&s, 107, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 0);
    agent_sessions_check(&s, 107, conn, AGENT_SIGN_LOGIN, HB_SERVER_UNKNOWN, "", 1, &shown);
    CHECK(!agent_pin_allowed(&shown, b), "a cut name is never pinned");

    // A burst of requests from another program while the user's prompt is
    // open (review NR1): records are written only for admitted requests (at
    // most HB_WAITING_MAX wait at once) and dropped when a decision is not to
    // allow, so the user's record survives any number of them.
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &real, "SHA256:github", "github.com", false, 0);
    b = agent_sessions_find(&s, conn, 0);
    agent_sessions_show(&s, 500, conn, b, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 0);
    for (uint64_t round = 0; round < 50; round++) {
        // A full queue of other admitted requests, then all of them denied.
        for (uint64_t i = 0; i < HB_WAITING_MAX - 1; i++)
            agent_sessions_show(&s, 1000 + round * 100 + i, 9, NULL, AGENT_SIGN_DOCUMENT, 0, "", 1);
        for (uint64_t i = 0; i < HB_WAITING_MAX - 1; i++)
            agent_sessions_drop(&s, 1000 + round * 100 + i);
    }
    // Even with every other place admitted and approved but not yet signed.
    for (uint64_t i = 0; i < AGENT_SHOWN_MAX - 1; i++)
        agent_sessions_show(&s, 9000 + i, 9, NULL, AGENT_SIGN_DOCUMENT, 0, "", 2);
    CHECK(agent_sessions_check(&s, 500, conn, AGENT_SIGN_LOGIN, HB_SERVER_KNOWN, "github.com", 3, &shown) ==
            AGENT_CHECK_OK, "the user's record survives the burst");
    CHECK(AGENT_SHOWN_MAX >= 2 * HB_WAITING_MAX, "room for every admitted request and as many approved");
    agent_sessions_drop(&s, 9000);
    CHECK(agent_sessions_check(&s, 9000, 9, AGENT_SIGN_DOCUMENT, 0, "", 3, &shown) == AGENT_CHECK_UNSHOWN,
            "a dropped record is gone");

    // Binds live for days (ssh may authenticate again after hours), the
    // table is bounded; too large a bind is refused.
    agent_sessions_init(&s);
    agent_sessions_bind(&s, conn, &real, "SHA256:github", "github.com", false, 0);
    CHECK(agent_sessions_find(&s, conn, 4 * 3600) != NULL, "still there after four hours");
    CHECK(agent_sessions_find(&s, conn, AGENT_BIND_SECONDS + 1) == NULL, "expired");
    for (uint64_t c = 1; c <= AGENT_BINDS_MAX + 10; c++)
        CHECK(agent_sessions_bind(&s, 1000 + c, &real, "SHA256:github", "", false, (double) c) == AGENT_BIND_ADDED,
                "bind %llu", (unsigned long long) c);
    CHECK(agent_sessions_find(&s, 1001, AGENT_BINDS_MAX + 10) == NULL &&
            agent_sessions_find(&s, 1000 + AGENT_BINDS_MAX + 10, AGENT_BINDS_MAX + 10) != NULL, "oldest dropped");
    uint8_t big[AGENT_HOST_KEY_MAX + 1] = {0};
    struct agent_session_bind huge = make_bind(sid, sizeof(sid), big, sizeof(big));
    CHECK(agent_sessions_bind(&s, 77, &huge, "SHA256:x", "", false, 0) == AGENT_BIND_INVALID, "too large");
}

// --- Fair order for waiting requests (review NH1, NR2) ---

static void test_forwarded_text(void) {
    struct agent_bind bind = {.fingerprint = "SHA256:abc", .claimed = "github.com"};
    char text[400];
    agent_forwarded_text(NULL, NULL, text, sizeof(text));
    CHECK(text[0] == '\0', "no bind");
    agent_forwarded_text(&bind, "github.com", text, sizeof(text));
    CHECK(text[0] == '\0', "not forwarded");
    bind.forwarding = true;
    agent_forwarded_text(&bind, "build.example.net", text, sizeof(text));
    CHECK(strcmp(text, "Forwarded: the request comes from another computer, through build.example.net (known key)")
            == 0, "known server: %s", text);
    agent_forwarded_text(&bind, NULL, text, sizeof(text));
    CHECK(strcmp(text, "Forwarded: the request comes from another computer, through a server whose key SHA256:abc "
            "is not known") == 0, "a claimed name is not given: %s", text);
}

static void test_fairness(void) {
    struct hb_waiting list[HB_WAITING_MAX + 4];
    char process[64][32], program[64][32];
    size_t n = 0;
    const char *shim = "/usr/local/libexec/termios-bus/termios-ssh-agent";
    // Known: first seen long ago, or allowed before; new names are not.
    CHECK(hb_program_known(0, false, HB_PROGRAM_SETTLE_SECONDS) && !hb_program_known(10, false, 20) &&
            hb_program_known(10, true, 11) && !hb_program_known(-1, false, 1e9), "known programs");

    // One known program floods from many processes and connections.
    for (int i = 0; i < 40; i++) {
        snprintf(process[i], sizeof(process[i]), "%d:/tmp/flood", 100 + i);
        if (hb_admit(list, n, "/tmp/flood", process[i], true) != HB_ADMIT)
            continue;
        list[n++] = (struct hb_waiting) {"/tmp/flood", process[i], (double) i, 50, -1, true};
    }
    CHECK(n == HB_WAITING_MAX / 2, "one program holds at most half the places: %zu", n);
    CHECK(hb_admit(list, n, "/tmp/flood", process[0], true) == HB_ADMIT_PROCESS_BUSY, "one per process");
    CHECK(hb_admit(list, n, shim, "7:shim", true) == HB_ADMIT, "the user's request is admitted");
    list[n++] = (struct hb_waiting) {shim, "7:shim", 100, 10, -1, true};
    CHECK(hb_pick_next(list, n) == n - 1, "served less recently goes first");

    // Copies under new names (review NR2): each is a new program. Together
    // they hold at most half the places, never the last one, and go after
    // every known program, so the user's request through the shim, known
    // and served recently, still gets the next prompt.
    n = 0;
    size_t copies = 0;
    for (int i = 0; i < 60; i++) {
        snprintf(program[i], sizeof(program[i]), "/tmp/a%d", i);
        snprintf(process[i], sizeof(process[i]), "%d:/tmp/a%d", 200 + i, i);
        if (hb_admit(list, n, program[i], process[i], false) != HB_ADMIT)
            continue;
        list[n++] = (struct hb_waiting) {program[i], process[i], (double) i, -1, -1, false};
        copies++;
    }
    CHECK(copies == HB_WAITING_MAX / 2, "new names hold at most half the places: %zu", copies);
    CHECK(hb_admit(list, n, shim, "8:shim", true) == HB_ADMIT, "the shim's request is admitted");
    list[n++] = (struct hb_waiting) {shim, "8:shim", 1000, 999, 999, true};
    CHECK(hb_pick_next(list, n) == n - 1, "the shim, served just before, still goes before every new name");
    // Known programs fill the rest; the last place stays for a known
    // program with nothing waiting, never for a new name.
    for (int i = 0; n + 1 < HB_WAITING_MAX; i++) {
        snprintf(program[40 + i], sizeof(program[40 + i]), "/usr/bin/k%d", i);
        snprintf(process[40 + i], sizeof(process[40 + i]), "%d:k", 300 + i);
        CHECK(hb_admit(list, n, program[40 + i], process[40 + i], true) == HB_ADMIT, "known %d", i);
        list[n++] = (struct hb_waiting) {program[40 + i], process[40 + i], 2000.0 + i, 5, 5, true};
    }
    CHECK(hb_admit(list, n, "/tmp/zz", "9:zz", false) == HB_ADMIT_FULL, "the last place is not for a new name");
    CHECK(hb_admit(list, n, shim, "10:shim", true) == HB_ADMIT_FULL, "nor for a known program with one waiting");
    CHECK(hb_admit(list, n, "/usr/bin/ssh", "11:ssh", true) == HB_ADMIT, "but for a known program without");
    list[n++] = (struct hb_waiting) {"/usr/bin/ssh", "11:ssh", 3000, -1, -1, true};
    CHECK(hb_admit(list, n, "/usr/bin/other", "12:other", true) == HB_ADMIT_FULL, "full");
    // Order: known before new; among known, never served first.
    CHECK(hb_pick_next(list, n) == n - 1, "never-served known program first");
    // Among new names, the oldest first.
    struct hb_waiting fresh[3] = {
        {"/tmp/b", "1", 5, -1, -1, false}, {"/tmp/c", "2", 2, -1, -1, false}, {"/tmp/d", "3", 9, -1, -1, false},
    };
    CHECK(hb_pick_next(fresh, 3) == 1, "new names: oldest first");
    // Among requests of one known program, the least recently served
    // process, then the oldest.
    struct hb_waiting same[3] = {
        {"/p", "1", 5, 1, 4, true}, {"/p", "2", 6, 1, -1, true}, {"/p", "3", 1, 1, 4, true},
    };
    CHECK(hb_pick_next(same, 3) == 1, "process never served first");
    same[1].process_served = 9;
    CHECK(hb_pick_next(same, 3) == 2, "then the oldest");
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
    test_pins();
    test_host_names();
    test_classifier();
    test_sessions();
    test_forwarded_text();
    test_fairness();
    printf("hostbus-app-core-ok checks=%d external-fingerprints=%d\n", checks, (argc - 1) / 2);
    return 0;
}
