// Platform-free parts of the app's host-bus integration. See HostBusCore.h.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "GuestPolicyCore.h"
#include "HostBusCore.h"

// --- Policy table ---

// Every service and method the app offers. Anything not listed is denied.
// Reading or replacing the clipboard is termios clipboard's job (the same
// capabilities, with images and the terminal-safe output); the bus adds only
// change notices, under clipboard.read with a standing grant.
static const struct hb_rule rules[] = {
    {"clipboard", "changes", "clipboard.read", HB_RULE_STANDING, "be told whenever the clipboard changes"},
    {"ssh-agent", "request-identities", "ssh.sign", HB_RULE_ENABLED, "list your SSH public keys"},
    {"ssh-agent", "session-bind", "ssh.sign", HB_RULE_ENABLED, "name the server an SSH login is for"},
    {"ssh-agent", "message", "ssh.sign", HB_RULE_ENABLED, "send other SSH agent messages (all refused)"},
    {"ssh-agent", "sign", "ssh.sign", HB_RULE_ASK, "sign in with one of your SSH keys"},
};

static const struct {
    const char *service, *plain;
} services[] = {
    {"clipboard", "the clipboard"},
    {"ssh-agent", "your SSH keys (kept in the Secure Enclave)"},
};

const struct hb_rule *hb_policy_rule(const char *service, const char *method, const char *request) {
    if (service == NULL || method == NULL)
        return NULL;
    char key[160];
    if (request != NULL)
        snprintf(key, sizeof(key), "%s/%s", method, request);
    else
        snprintf(key, sizeof(key), "%s", method);
    for (size_t i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
        if (strcmp(rules[i].service, service) == 0 && strcmp(rules[i].method, key) == 0)
            return &rules[i];
    }
    return NULL;
}

enum hb_step hb_policy_step(const struct hb_rule *rule, int level) {
    if (rule == NULL || level <= GUEST_LEVEL_OFF)
        return HB_STEP_DENY;
    switch (rule->kind) {
        case HB_RULE_ENABLED: return HB_STEP_ALLOW;
        case HB_RULE_ASK: return HB_STEP_BROKER;
        // At ask, nothing is ever a standing grant.
        case HB_RULE_STANDING: return level == GUEST_LEVEL_ASK ? HB_STEP_DENY : HB_STEP_BROKER;
    }
    return HB_STEP_DENY;
}

bool hb_program_known(double first_seen, bool allowed_before, double now) {
    return allowed_before || (first_seen >= 0 && now - first_seen >= HB_PROGRAM_SETTLE_SECONDS);
}

enum hb_admit hb_admit(const struct hb_waiting *list, size_t n, const char *program, const char *process,
        bool known) {
    size_t mine = 0, fresh = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i].process, process) == 0)
            return HB_ADMIT_PROCESS_BUSY;
        mine += strcmp(list[i].program, program) == 0;
        fresh += !list[i].known;
    }
    if (n >= HB_WAITING_MAX || mine >= HB_WAITING_MAX / 2)
        return HB_ADMIT_FULL;
    // The last place is for a known program with nothing waiting.
    if (n + 1 >= HB_WAITING_MAX && (!known || mine > 0))
        return HB_ADMIT_FULL;
    if (!known && fresh >= HB_WAITING_MAX / 2)
        return HB_ADMIT_FULL;
    return HB_ADMIT;
}

static double served(double when) {
    return when < 0 ? -1e300 : when;
}

// Whether a goes before b.
static bool before(const struct hb_waiting *a, const struct hb_waiting *b) {
    if (a->known != b->known)
        return a->known;
    if (!a->known)
        return a->enqueued < b->enqueued;
    double pa = served(a->program_served), pb = served(b->program_served);
    if (pa != pb)
        return pa < pb;
    double qa = served(a->process_served), qb = served(b->process_served);
    if (qa != qb)
        return qa < qb;
    return a->enqueued < b->enqueued;
}

size_t hb_pick_next(const struct hb_waiting *list, size_t n) {
    size_t best = 0;
    for (size_t i = 1; i < n; i++) {
        if (before(&list[i], &list[best]))
            best = i;
    }
    return best;
}

