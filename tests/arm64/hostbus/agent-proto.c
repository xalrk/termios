// SSH agent protocol subset that OpenSSH needs (request identities, sign
// request with flags, failure), served as a host-bus service. Crypto-free:
// keys and signatures come from a struct agent_backend.
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/hostbus.h"
#include "tests/arm64/hostbus/agent-proto.h"

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24); p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8); p[3] = (uint8_t) v;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

size_t ssh_put_string(uint8_t *out, const void *data, size_t len) {
    put32(out, (uint32_t) len);
    memcpy(out + 4, data, len);
    return 4 + len;
}

size_t ssh_put_mpint(uint8_t *out, const uint8_t *be, size_t len) {
    while (len > 0 && be[0] == 0) {
        be++;
        len--;
    }
    size_t pad = len > 0 && (be[0] & 0x80) ? 1 : 0;
    put32(out, (uint32_t) (len + pad));
    out[4] = 0;
    memcpy(out + 4 + pad, be, len);
    return 4 + pad + len;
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

static int read_u32(struct reader *r, uint32_t *v) {
    if (r->left < 4)
        return -1;
    *v = get32(r->p);
    r->p += 4;
    r->left -= 4;
    return 0;
}

static size_t failure(uint8_t *out) {
    out[0] = AGENT_FAILURE;
    return 1;
}

size_t agent_handle(const struct agent_backend *b, const uint8_t *msg, size_t len,
        uint8_t *out, size_t cap) {
    if (len < 1 || cap < 64)
        return failure(out);
    struct reader r = {msg + 1, len - 1};
    switch (msg[0]) {
        case AGENTC_REQUEST_IDENTITIES: {
            size_t n = b->count(b->ctx), o = 5;
            out[0] = AGENT_IDENTITIES_ANSWER;
            put32(out + 1, (uint32_t) n);
            for (size_t i = 0; i < n; i++) {
                const struct agent_key *k = b->key(b->ctx, i);
                size_t clen = strlen(k->comment);
                if (o + 8 + k->blob_len + clen > cap)
                    return failure(out);
                o += ssh_put_string(out + o, k->blob, k->blob_len);
                o += ssh_put_string(out + o, k->comment, clen);
            }
            return o;
        }
        case AGENTC_SIGN_REQUEST: {
            const uint8_t *blob, *data;
            size_t blob_len, data_len;
            uint32_t flags;
            if (read_string(&r, &blob, &blob_len) < 0 || read_string(&r, &data, &data_len) < 0 ||
                    read_u32(&r, &flags) < 0)
                return failure(out);
            size_t n = b->count(b->ctx);
            for (size_t i = 0; i < n; i++) {
                const struct agent_key *k = b->key(b->ctx, i);
                if (k->blob_len != blob_len || memcmp(k->blob, blob, blob_len) != 0)
                    continue;
                uint8_t sig[512];
                size_t sig_len;
                if (b->sign(b->ctx, i, data, data_len, flags, sig, sizeof(sig), &sig_len) < 0 ||
                        5 + sig_len > cap)
                    return failure(out);
                out[0] = AGENT_SIGN_RESPONSE;
                return 1 + ssh_put_string(out + 1, sig, sig_len);
            }
            return failure(out);
        }
        default:
            // Adding keys, locking, smartcards and extensions (such as
            // session-bind@openssh.com) are not offered: FAILURE, which
            // OpenSSH accepts for each of them.
            return failure(out);
    }
}

const char *agent_method_for(uint8_t type) {
    switch (type) {
        case AGENTC_REQUEST_IDENTITIES: return "request-identities";
        case AGENTC_SIGN_REQUEST: return "sign";
        default: return "message";
    }
}

static int agent_open(void *ctx, struct hostbus_chan *chan, const char *method,
        const void *params, size_t len) {
    const struct agent_backend *b = ctx;
    const uint8_t *msg = params;
    uint8_t *out = malloc(AGENT_MAX_MSG);
    if (out == NULL)
        return -ENOMEM;
    size_t n;
    // The method must match the message, or the policy decision taken on
    // the method would not cover what is signed.
    if (len < 1 || len > AGENT_MAX_MSG || strcmp(agent_method_for(msg[0]), method) != 0)
        n = failure(out);
    else
        n = agent_handle(b, msg, len, out, AGENT_MAX_MSG);
    int err = hostbus_reply(chan, 0, out, n);
    free(out);
    return err == -EMSGSIZE ? err : 0;
}

static const struct hostbus_method agent_methods[] = {
    {"request-identities", HOSTBUS_CALL},
    {"sign", HOSTBUS_CALL},
    {"message", HOSTBUS_CALL},
};

static const struct hostbus_service_ops agent_ops = {
    .open = agent_open,
};

int agent_service_register(const char *name, const struct agent_backend *b) {
    struct hostbus_service *s = calloc(1, sizeof(*s));
    if (s == NULL)
        return -ENOMEM;
    s->name = name;
    s->version = 1;
    s->capabilities = "[\"ssh-agent\",\"ecdsa-sha2-nistp256\",\"ssh-ed25519\"]";
    s->methods = agent_methods;
    s->n_methods = sizeof(agent_methods) / sizeof(agent_methods[0]);
    s->ops = &agent_ops;
    s->ctx = (void *) b;
    int err = hostbus_register(s);
    if (err < 0)
        free(s);
    return err;
}
