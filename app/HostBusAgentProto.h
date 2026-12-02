// SSH agent protocol (draft-miller-ssh-agent) for host-bus providers: message
// parsing and building. Used by the app's Secure Enclave provider
// (HostBusAgent.m) and by the test service (tests/arm64/hostbus/
// agent-service.c). Plain C; no platform calls.
#ifndef HOSTBUS_AGENT_PROTO_H
#define HOSTBUS_AGENT_PROTO_H

#include <stdbool.h>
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

// The bus method a guest shim uses for a message type, so that the policy
// hook can tell signatures from listings. A session-bind extension goes as
// "session-bind" (see agent_parse_session_bind_call).
const char *agent_method_for(uint8_t type);

// --- Parsing ---

struct ssh_reader {
    const uint8_t *p;
    size_t left;
};
int ssh_read_u32(struct ssh_reader *r, uint32_t *v);
int ssh_read_string(struct ssh_reader *r, const uint8_t **data, size_t *len);
int ssh_read_bool(struct ssh_reader *r, bool *v);

// SIGN_REQUEST: key blob, data and flags. 0, or -1 when malformed.
int agent_parse_sign(const uint8_t *msg, size_t len, const uint8_t **blob, size_t *blob_len,
        const uint8_t **data, size_t *data_len, uint32_t *flags);

// session-bind@openssh.com (OpenSSH PROTOCOL.agent): sent by ssh after key
// exchange with the server's host key, the session identifier and the host's
// signature over that identifier.
struct agent_session_bind {
    const uint8_t *host_key;
    size_t host_key_len;
    const uint8_t *session_id;
    size_t session_id_len;
    const uint8_t *signature;
    size_t signature_len;
    bool forwarding;
};
// 0 when msg is a well-formed session-bind extension, -1 otherwise.
int agent_parse_session_bind(const uint8_t *msg, size_t len, struct agent_session_bind *out);

// Whether the data of a SIGN_REQUEST belongs to the session a session-bind
// named: SSH user authentication data starts with the session identifier as
// an SSH string (RFC 4252, section 7). OpenSSH's own agent refuses a
// signature for another session on a bound connection, and so does the app.
bool agent_sign_data_in_session(const uint8_t *data, size_t data_len, const uint8_t *session_id,
        size_t session_id_len);

// What the data of a SIGN_REQUEST is. Only two kinds are ever signed:
// SSH user authentication for the "publickey" method (RFC 4252, section 7),
// or its host-bound variant (OpenSSH PROTOCOL, publickey-hostbound-v00),
// and SSHSIG documents (OpenSSH PROTOCOL.sshsig: git commits and tags,
// ssh-keygen -Y sign). Anything else is refused.
enum agent_data_kind {
    AGENT_DATA_OTHER,
    AGENT_DATA_LOGIN,
    AGENT_DATA_LOGIN_HOSTBOUND,
    AGENT_DATA_SSHSIG,
};

struct agent_sign_data {
    enum agent_data_kind kind;
    // Logins.
    const uint8_t *session_id;
    size_t session_id_len;
    const uint8_t *user;
    size_t user_len;
    const uint8_t *algorithm;
    size_t algorithm_len;
    const uint8_t *key;       // the public key blob the server is told
    size_t key_len;
    const uint8_t *host_key;  // host-bound: the server's host key
    size_t host_key_len;
    // SSHSIG.
    const uint8_t *namespace_;
    size_t namespace_len;
    const uint8_t *hash_algorithm;
    size_t hash_algorithm_len;
};

// Parses data exactly (no trailing bytes); kind is AGENT_DATA_OTHER when it
// is neither form.
enum agent_data_kind agent_classify_sign_data(const uint8_t *data, size_t len, struct agent_sign_data *out);

// The session-bind on the connection a signature arrives on, if any.
struct agent_bound_session {
    const uint8_t *session_id;
    size_t session_id_len;
    const uint8_t *host_key;
    size_t host_key_len;
};

enum agent_sign_verdict {
    AGENT_SIGN_REFUSE,
    AGENT_SIGN_LOGIN,    // a login to the bound server, as data->user
    AGENT_SIGN_DOCUMENT, // an SSHSIG signature in namespace data->namespace_
};

// Whether a signature may be asked for at all: a login only on a connection
// whose session-bind has the same session identifier (and, host-bound, the
// same host key), for the signing key itself and the ecdsa-sha2-nistp256
// algorithm; an SSHSIG document only when the key allows it (sshsig). Sets
// *why for a refusal.
enum agent_sign_verdict agent_check_sign(const struct agent_sign_data *data, const uint8_t *signing_key,
        size_t signing_key_len, const struct agent_bound_session *bound, bool sshsig, const char **why);

// Params of a "session-bind" bus call from termios-ssh-agent: u32 length and
// a host name hint (from the guest's known_hosts; a guest claim, never
// verified), then the agent message. 0 or -1.
int agent_parse_session_bind_call(const uint8_t *params, size_t len, const char **hint, size_t *hint_len,
        const uint8_t **msg, size_t *msg_len);

// --- Building ---

size_t ssh_put_u32(uint8_t *out, uint32_t v);
size_t ssh_put_string(uint8_t *out, const void *data, size_t len);
size_t ssh_put_mpint(uint8_t *out, const uint8_t *be, size_t len);
// IDENTITIES_ANSWER for n keys. Returns the length, or 0 if cap is too small.
size_t agent_identities_answer(const struct agent_key *const *keys, size_t n, uint8_t *out, size_t cap);
// SIGN_RESPONSE around an SSH signature blob; 0 if cap is too small.
size_t agent_sign_response(const uint8_t *sig, size_t sig_len, uint8_t *out, size_t cap);
size_t agent_failure(uint8_t *out);
size_t agent_success(uint8_t *out);

#endif