const char *hb_service_plain(const char *service) {
    for (size_t i = 0; service != NULL && i < sizeof(services) / sizeof(services[0]); i++) {
        if (strcmp(services[i].service, service) == 0)
            return services[i].plain;
    }
    return NULL;
}

// --- SHA-256 (FIPS 180-4) ---

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t) p[4 * i] << 24 | (uint32_t) p[4 * i + 1] << 16 | (uint32_t) p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void hb_sha256(const void *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const uint8_t *p = data;
    size_t left = len;
    while (left >= 64) {
        sha256_block(h, p);
        p += 64;
        left -= 64;
    }
    uint8_t tail[128] = {0};
    memcpy(tail, p, left);
    tail[left] = 0x80;
    size_t tail_len = left + 9 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t) len * 8;
    for (int i = 0; i < 8; i++)
        tail[tail_len - 1 - i] = (uint8_t) (bits >> (8 * i));
    sha256_block(h, tail);
    if (tail_len == 128)
        sha256_block(h, tail + 64);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t) (h[i] >> 24);
        out[4 * i + 1] = (uint8_t) (h[i] >> 16);
        out[4 * i + 2] = (uint8_t) (h[i] >> 8);
        out[4 * i + 3] = (uint8_t) h[i];
    }
}

size_t hb_base64(const uint8_t *in, size_t len, char *out, size_t cap, bool pad) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = (len + 2) / 3 * 4;
    if (need + 1 > cap)
        return 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t) in[i] << 16;
        if (i + 1 < len)
            v |= (uint32_t) in[i + 1] << 8;
        if (i + 2 < len)
            v |= in[i + 2];
        out[o++] = alphabet[(v >> 18) & 63];
        out[o++] = alphabet[(v >> 12) & 63];
        if (i + 1 < len)
            out[o++] = alphabet[(v >> 6) & 63];
        else if (pad)
            out[o++] = '=';
        if (i + 2 < len)
            out[o++] = alphabet[v & 63];
        else if (pad)
            out[o++] = '=';
    }
    out[o] = 0;
    return o;
}

void hb_fingerprint(const uint8_t *blob, size_t len, char out[HB_FINGERPRINT_SIZE]) {
    uint8_t digest[32];
    hb_sha256(blob, len, digest);
    memcpy(out, "SHA256:", 7);
    hb_base64(digest, sizeof(digest), out + 7, HB_FINGERPRINT_SIZE - 7, false);
}

// --- SSH keys and signatures ---

static size_t put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24); p[1] = (uint8_t) (v >> 16); p[2] = (uint8_t) (v >> 8); p[3] = (uint8_t) v;
    return 4;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

static size_t put_string(uint8_t *out, const void *data, size_t len) {
    put32(out, (uint32_t) len);
    if (len)
        memcpy(out + 4, data, len);
    return 4 + len;
}

struct reader {
    const uint8_t *p;
    size_t left;
};

static int read_string(struct reader *r, const uint8_t **data, size_t *len) {
    if (r->left < 4)
        return -1;
    uint32_t n = get32(r->p);
    if (n > r->left - 4)
        return -1;
    *data = r->p + 4;
    *len = n;
    r->p += 4 + n;
    r->left -= 4 + n;
    return 0;
}

static int read_name(struct reader *r, char *out, size_t cap) {
    const uint8_t *s;
    size_t n;
    if (read_string(r, &s, &n) < 0 || n == 0 || n >= cap)
        return -1;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < 0x21 || s[i] > 0x7e)
            return -1;
    }
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

size_t hb_p256_blob(const uint8_t *point, size_t point_len, uint8_t out[HB_P256_BLOB_SIZE]) {
    if (point_len != 65 || point[0] != 0x04)
        return 0;
    size_t o = put_string(out, "ecdsa-sha2-nistp256", 19);
    o += put_string(out + o, "nistp256", 8);
    o += put_string(out + o, point, 65);
    return o; // 4+19 + 4+8 + 4+65 = 104
}

