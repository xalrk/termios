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
// algorithm; an SSHSIG document only in a namespace the key's comma-separated
// list allows (namespaces, "" for none; see hb_key_policy). Sets
// *why for a refusal.
enum agent_sign_verdict agent_check_sign(const struct agent_sign_data *data, const uint8_t *signing_key,
        size_t signing_key_len, const struct agent_bound_session *bound, const char *namespaces, const char **why);

// --- Session-binds and what a prompt showed ---
//
// One session-bind per agent connection: a second is a protocol error that
// ends the connection. A signature is made only against the very bind its
// prompt showed (by serial), with the same server state and name; a pin is
// made only when that prompt showed the server key as not approved before.
// Times are seconds on any monotonic clock.

#define AGENT_SESSION_ID_MAX 64
#define AGENT_HOST_KEY_MAX 2048
#define AGENT_BINDS_MAX 64
// Records of what prompts showed are written only for requests admitted to
// wait for a decision (at most HB_WAITING_MAX at once, HostBusCore.h) and
// dropped when a decision is not to allow; twice that many leaves room for
// approved requests whose signature has not run yet.
#define AGENT_SHOWN_MAX 32
// A bind lives as long as its slot: ssh keeps one agent connection for the
// life of its session, which may authenticate again after hours.
#define AGENT_BIND_SECONDS (7.0 * 24 * 3600)
#define AGENT_SHOWN_SECONDS 600.0
#define AGENT_NAME_MAX 80

struct agent_bind {
    uint64_t conn;   // 0: free
    uint64_t serial; // never reused
    double created;
    uint8_t session_id[AGENT_SESSION_ID_MAX];
    size_t session_id_len;
    uint8_t host_key[AGENT_HOST_KEY_MAX];
    size_t host_key_len;
    char fingerprint[AGENT_NAME_MAX];
    char claimed[AGENT_NAME_MAX]; // cleaned; "" for none
    bool claimed_cut;             // cut for display: never pinned
    bool forwarding;
};

struct agent_shown {
    uint64_t token;       // the policy decision; 0: free
    uint64_t conn;
    uint64_t bind_serial; // 0: the prompt showed no bind
    int verdict;          // enum agent_sign_verdict
    int server;           // enum hb_server_state (logins)
    char known[AGENT_NAME_MAX];
    double created;
};

struct agent_sessions {
    struct agent_bind binds[AGENT_BINDS_MAX];
    struct agent_shown shown[AGENT_SHOWN_MAX];
    uint64_t next_serial;
};

enum agent_bind_result {
    AGENT_BIND_ADDED,
    AGENT_BIND_SECOND,  // the connection already has one: end the connection
    AGENT_BIND_INVALID, // too large
};

void agent_sessions_init(struct agent_sessions *s);
enum agent_bind_result agent_sessions_bind(struct agent_sessions *s, uint64_t conn,
        const struct agent_session_bind *sb, const char *fingerprint, const char *claimed, bool claimed_cut,
        double now);
// The connection's bind, or NULL (none, or older than AGENT_BIND_SECONDS).
const struct agent_bind *agent_sessions_find(struct agent_sessions *s, uint64_t conn, double now);
// Drops a connection's bind (it ended).
void agent_sessions_forget(struct agent_sessions *s, uint64_t conn);
// Records what the prompt for decision token showed. Call only for a request
// admitted to wait for its decision: a full table drops its oldest record.
void agent_sessions_show(struct agent_sessions *s, uint64_t token, uint64_t conn, const struct agent_bind *bind,
        int verdict, int server, const char *known, double now);

// Drops the record for token: its decision was not to allow, or its request
// was dropped before a decision.
void agent_sessions_drop(struct agent_sessions *s, uint64_t token);

enum agent_sign_check {
    AGENT_CHECK_OK,
    AGENT_CHECK_UNSHOWN,       // no prompt showed this request
    AGENT_CHECK_BIND_CHANGED,  // the connection's bind is not the one shown
    AGENT_CHECK_TRUST_CHANGED, // the server state or name is not the one shown
};
// At signing: takes (and forgets) what the prompt for token showed, into
// shown, and compares it with the connection's bind and the server state now.
enum agent_sign_check agent_sessions_check(struct agent_sessions *s, uint64_t token, uint64_t conn, int verdict,
        int server, const char *known, double now, struct agent_shown *shown);
// Whether an approved, signed login may pin the bind's claimed name to its
// host key: only when its prompt showed the key as not approved before.
bool agent_pin_allowed(const struct agent_shown *shown, const struct agent_bind *bind);
// The prompt's row for a request that came over a forwarded agent connection,
// the same for logins and documents; "" for one that did not. known is the
// name the bind's host key is known by, or NULL. A name that the program only
// claims is never given here.
void agent_forwarded_text(const struct agent_bind *bind, const char *known, char *out, size_t cap);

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
