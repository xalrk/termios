// Synchronous ssh-agent bus service for key stores that sign at once (the
// test store in agent-openssl.c and the fake store in agent-unit.c). The app's
// Secure Enclave provider (app/HostBusAgent.m) answers asynchronously instead.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/hostbus.h"
#include "tests/arm64/hostbus/agent-service.h"
#include "app/HostBusCore.h"

size_t agent_handle(const struct agent_backend *b, const uint8_t *msg, size_t len,
        uint8_t *out, size_t cap) {
    if (len < 1 || cap < 64)
        return agent_failure(out);
    switch (msg[0]) {
        case AGENTC_REQUEST_IDENTITIES: {
            size_t n = b->count(b->ctx);
            const struct agent_key *list[16];
            if (n > 16)
                n = 16;
            for (size_t i = 0; i < n; i++)
                list[i] = b->key(b->ctx, i);
            size_t o = agent_identities_answer(list, n, out, cap);
            return o ? o : agent_failure(out);
        }
        case AGENTC_SIGN_REQUEST: {
            const uint8_t *blob, *data;
            size_t blob_len, data_len;
            uint32_t flags;
            if (agent_parse_sign(msg, len, &blob, &blob_len, &data, &data_len, &flags) < 0)
                return agent_failure(out);
            size_t n = b->count(b->ctx);
            for (size_t i = 0; i < n; i++) {
                const struct agent_key *k = b->key(b->ctx, i);
                if (k->blob_len != blob_len || memcmp(k->blob, blob, blob_len) != 0)
                    continue;
                uint8_t sig[512];
                size_t sig_len;
                if (b->sign(b->ctx, i, data, data_len, flags, sig, sizeof(sig), &sig_len) < 0)
                    return agent_failure(out);
                size_t o = agent_sign_response(sig, sig_len, out, cap);
                return o ? o : agent_failure(out);
            }
            return agent_failure(out);
        }
        default:
            // Adding keys, locking, smartcards and other extensions are not
            // offered: FAILURE, which OpenSSH accepts for each of them.
            return agent_failure(out);
    }
}

// Test hook: the latest session-bind seen by the synchronous service.
struct agent_session_bind_note agent_last_session_bind;

static int agent_open(void *ctx, struct hostbus_chan *chan, const char *method,
        const void *params, size_t len) {
    const struct agent_backend *b = ctx;
    const uint8_t *msg = params;
    uint8_t *out = malloc(AGENT_MAX_MSG);
    if (out == NULL)
        return -ENOMEM;
    size_t n;
    if (strcmp(method, "session-bind") == 0) {
        const char *hint;
        size_t hint_len, msg_len;
        struct agent_session_bind sb;
        if (agent_parse_session_bind_call(msg, len, &hint, &hint_len, &msg, &msg_len) == 0 &&
                agent_parse_session_bind(msg, msg_len, &sb) == 0 &&
                sb.host_key_len <= sizeof(agent_last_session_bind.host_key) &&
                sb.session_id_len <= sizeof(agent_last_session_bind.session_id)) {
            memcpy(agent_last_session_bind.hint, hint, hint_len);
            agent_last_session_bind.hint[hint_len] = 0;
            memcpy(agent_last_session_bind.host_key, sb.host_key, sb.host_key_len);
            agent_last_session_bind.host_key_len = sb.host_key_len;
            memcpy(agent_last_session_bind.session_id, sb.session_id, sb.session_id_len);
            agent_last_session_bind.session_id_len = sb.session_id_len;
            agent_last_session_bind.count++;
            int v = b->verify_host ? b->verify_host(b->ctx, &sb) : -1;
            const char *path = getenv("HOSTBUS_TEST_AGENT_LOG");
            FILE *f = path && *path ? fopen(path, "a") : NULL;
            if (f) {
                char fp[HB_FINGERPRINT_SIZE];
                hb_fingerprint(sb.host_key, sb.host_key_len, fp);
                fprintf(f, "session-bind hint=%s fp=%s verified=%s\n", agent_last_session_bind.hint[0] ?
                        agent_last_session_bind.hint : "-", fp, v == 1 ? "yes" : v == 0 ? "no" : "unsupported");
                fclose(f);
            }
            n = v == 0 ? agent_failure(out) : agent_success(out);
        } else {
            n = agent_failure(out);
        }
    } else if (len < 1 || len > AGENT_MAX_MSG || strcmp(agent_method_for(msg[0]), method) != 0) {
        // The method must match the message, or the policy decision taken on
        // the method would not cover what is signed.
        n = agent_failure(out);
    } else {
        const uint8_t *blob, *data;
        size_t blob_len, data_len;
        uint32_t flags;
        const char *path = getenv("HOSTBUS_TEST_AGENT_LOG");
        if (agent_last_session_bind.count > 0 && path != NULL && *path != '\0' &&
                agent_parse_sign(msg, len, &blob, &blob_len, &data, &data_len, &flags) == 0) {
            FILE *f = fopen(path, "a");
            if (f) {
                fprintf(f, "sign in-session=%s\n", agent_sign_data_in_session(data, data_len,
                        agent_last_session_bind.session_id, agent_last_session_bind.session_id_len) ? "yes" : "no");
                fclose(f);
            }
        }
        n = agent_handle(b, msg, len, out, AGENT_MAX_MSG);
    }
    int err = hostbus_reply(chan, 0, out, n);
    free(out);
    return err == -EMSGSIZE ? err : 0;
}

static const struct hostbus_method agent_methods[] = {
    {"request-identities", HOSTBUS_CALL},
    {"sign", HOSTBUS_CALL},
    {"session-bind", HOSTBUS_CALL},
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
    s->capabilities = "[\"ssh-agent\",\"ecdsa-sha2-nistp256\",\"ssh-ed25519\",\"session-bind\"]";
    s->methods = agent_methods;
    s->n_methods = sizeof(agent_methods) / sizeof(agent_methods[0]);
    s->ops = &agent_ops;
    s->ctx = (void *) b;
    int err = hostbus_register(s);
    if (err < 0)
        free(s);
    return err;
}