// Reads a DER length at *p (definite form, at most 2 length bytes).
static int der_length(const uint8_t **p, const uint8_t *end, size_t *len) {
    if (*p >= end)
        return -1;
    uint8_t b = *(*p)++;
    if (b < 0x80) {
        *len = b;
        return 0;
    }
    int n = b & 0x7f;
    if (n == 0 || n > 2 || end - *p < n)
        return -1;
    size_t v = 0;
    for (int i = 0; i < n; i++)
        v = v << 8 | *(*p)++;
    if (v < 0x80)
        return -1; // not minimal
    *len = v;
    return 0;
}

static int der_integer(const uint8_t **p, const uint8_t *end, const uint8_t **value, size_t *len) {
    if (*p >= end || *(*p)++ != 0x02)
        return -1;
    if (der_length(p, end, len) < 0 || *len == 0 || (size_t) (end - *p) < *len)
        return -1;
    *value = *p;
    *p += *len;
    if ((*value)[0] & 0x80)
        return -1; // negative: never an ECDSA r or s
    return 0;
}

static size_t put_mpint(uint8_t *out, const uint8_t *be, size_t len) {
    while (len > 0 && be[0] == 0) {
        be++;
        len--;
    }
    size_t pad = len > 0 && (be[0] & 0x80) ? 1 : 0;
    put32(out, (uint32_t) (len + pad));
    out[4] = 0;
    if (len)
        memcpy(out + 4 + pad, be, len);
    return 4 + pad + len;
}

int hb_ecdsa_der_to_ssh(const uint8_t *der, size_t der_len, const char *algorithm,
        uint8_t *out, size_t cap, size_t *out_len) {
    const uint8_t *p = der, *end = der + der_len, *r, *s;
    size_t seq_len, r_len, s_len;
    if (der_len < 2 || *p++ != 0x30 || der_length(&p, end, &seq_len) < 0 || (size_t) (end - p) != seq_len)
        return -1;
    if (der_integer(&p, end, &r, &r_len) < 0 || der_integer(&p, end, &s, &s_len) < 0 || p != end)
        return -1;
    if (r_len > 67 || s_len > 67)
        return -1; // larger than P-521 allows
    size_t alg_len = strlen(algorithm);
    uint8_t inner[2 * (4 + 68)];
    size_t il = put_mpint(inner, r, r_len);
    il += put_mpint(inner + il, s, s_len);
    if (4 + alg_len + 4 + il > cap)
        return -1;
    size_t o = put_string(out, algorithm, alg_len);
    o += put_string(out + o, inner, il);
    *out_len = o;
    return 0;
}

static size_t der_put_integer(uint8_t *out, const uint8_t *be, size_t len) {
    while (len > 1 && be[0] == 0) {
        be++;
        len--;
    }
    size_t pad = (be[0] & 0x80) ? 1 : 0;
    out[0] = 0x02;
    out[1] = (uint8_t) (len + pad);
    out[2] = 0;
    memcpy(out + 2 + pad, be, len);
    return 2 + pad + len;
}

int hb_ecdsa_ssh_to_der(const uint8_t *inner, size_t inner_len, uint8_t *der, size_t cap, size_t *der_len) {
    struct reader rd = {inner, inner_len};
    const uint8_t *r, *s;
    size_t r_len, s_len;
    if (read_string(&rd, &r, &r_len) < 0 || read_string(&rd, &s, &s_len) < 0 || rd.left != 0)
        return -1;
    if (r_len == 0 || s_len == 0 || r_len > 67 || s_len > 67 || (r[0] & 0x80) || (s[0] & 0x80))
        return -1;
    uint8_t body[2 * (3 + 67)];
    size_t bl = der_put_integer(body, r, r_len);
    bl += der_put_integer(body + bl, s, s_len);
    size_t header = bl < 0x80 ? 2 : 3;
    if (header + bl > cap)
        return -1;
    der[0] = 0x30;
    if (bl < 0x80) {
        der[1] = (uint8_t) bl;
    } else {
        der[1] = 0x81;
        der[2] = (uint8_t) bl;
    }
    memcpy(der + header, body, bl);
    *der_len = header + bl;
    return 0;
}

