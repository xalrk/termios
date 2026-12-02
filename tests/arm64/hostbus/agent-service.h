// Synchronous ssh-agent bus service for tests: a key store that signs at once.
#ifndef HOSTBUS_AGENT_SERVICE_H
#define HOSTBUS_AGENT_SERVICE_H

#include "app/HostBusAgentProto.h"

struct agent_backend {
    size_t (*count)(void *ctx);
    const struct agent_key *(*key)(void *ctx, size_t index);
    // Signs data with key index; writes the SSH signature blob
    // (string algorithm, string signature). Returns 0 or a negative errno.
    int (*sign)(void *ctx, size_t index, const uint8_t *data, size_t len, uint32_t flags,
            uint8_t *out, size_t cap, size_t *out_len);
    void *ctx;
    // Optional: checks the host's signature over the session identifier.
    // 1 verified, 0 bad signature, -1 key type not supported.
    int (*verify_host)(void *ctx, const struct agent_session_bind *sb);
};

// Handles one agent message (type byte and body, without the length
// prefix). Writes the response message into out; returns its length.
size_t agent_handle(const struct agent_backend *b, const uint8_t *msg, size_t len,
        uint8_t *out, size_t cap);

// Handles one agent message (type byte and body, without the length
// prefix). Writes the response message into out; returns its length.
size_t agent_handle(const struct agent_backend *b, const uint8_t *msg, size_t len,
        uint8_t *out, size_t cap);

// Registers the synchronous service: calls "request-identities", "sign",
// "session-bind" and "message", each with BINARY params holding one agent
// message (session-bind: see below).
int agent_service_register(const char *name, const struct agent_backend *b);

// The latest session-bind the service accepted. With HOSTBUS_TEST_AGENT_LOG
// set, each one is also appended there as a line:
//   session-bind hint=HINT fp=SHA256:... verified=yes|no|unsupported
// and each signature request after one as
//   sign in-session=yes|no
// (whether its data carries that session-bind's session identifier, the
// check app/HostBusAgent.m makes).
struct agent_session_bind_note {
    char hint[256];
    uint8_t host_key[1024];
    size_t host_key_len;
    uint8_t session_id[128];
    size_t session_id_len;
    int count;
};
extern struct agent_session_bind_note agent_last_session_bind;

#endif
