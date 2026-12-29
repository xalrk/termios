// Platform-free parts of the app's host-bus integration, unit-tested on any
// host (tests/arm64/hostbus/app-core-unit.c): the table that maps each
// (service, method) to a broker capability, SSH key and signature encodings,
// SHA-256 fingerprints and the per-key approval policy. See docs/HOST_BUS.md.
#ifndef HOSTBUS_CORE_H
#define HOSTBUS_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// --- Policy table ---

enum hb_rule_kind {
    // No prompt: allowed while the capability is not off (so never in safe
    // mode); for methods that expose nothing private but belong to a feature
    // the user may have turned off.
    HB_RULE_ENABLED,
    // Ask the broker for the capability (it may prompt).
    HB_RULE_ASK,
    // Ask the broker, and only with a standing grant (session grant or
    // always): a channel that keeps reading after one decision. The provider
    // checks the grant again for everything it sends.
    HB_RULE_STANDING,
};

struct hb_rule {
    const char *service;
    const char *method;     // "method" or "method/request" for requests on a stream
    const char *capability; // broker capability id
    enum hb_rule_kind kind;
    const char *plain;      // what the program asks for, in plain words, for prompts
};

// The rule for a call, open or request; NULL (deny) for anything unknown.
const struct hb_rule *hb_policy_rule(const char *service, const char *method, const char *request);
// A service's description in plain words, or NULL when unknown.
const char *hb_service_plain(const char *service);

enum hb_step {
    HB_STEP_DENY,
    HB_STEP_ALLOW,
    HB_STEP_BROKER, // ask the broker (on a worker thread: it may prompt)
};

// The policy's first step for a request, taken on the bus thread without a
// prompt. level is the capability's effective level now (enum guest_level
// in GuestPolicyCore.h; off in safe mode). Nothing skips the broker: there
// are no approval windows.
enum hb_step hb_policy_step(const struct hb_rule *rule, int level);

// --- Fair order for requests waiting for the broker ---
//
// A program is its executable path, so the forks and connections of one
// program share its share; a process is its pid and executable path. A
// program is known once it was first seen HB_PROGRAM_SETTLE_SECONDS ago or
// had a request allowed; a name not seen before is new, so a program that
// copies itself under new names gains nothing by it: new programs together
// hold at most half of the places, never the last one, and are decided
// after every known program (oldest first). Each process has at most one
// request waiting and one program at most half the places; the last place
// is kept for a known program with nothing waiting. Among known programs the
// next decided is that of the program served least recently, then of its
// least recently served process, then the oldest: a known program that has
// not asked recently waits behind at most the prompt that is open.

#define HB_WAITING_MAX 16
#define HB_PROGRAM_SETTLE_SECONDS 300.0

struct hb_waiting {
    const char *program;
    const char *process;
    double enqueued;
    double program_served; // when the program last had a request decided; < 0: never
    double process_served;
    bool known;
};

bool hb_program_known(double first_seen, bool allowed_before, double now);

enum hb_admit {
    HB_ADMIT,
    HB_ADMIT_PROCESS_BUSY, // this process already has a request waiting
    HB_ADMIT_FULL,         // no place this program may take
};

enum hb_admit hb_admit(const struct hb_waiting *list, size_t n, const char *program, const char *process,
        bool known);
// The index of the request to decide next (n > 0).
size_t hb_pick_next(const struct hb_waiting *list, size_t n);

// --- Hashes and text encodings ---

void hb_sha256(const void *data, size_t len, uint8_t out[32]);
// Standard base64. Returns the length written (without the NUL), or 0 when
// cap is too small.
size_t hb_base64(const uint8_t *in, size_t len, char *out, size_t cap, bool pad);
// "SHA256:" and the unpadded base64 of the digest, as ssh-keygen -l prints.
#define HB_FINGERPRINT_SIZE 52
void hb_fingerprint(const uint8_t *blob, size_t len, char out[HB_FINGERPRINT_SIZE]);

// --- SSH keys and signatures ---

// ecdsa-sha2-nistp256 public key blob from a 65-byte uncompressed point
// (what SecKeyCopyExternalRepresentation returns for a P-256 public key).
// Returns the length, or 0 when the point is not uncompressed.
#define HB_P256_BLOB_SIZE 104
size_t hb_p256_blob(const uint8_t *point, size_t point_len, uint8_t out[HB_P256_BLOB_SIZE]);

// ECDSA signature in DER (X9.62, what SecKeyCreateSignature returns) to the
// SSH signature blob: string algorithm, string (mpint r, mpint s).
// 0, or -1 when der is malformed or out too small.
int hb_ecdsa_der_to_ssh(const uint8_t *der, size_t der_len, const char *algorithm,
        uint8_t *out, size_t cap, size_t *out_len);