int hb_ssh_parse_pubkey(const uint8_t *blob, size_t len, struct hb_ssh_pubkey *out) {
    memset(out, 0, sizeof(*out));
    struct reader r = {blob, len};
    if (read_name(&r, out->type, sizeof(out->type)) < 0)
        return -1;
    if (strcmp(out->type, "ssh-ed25519") == 0) {
        if (read_string(&r, &out->a, &out->a_len) < 0 || out->a_len != 32 || r.left != 0)
            return -1;
        return 0;
    }
    if (strncmp(out->type, "ecdsa-sha2-", 11) == 0) {
        if (read_name(&r, out->curve, sizeof(out->curve)) < 0 || strcmp(out->type + 11, out->curve) != 0)
            return -1;
        if (read_string(&r, &out->a, &out->a_len) < 0 || out->a_len < 65 || out->a[0] != 0x04 || r.left != 0)
            return -1;
        return 0;
    }
    if (strcmp(out->type, "ssh-rsa") == 0) {
        if (read_string(&r, &out->a, &out->a_len) < 0 || read_string(&r, &out->b, &out->b_len) < 0 ||
                out->a_len == 0 || out->b_len == 0 || r.left != 0)
            return -1;
        return 0;
    }
    return -1;
}

static size_t der_header(uint8_t *out, uint8_t tag, size_t len) {
    out[0] = tag;
    if (len < 0x80) {
        out[1] = (uint8_t) len;
        return 2;
    }
    if (len < 0x100) {
        out[1] = 0x81;
        out[2] = (uint8_t) len;
        return 3;
    }
    out[1] = 0x82;
    out[2] = (uint8_t) (len >> 8);
    out[3] = (uint8_t) len;
    return 4;
}

static size_t der_unsigned_size(const uint8_t *be, size_t len, size_t *strip, size_t *pad) {
    *strip = 0;
    while (*strip + 1 < len && be[*strip] == 0)
        (*strip)++;
    *pad = (be[*strip] & 0x80) ? 1 : 0;
    size_t body = len - *strip + *pad;
    return (body < 0x80 ? 2 : body < 0x100 ? 3 : 4) + body;
}

static size_t der_put_unsigned(uint8_t *out, const uint8_t *be, size_t len) {
    size_t strip, pad;
    der_unsigned_size(be, len, &strip, &pad);
    size_t body = len - strip + pad;
    size_t o = der_header(out, 0x02, body);
    if (pad)
        out[o++] = 0;
    memcpy(out + o, be + strip, len - strip);
    return o + len - strip;
}

int hb_rsa_public_der(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
        uint8_t *out, size_t cap, size_t *out_len) {
    if (n_len == 0 || e_len == 0 || n_len > 2048 || e_len > 64)
        return -1;
    size_t strip, pad;
    size_t body = der_unsigned_size(n, n_len, &strip, &pad) + der_unsigned_size(e, e_len, &strip, &pad);
    if (body > 0xffff)
        return -1;
    size_t header = body < 0x80 ? 2 : body < 0x100 ? 3 : 4;
    if (header + body > cap)
        return -1;
    size_t o = der_header(out, 0x30, body);
    o += der_put_unsigned(out + o, n, n_len);
    o += der_put_unsigned(out + o, e, e_len);
    *out_len = o;
    return 0;
}

int hb_ssh_parse_signature(const uint8_t *blob, size_t len, char *algorithm, size_t cap,
        const uint8_t **sig, size_t *sig_len) {
    struct reader r = {blob, len};
    if (read_name(&r, algorithm, cap) < 0 || read_string(&r, sig, sig_len) < 0 || r.left != 0)
        return -1;
    return 0;
}

// --- Keys and their signing policy ---

bool hb_key_name_valid(const char *name) {
    size_t n = name != NULL ? strlen(name) : 0;
    if (n == 0 || n > 32 || name[0] == '.' || name[0] == '-')
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool namespace_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '@' || c == '-';
}

