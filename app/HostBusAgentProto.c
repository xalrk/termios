// SSH agent protocol subset that OpenSSH needs (request identities, sign
// request with flags, session-bind, failure): parsing and building only.
// Crypto-free and platform-free; see HostBusAgentProto.h.
#include <stdio.h>
#include <string.h>
#include "HostBusAgentProto.h"
#include "HostBusCore.h"

static uint32_t get32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

size_t ssh_put_u32(uint8_t *out, uint32_t v) {
    out[0] = (uint8_t) (v >> 24); out[1] = (uint8_t) (v >> 16);
    out[2] = (uint8_t) (v >> 8); out[3] = (uint8_t) v;
    return 4;
}

size_t ssh_put_string(uint8_t *out, const void *data, size_t len) {
    ssh_put_u32(out, (uint32_t) len);
    if (len)
        memcpy(out + 4, data, len);
    return 4 + len;
}

size_t ssh_put_mpint(uint8_t *out, const uint8_t *be, size_t len) {
    while (len > 0 && be[0] == 0) {
        be++;
        len--;
    }
    size_t pad = len > 0 && (be[0] & 0x80) ? 1 : 0;
    ssh_put_u32(out, (uint32_t) (len + pad));
    out[4] = 0;
    if (len)
        memcpy(out + 4 + pad, be, len);
    return 4 + pad + len;
}

int ssh_read_u32(struct ssh_reader *r, uint32_t *v) {
    if (r->left < 4)
        return -1;
    *v = get32(r->p);
    r->p += 4;
    r->left -= 4;
    return 0;
}

