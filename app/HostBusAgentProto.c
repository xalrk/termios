// SSH agent protocol subset that OpenSSH needs (request identities, sign
// request with flags, session-bind, failure): parsing and building only.
// Crypto-free and platform-free; see HostBusAgentProto.h.
#include <string.h>
#include "HostBusAgentProto.h"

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