// Validates a comma-separated list into out ("" when text is "").
static int namespaces_parse(const char *text, char *out, size_t cap) {
    char list[HB_NAMESPACE_LIST_SIZE] = "";
    size_t count = 0, used = 0;
    const char *p = text;
    while (*p != '\0') {
        size_t n = strcspn(p, ",");
        if (n == 0 || n > HB_NAMESPACE_MAX || ++count > HB_NAMESPACES_MAX)
            return -1;
        for (size_t i = 0; i < n; i++) {
            if (!namespace_char(p[i]))
                return -1;
        }
        if (hb_namespace_allowed(list, (const uint8_t *) p, n))
            return -1; // repeated
        if (used > 0)
            list[used++] = ',';
        memcpy(list + used, p, n);
        used += n;
        list[used] = '\0';
        p += n;
        if (*p == ',' && *++p == '\0')
            return -1; // trailing comma
    }
    if (used + 1 > cap)
        return -1;
    memcpy(out, list, used + 1);
    return 0;
}

int hb_key_policy_parse(const char *text, struct hb_key_policy *out) {
    if (text == NULL || strncmp(text, "sshsig:", 7) != 0)
        return -1;
    const char *rest = text + 7;
    if (strcmp(rest, "off") == 0) {
        out->namespaces[0] = '\0';
        return 0;
    }
    if (rest[0] == '\0' || strcmp(rest, "on") == 0)
        return -1;
    return namespaces_parse(rest, out->namespaces, sizeof(out->namespaces));
}

void hb_key_policy_format(const struct hb_key_policy *policy, char *out, size_t cap) {
    snprintf(out, cap, "sshsig:%s", policy->namespaces[0] != '\0' ? policy->namespaces : "off");
}

void hb_key_policy_stored(const char *policy_text, int sshsig_flag, const char *namespaces_text,
        struct hb_key_policy *out) {
    // Older settings kept "ask" or "window:N" under "policy"; a window is
    // read as none, and nothing else in that text grants anything.
    (void) policy_text;
    out->namespaces[0] = '\0';
    if (namespaces_text != NULL && namespaces_parse(namespaces_text, out->namespaces, sizeof(out->namespaces)) == 0)
        return;
    out->namespaces[0] = '\0';
    if (sshsig_flag == 1)
        snprintf(out->namespaces, sizeof(out->namespaces), "git");
}

bool hb_namespace_allowed(const char *list, const uint8_t *name, size_t len) {
    if (list == NULL || name == NULL || len == 0)
        return false;
    for (const char *p = list; *p != '\0';) {
        size_t n = strcspn(p, ",");
        if (n == len && memcmp(p, name, len) == 0)
            return true;
        p += n;
        if (*p == ',')
            p++;
    }
    return false;
}

// --- Host key pins ---

// The SSH host key fingerprints the git hosts publish, copied from their own
// pages (fetched over HTTPS on 2026-12-02):
//   https://docs.github.com/en/authentication/keeping-your-account-and-data-secure/githubs-ssh-key-fingerprints
//   https://docs.gitlab.com/user/gitlab_com/ (SSH host keys fingerprints)
//   https://support.atlassian.com/bitbucket-cloud/docs/configure-ssh-and-two-step-verification/
// GitHub's DSA key is left out: OpenSSH no longer accepts DSA host keys.
static const struct hb_pin builtin_pins[] = {
    {"github.com", "SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU", NULL},   // Ed25519
    {"github.com", "SHA256:p2QAMXNIC1TJYWeIOttrVc98/R1BUFWu3/LiyKgUfQM", NULL},   // ECDSA
    {"github.com", "SHA256:uNiVztksCsDhcc0u9e8BujQXVUpKZIDTMczCvj3tD2s", NULL},   // RSA
    {"gitlab.com", "SHA256:eUXGGm1YGsMAS7vkcx6JOJdOGHPem5gQp4taiCfCLB8", NULL},   // Ed25519
    {"gitlab.com", "SHA256:HbW3g8zUjNSksFbqTiUWPWg2Bq1x8xdGUrliXFzSnUw", NULL},   // ECDSA
    {"gitlab.com", "SHA256:ROQFvPThGrW4RuWLoL9tq9I9zJ42fK4XywyRtbOz/EQ", NULL},   // RSA
    {"bitbucket.org", "SHA256:ybgmFkzwOSotHTHLJgHO0QN8L0xErw6vd0VhFA9m3SM", NULL}, // Ed25519
    {"bitbucket.org", "SHA256:FC73VB6C4OQLSCrjEayhMp9UMxS97caD/Yyi2bhW/J0", NULL}, // ECDSA
    {"bitbucket.org", "SHA256:46OSHA1Rmj8E8ERTC6xkNcmGOw9oFxYr0WF6zWW8l1E", NULL}, // RSA
    {"ssh.bitbucket.org", "SHA256:ybgmFkzwOSotHTHLJgHO0QN8L0xErw6vd0VhFA9m3SM", NULL},
    {"ssh.bitbucket.org", "SHA256:FC73VB6C4OQLSCrjEayhMp9UMxS97caD/Yyi2bhW/J0", NULL},
    {"ssh.bitbucket.org", "SHA256:46OSHA1Rmj8E8ERTC6xkNcmGOw9oFxYr0WF6zWW8l1E", NULL},
};