int ssh_read_string(struct ssh_reader *r, const uint8_t **data, size_t *len) {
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

int ssh_read_bool(struct ssh_reader *r, bool *v) {
    if (r->left < 1)
        return -1;
    *v = r->p[0] != 0;
    r->p++;
    r->left--;
    return 0;
}

size_t agent_failure(uint8_t *out) {
    out[0] = AGENT_FAILURE;
    return 1;
}

size_t agent_success(uint8_t *out) {
    out[0] = AGENT_SUCCESS;
    return 1;
}

int agent_parse_sign(const uint8_t *msg, size_t len, const uint8_t **blob, size_t *blob_len,
        const uint8_t **data, size_t *data_len, uint32_t *flags) {
    if (len < 1 || msg[0] != AGENTC_SIGN_REQUEST)
        return -1;
    struct ssh_reader r = {msg + 1, len - 1};
    if (ssh_read_string(&r, blob, blob_len) < 0 || ssh_read_string(&r, data, data_len) < 0 ||
            ssh_read_u32(&r, flags) < 0)
        return -1;
    return 0;
}

#define SESSION_BIND "session-bind@openssh.com"

int agent_parse_session_bind(const uint8_t *msg, size_t len, struct agent_session_bind *out) {
    if (len < 1 || msg[0] != AGENTC_EXTENSION)
        return -1;
    struct ssh_reader r = {msg + 1, len - 1};
    const uint8_t *name;
    size_t name_len;
    if (ssh_read_string(&r, &name, &name_len) < 0 || name_len != strlen(SESSION_BIND) ||
            memcmp(name, SESSION_BIND, name_len) != 0)
        return -1;
    if (ssh_read_string(&r, &out->host_key, &out->host_key_len) < 0 ||
            ssh_read_string(&r, &out->session_id, &out->session_id_len) < 0 ||
            ssh_read_string(&r, &out->signature, &out->signature_len) < 0 ||
            ssh_read_bool(&r, &out->forwarding) < 0 || r.left != 0)
        return -1;
    if (out->host_key_len == 0 || out->session_id_len == 0 || out->signature_len == 0)
        return -1;
    return 0;
}

bool agent_sign_data_in_session(const uint8_t *data, size_t data_len, const uint8_t *session_id,
        size_t session_id_len) {
    struct ssh_reader r = {data, data_len};
    const uint8_t *sid;
    size_t sid_len;
    if (session_id_len == 0 || ssh_read_string(&r, &sid, &sid_len) < 0)
        return false;
    return sid_len == session_id_len && memcmp(sid, session_id, sid_len) == 0;
}

static bool equals(const uint8_t *a, size_t a_len, const char *b) {
    return a_len == strlen(b) && memcmp(a, b, a_len) == 0;
}

#define SSH_MSG_USERAUTH_REQUEST 50
#define SSHSIG_MAGIC "SSHSIG"

static enum agent_data_kind classify_login(const uint8_t *data, size_t len, struct agent_sign_data *out) {
    struct ssh_reader r = {data, len};
    const uint8_t *service, *method;
    size_t service_len, method_len;
    bool has_signature;
    if (ssh_read_string(&r, &out->session_id, &out->session_id_len) < 0 || out->session_id_len == 0 ||
            r.left < 1 || r.p[0] != SSH_MSG_USERAUTH_REQUEST)
        return AGENT_DATA_OTHER;
    r.p++;
    r.left--;
    if (ssh_read_string(&r, &out->user, &out->user_len) < 0 ||
            ssh_read_string(&r, &service, &service_len) < 0 ||
            ssh_read_string(&r, &method, &method_len) < 0 || ssh_read_bool(&r, &has_signature) < 0 ||
            !has_signature || ssh_read_string(&r, &out->algorithm, &out->algorithm_len) < 0 ||
            ssh_read_string(&r, &out->key, &out->key_len) < 0 || !equals(service, service_len, "ssh-connection"))
        return AGENT_DATA_OTHER;
    if (equals(method, method_len, "publickey") && r.left == 0)
        return AGENT_DATA_LOGIN;
    if (equals(method, method_len, "publickey-hostbound-v00@openssh.com") &&
            ssh_read_string(&r, &out->host_key, &out->host_key_len) == 0 && out->host_key_len > 0 && r.left == 0)
        return AGENT_DATA_LOGIN_HOSTBOUND;
    return AGENT_DATA_OTHER;
}

static enum agent_data_kind classify_sshsig(const uint8_t *data, size_t len, struct agent_sign_data *out) {
    size_t magic = strlen(SSHSIG_MAGIC);
    if (len < magic || memcmp(data, SSHSIG_MAGIC, magic) != 0)
        return AGENT_DATA_OTHER;
    struct ssh_reader r = {data + magic, len - magic};
    const uint8_t *reserved, *hash;
    size_t reserved_len, hash_len;
    if (ssh_read_string(&r, &out->namespace_, &out->namespace_len) < 0 || out->namespace_len == 0 ||
            ssh_read_string(&r, &reserved, &reserved_len) < 0 ||
            ssh_read_string(&r, &out->hash_algorithm, &out->hash_algorithm_len) < 0 ||
            ssh_read_string(&r, &hash, &hash_len) < 0 || r.left != 0)
        return AGENT_DATA_OTHER;
    if (!((equals(out->hash_algorithm, out->hash_algorithm_len, "sha256") && hash_len == 32) ||
            (equals(out->hash_algorithm, out->hash_algorithm_len, "sha512") && hash_len == 64)))
        return AGENT_DATA_OTHER;
    for (size_t i = 0; i < out->namespace_len; i++) {
        if (out->namespace_[i] < 0x21 || out->namespace_[i] > 0x7e)
            return AGENT_DATA_OTHER;
    }
    return AGENT_DATA_SSHSIG;
}

enum agent_data_kind agent_classify_sign_data(const uint8_t *data, size_t len, struct agent_sign_data *out) {
    memset(out, 0, sizeof(*out));
    if (data == NULL || len == 0)
        return out->kind = AGENT_DATA_OTHER;
    struct agent_sign_data login = {0}, sig = {0};
    enum agent_data_kind kind = classify_login(data, len, &login);
    if (kind != AGENT_DATA_OTHER) {
        *out = login;
        return out->kind = kind;
    }
    if (classify_sshsig(data, len, &sig) == AGENT_DATA_SSHSIG) {
        *out = sig;
        return out->kind = AGENT_DATA_SSHSIG;
    }
    return out->kind = AGENT_DATA_OTHER;
}

enum agent_sign_verdict agent_check_sign(const struct agent_sign_data *data, const uint8_t *signing_key,
        size_t signing_key_len, const struct agent_bound_session *bound, const char *namespaces, const char **why) {
    switch (data->kind) {
        case AGENT_DATA_LOGIN:
        case AGENT_DATA_LOGIN_HOSTBOUND:
            if (bound == NULL || bound->session_id_len == 0) {
                *why = "a login without a session-bind from ssh";
                return AGENT_SIGN_REFUSE;
            }
            if (data->session_id_len != bound->session_id_len ||
                    memcmp(data->session_id, bound->session_id, data->session_id_len) != 0) {
                *why = "a login to another session than the bound one";
                return AGENT_SIGN_REFUSE;
            }
            if (data->kind == AGENT_DATA_LOGIN_HOSTBOUND && (data->host_key_len != bound->host_key_len ||
                    memcmp(data->host_key, bound->host_key, data->host_key_len) != 0)) {
                *why = "a host-bound login naming another host key than the bound one";
                return AGENT_SIGN_REFUSE;
            }
            if (data->key_len != signing_key_len || memcmp(data->key, signing_key, signing_key_len) != 0 ||
                    !equals(data->algorithm, data->algorithm_len, "ecdsa-sha2-nistp256")) {
                *why = "a login for another key or algorithm";
                return AGENT_SIGN_REFUSE;
            }
            return AGENT_SIGN_LOGIN;
        case AGENT_DATA_SSHSIG:
            if (namespaces == NULL || namespaces[0] == '\0') {
                *why = "document signing (SSHSIG) is off for this key";
                return AGENT_SIGN_REFUSE;
            }
            if (!hb_namespace_allowed(namespaces, data->namespace_, data->namespace_len)) {
                *why = "document signing in a namespace this key does not allow";
                return AGENT_SIGN_REFUSE;
            }
            return AGENT_SIGN_DOCUMENT;
        case AGENT_DATA_OTHER:
            break;
    }
    *why = "neither an SSH login nor an SSHSIG document";
    return AGENT_SIGN_REFUSE;
}

// --- Session-binds and what a prompt showed ---

void agent_sessions_init(struct agent_sessions *s) {
    memset(s, 0, sizeof(*s));
    s->next_serial = 1;
}

static struct agent_bind *bind_slot(struct agent_sessions *s, uint64_t conn, double now) {
    for (size_t i = 0; i < AGENT_BINDS_MAX; i++) {
        struct agent_bind *b = &s->binds[i];
        if (b->conn != 0 && now - b->created > AGENT_BIND_SECONDS)
            b->conn = 0;
        if (b->conn == conn && conn != 0)
            return b;
    }
    return NULL;
}

enum agent_bind_result agent_sessions_bind(struct agent_sessions *s, uint64_t conn,
        const struct agent_session_bind *sb, const char *fingerprint, const char *claimed, bool claimed_cut,
        double now) {
    if (conn == 0 || sb->session_id_len > AGENT_SESSION_ID_MAX || sb->host_key_len > AGENT_HOST_KEY_MAX ||
            strlen(fingerprint) >= AGENT_NAME_MAX || strlen(claimed) >= AGENT_NAME_MAX)
        return AGENT_BIND_INVALID;
    if (bind_slot(s, conn, now) != NULL)
        return AGENT_BIND_SECOND;
    // A free slot, or the oldest bind.
    struct agent_bind *slot = NULL;
    for (size_t i = 0; i < AGENT_BINDS_MAX; i++) {
        struct agent_bind *b = &s->binds[i];
        if (b->conn == 0) {
            slot = b;
            break;
        }
        if (slot == NULL || b->created < slot->created)
            slot = b;
    }
    memset(slot, 0, sizeof(*slot));
    slot->conn = conn;
    slot->serial = s->next_serial++;
    slot->created = now;
    memcpy(slot->session_id, sb->session_id, sb->session_id_len);
    slot->session_id_len = sb->session_id_len;
    memcpy(slot->host_key, sb->host_key, sb->host_key_len);
    slot->host_key_len = sb->host_key_len;
    strcpy(slot->fingerprint, fingerprint);
    strcpy(slot->claimed, claimed);
    slot->claimed_cut = claimed_cut;
    slot->forwarding = sb->forwarding;
    return AGENT_BIND_ADDED;
}

const struct agent_bind *agent_sessions_find(struct agent_sessions *s, uint64_t conn, double now) {
    return bind_slot(s, conn, now);
}

void agent_sessions_forget(struct agent_sessions *s, uint64_t conn) {
    for (size_t i = 0; i < AGENT_BINDS_MAX; i++) {
        if (s->binds[i].conn == conn)
            s->binds[i].conn = 0;
    }
}

void agent_sessions_show(struct agent_sessions *s, uint64_t token, uint64_t conn, const struct agent_bind *bind,
        int verdict, int server, const char *known, double now) {
    struct agent_shown *slot = NULL;
    for (size_t i = 0; i < AGENT_SHOWN_MAX && slot == NULL; i++) {
        struct agent_shown *e = &s->shown[i];
        if (e->token == token || e->token == 0 || now - e->created > AGENT_SHOWN_SECONDS)
            slot = e;
    }
    // Full: the oldest record goes (admission keeps this from happening).
    if (slot == NULL) {
        slot = &s->shown[0];
        for (size_t i = 1; i < AGENT_SHOWN_MAX; i++) {
            if (s->shown[i].created < slot->created)
                slot = &s->shown[i];
        }
    }
    memset(slot, 0, sizeof(*slot));
    slot->token = token;
    slot->conn = conn;
    slot->bind_serial = bind != NULL ? bind->serial : 0;
    slot->verdict = verdict;
    slot->server = server;
    snprintf(slot->known, sizeof(slot->known), "%s", known != NULL ? known : "");
    slot->created = now;
}

void agent_sessions_drop(struct agent_sessions *s, uint64_t token) {
    for (size_t i = 0; token != 0 && i < AGENT_SHOWN_MAX; i++) {
        if (s->shown[i].token == token)
            s->shown[i].token = 0;
    }
}

enum agent_sign_check agent_sessions_check(struct agent_sessions *s, uint64_t token, uint64_t conn, int verdict,
        int server, const char *known, double now, struct agent_shown *shown) {
    memset(shown, 0, sizeof(*shown));
    struct agent_shown *e = NULL;
    for (size_t i = 0; token != 0 && i < AGENT_SHOWN_MAX; i++) {
        if (s->shown[i].token == token)
            e = &s->shown[i];
    }
    if (e == NULL || e->conn != conn || now - e->created > AGENT_SHOWN_SECONDS) {
        if (e != NULL)
            e->token = 0;
        return AGENT_CHECK_UNSHOWN;
    }
    *shown = *e;
    e->token = 0; // used once
    const struct agent_bind *bind = bind_slot(s, conn, now);
    uint64_t serial = bind != NULL ? bind->serial : 0;
    if (shown->bind_serial != serial)
        return AGENT_CHECK_BIND_CHANGED;
    if (shown->verdict != verdict || shown->server != server || strcmp(shown->known, known != NULL ? known : "") != 0)
        return AGENT_CHECK_TRUST_CHANGED;
    return AGENT_CHECK_OK;
}

bool agent_pin_allowed(const struct agent_shown *shown, const struct agent_bind *bind) {
    return shown->verdict == AGENT_SIGN_LOGIN && shown->server == HB_SERVER_UNKNOWN && bind != NULL &&
        shown->bind_serial == bind->serial && bind->claimed[0] != '\0' && !bind->claimed_cut;
}

void agent_forwarded_text(const struct agent_bind *bind, const char *known, char *out, size_t cap) {
    if (bind == NULL || !bind->forwarding)
        snprintf(out, cap, "%s", "");
    else if (known != NULL && known[0] != '\0')
        snprintf(out, cap, "Forwarded: the request comes from another computer, through %s (known key)", known);
    else
        snprintf(out, cap, "Forwarded: the request comes from another computer, through a server whose key %s "
                "is not known", bind->fingerprint);
}

int agent_parse_session_bind_call(const uint8_t *params, size_t len, const char **hint, size_t *hint_len,
        const uint8_t **msg, size_t *msg_len) {
    struct ssh_reader r = {params, len};
    const uint8_t *h;
    size_t hl;
    if (ssh_read_string(&r, &h, &hl) < 0 || hl > 255)
        return -1;
    for (size_t i = 0; i < hl; i++) {
        if (h[i] < 0x21 || h[i] > 0x7e)
            return -1; // host names only: printable ASCII without spaces
    }
    *hint = (const char *) h;
    *hint_len = hl;
    *msg = r.p;
    *msg_len = r.left;
    return 0;
}

size_t agent_identities_answer(const struct agent_key *const *keys, size_t n, uint8_t *out, size_t cap) {
    if (cap < 5)
        return 0;
    size_t o = 0;
    out[o++] = AGENT_IDENTITIES_ANSWER;
    o += ssh_put_u32(out + o, (uint32_t) n);
    for (size_t i = 0; i < n; i++) {
        size_t clen = strlen(keys[i]->comment);
        if (o + 8 + keys[i]->blob_len + clen > cap)
            return 0;
        o += ssh_put_string(out + o, keys[i]->blob, keys[i]->blob_len);
        o += ssh_put_string(out + o, keys[i]->comment, clen);
    }
    return o;
}

size_t agent_sign_response(const uint8_t *sig, size_t sig_len, uint8_t *out, size_t cap) {
    if (5 + sig_len > cap)
        return 0;
    out[0] = AGENT_SIGN_RESPONSE;
    return 1 + ssh_put_string(out + 1, sig, sig_len);
}

const char *agent_method_for(uint8_t type) {
    switch (type) {
        case AGENTC_REQUEST_IDENTITIES: return "request-identities";
        case AGENTC_SIGN_REQUEST: return "sign";
        default: return "message";
    }
}

