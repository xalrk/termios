// SSH agent protocol (draft-miller-ssh-agent) as a host-bus service, with
// the key store behind a small backend interface. The test backend holds
// software keys (agent-openssl.c); an app backend can hold Secure Enclave
// keys and answer after a biometric prompt (docs/HOST_BUS.md).
#ifndef HOSTBUS_AGENT_PROTO_H
#define HOSTBUS_AGENT_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define AGENT_FAILURE 5
#define AGENT_SUCCESS 6
#define AGENTC_REQUEST_IDENTITIES 11
#define AGENT_IDENTITIES_ANSWER 12
#define AGENTC_SIGN_REQUEST 13
#define AGENT_SIGN_RESPONSE 14
#define AGENTC_EXTENSION 27

#define AGENT_MAX_MSG (256 * 1024)

struct agent_key {
    uint8_t blob[160]; // SSH wire-format public key
    size_t blob_len;
    char comment[64];
};

struct agent_backend {
    size_t (*count)(void *ctx);
    const struct agent_key *(*key)(void *ctx, size_t index);
    // Signs data with key index; writes the SSH signature blob
    // (string algorithm, string signature). Returns 0 or a negative errno.
    int (*sign)(void *ctx, size_t index, const uint8_t *data, size_t len, uint32_t flags,
            uint8_t *out, size_t cap, size_t *out_len);
    void *ctx;
};

// Handles one agent message (type byte and body, without the length
// prefix). Writes the response message into out; returns its length.
size_t agent_handle(const struct agent_backend *b, const uint8_t *msg, size_t len,
        uint8_t *out, size_t cap);

// The bus method a guest shim uses for a message type, so that the policy
// hook can tell signatures from listings.
const char *agent_method_for(uint8_t type);

// Registers the service: calls "request-identities", "sign" and "message",
// each with BINARY params holding one agent message.
int agent_service_register(const char *name, const struct agent_backend *b);

// SSH wire helpers.
size_t ssh_put_string(uint8_t *out, const void *data, size_t len);
size_t ssh_put_mpint(uint8_t *out, const uint8_t *be, size_t len);

#endif