const struct hb_pin *hb_builtin_pins(size_t *count) {
    *count = sizeof(builtin_pins) / sizeof(builtin_pins[0]);
    return builtin_pins;
}

bool hb_fingerprint_valid(const char *text) {
    if (text == NULL || strncmp(text, "SHA256:", 7) != 0 || strlen(text) != 7 + 43)
        return false;
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (const char *p = text + 7; *p != '\0'; p++) {
        if (strchr(alphabet, *p) == NULL)
            return false;
    }
    // 43 characters carry 258 bits: the last one holds 4 bits of the
    // 32-byte digest and 2 zero bits.
    return (strchr(alphabet, text[7 + 42]) - alphabet) % 4 == 0;
}

static bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ||
        c == ':' || c == '[' || c == ']';
}

int hb_host_name_clean(const char *in, size_t len, char *out, size_t cap) {
    if (cap == 0)
        return -1;
    out[0] = '\0';
    if (in == NULL || len == 0)
        return 0;
    if (cap < 8)
        return -1;
    size_t keep = len < HB_HOST_NAME_MAX ? len : HB_HOST_NAME_MAX;
    if (keep > cap - 4)
        keep = cap - 4;
    for (size_t i = 0; i < len; i++) {
        char c = in[i] >= 'A' && in[i] <= 'Z' ? (char) (in[i] - 'A' + 'a') : in[i];
        if (!name_char(c)) {
            out[0] = '\0';
            return -1;
        }
        if (i < keep)
            out[i] = c;
    }
    if (keep < len) {
        memcpy(out + keep, "...", 4);
        return 1;
    }
    out[keep] = '\0';
    return 0;
}

static const struct hb_pin *find_pin(const struct hb_pin *pins, size_t n, const char *name, const char *fp) {
    for (size_t i = 0; i < n; i++) {
        if ((name == NULL || strcmp(pins[i].name, name) == 0) && (fp == NULL || strcmp(pins[i].fingerprint, fp) == 0))
            return &pins[i];
    }
    return NULL;
}

enum hb_server_state hb_server_state(const struct hb_pin *user, size_t n_user, const char *claimed,
        const char *fingerprint, const struct hb_pin **found) {
    size_t n_builtin;
    const struct hb_pin *builtin = hb_builtin_pins(&n_builtin);
    *found = NULL;
    bool named = claimed != NULL && claimed[0] != '\0';
    // The key is pinned: prefer the name the program gave, if it is one of
    // the key's names; otherwise the key's own (first) name.
    const struct hb_pin *pin = named ? find_pin(builtin, n_builtin, claimed, fingerprint) : NULL;
    if (pin == NULL && named)
        pin = find_pin(user, n_user, claimed, fingerprint);
    if (pin == NULL)
        pin = find_pin(builtin, n_builtin, NULL, fingerprint);
    if (pin == NULL)
        pin = find_pin(user, n_user, NULL, fingerprint);
    if (pin != NULL) {
        *found = pin;
        return HB_SERVER_KNOWN;
    }
    // The name is pinned to other keys: what an impersonation looks like.
    if (named && (find_pin(builtin, n_builtin, claimed, NULL) || find_pin(user, n_user, claimed, NULL)))
        return HB_SERVER_MISMATCH;
    return HB_SERVER_UNKNOWN;
}