// The inner (mpint r, mpint s) of an SSH ECDSA signature back to DER, for
// verification with SecKeyVerifySignature. 0 or -1.
int hb_ecdsa_ssh_to_der(const uint8_t *inner, size_t inner_len, uint8_t *der, size_t cap, size_t *der_len);

struct hb_ssh_pubkey {
    char type[40];     // "ssh-ed25519", "ecdsa-sha2-nistp256", "ssh-rsa", ...
    const uint8_t *a;  // ed25519: the key; ecdsa: the point; rsa: e
    size_t a_len;
    const uint8_t *b;  // rsa: n
    size_t b_len;
    char curve[16];    // ecdsa: "nistp256" and so on
};
// 0, or -1 for a malformed or unknown blob.
int hb_ssh_parse_pubkey(const uint8_t *blob, size_t len, struct hb_ssh_pubkey *out);
// PKCS#1 RSAPublicKey DER (SEQUENCE of INTEGER n, INTEGER e) from the SSH
// mpints, for SecKeyCreateWithData. 0, or -1 when out is too small.
int hb_rsa_public_der(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
        uint8_t *out, size_t cap, size_t *out_len);
// Splits an SSH signature blob into algorithm name and signature bytes.
int hb_ssh_parse_signature(const uint8_t *blob, size_t len, char *algorithm, size_t cap,
        const uint8_t **sig, size_t *sig_len);

// --- Keys and their signing policy ---

// Key names: 1 to 32 characters of [A-Za-z0-9._-], not starting with "." or "-".
bool hb_key_name_valid(const char *name);

// What a key may sign besides logins. Every signature asks (a consent tap,
// then the key's own Face ID, Touch ID or passcode prompt); there are no
// approval windows. namespaces: the SSHSIG namespaces the key may sign
// documents in (git commits and tags are "git"), comma-separated; "" (the
// default) signs no documents.
#define HB_NAMESPACE_MAX 32
#define HB_NAMESPACES_MAX 4
#define HB_NAMESPACE_LIST_SIZE (HB_NAMESPACES_MAX * (HB_NAMESPACE_MAX + 1))
struct hb_key_policy {
    char namespaces[HB_NAMESPACE_LIST_SIZE];
};
// "sshsig:off", or "sshsig:" and a list of 1 to 4 namespaces of
// [a-z0-9._@-] (1 to 32 characters each, no repeats), such as "sshsig:git"
// or "sshsig:git,file". -1 for anything else: "sshsig:on" (name the
// namespaces), "window:N" (approval windows no longer exist).
int hb_key_policy_parse(const char *text, struct hb_key_policy *out);
void hb_key_policy_format(const struct hb_key_policy *policy, char *out, size_t cap);
// The policy a stored setting means: the old "policy" text ("ask" or
// "window:N") grants nothing; the old flag sshsig_flag == 1 ("sshsig:on")
// means "git"; namespaces_text, when valid, is the list.
void hb_key_policy_stored(const char *policy_text, int sshsig_flag, const char *namespaces_text,
        struct hb_key_policy *out);
// Whether the list allows a namespace given as bytes.
bool hb_namespace_allowed(const char *list, const uint8_t *name, size_t len);

// --- Host key pins ---

// A server name paired with one of its host keys, by fingerprint
// ("SHA256:..." as ssh-keygen -l prints). Names are lowercase.
struct hb_pin {
    const char *name;
    const char *fingerprint;
    const char *approved; // NULL: shipped with Termios; else when the user approved it (YYYY-MM-DD)
};
// The pins Termios ships: the keys github.com, gitlab.com and bitbucket.org
// publish.
const struct hb_pin *hb_builtin_pins(size_t *count);
bool hb_fingerprint_valid(const char *text);

// A server name a program gave, for display and lookup: lowercase letters,
// digits and . - _ : [ ] only (as known_hosts writes "[host]:port").
// Returns 0 (out holds the name, "" when none was given), 1 when it was cut
// to HB_HOST_NAME_MAX characters and marked with "..." (show it, but never
// look it up or pin it), or -1 when it holds any other character (out is "":
// shown as no name).
#define HB_HOST_NAME_MAX 64
int hb_host_name_clean(const char *in, size_t len, char *out, size_t cap);

enum hb_server_state {
    HB_SERVER_KNOWN,    // the host key is pinned for *known_name
    HB_SERVER_UNKNOWN,  // the host key has not been approved before
    HB_SERVER_MISMATCH, // the claimed name is pinned to other keys: refuse
};
// The server a signature's session-bind names. user holds the pins the user
// approved; claimed is the cleaned name the program gave ("" for none).
// *pin is the matching pin for HB_SERVER_KNOWN (its name, and where the trust
// comes from), else NULL.
enum hb_server_state hb_server_state(const struct hb_pin *user, size_t n_user, const char *claimed,
        const char *fingerprint, const struct hb_pin **pin);

#endif
