// Host bus: one multiplexed, pollable channel between guest programs and host
// service providers. Design, wire format and guarantees: docs/HOST_BUS.md.
//
// Provider interface in plain C (callable from Objective-C).
//
// Threads: every callback in struct hostbus_service_ops runs on the bus
// thread, never on a guest thread, and with no bus lock held. Callbacks must
// return quickly; slow work belongs on the provider's own queue. All
// hostbus_* functions below are safe from any thread and never block.
//
// Lock order (outermost first): poll->lock (fs/poll.c, held around the
// device's poll operation) > hostbus connection-list lock > connection lock
// (wait_for on it may take current->sighand->lock inside) > bus work-queue
// lock and deferred-decision lock. poll_wakeup() is only called with no bus
// lock held. A provider may hold its own lock while calling hostbus_*
// functions (provider lock > connection lock), but never a kernel lock.
#ifndef KERNEL_HOSTBUS_H
#define KERNEL_HOSTBUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hostbus_chan;

// Who wrote the frame: thread-group id, effective ids, executable path, and
// the connection (one open of /dev/termios-bus) it came through. conn_id is
// unique for the life of the process, so a provider can tie the calls of one
// client connection together.
struct hostbus_caller {
    int32_t pid;
    uint32_t uid, gid;
    char exe[256];
    uint64_t conn_id;
};

enum hostbus_method_kind {
    HOSTBUS_CALL = 1,   // one request, one reply
    HOSTBUS_STREAM = 2, // data both ways, requests, events
    HOSTBUS_EVENTS = 3, // events from the host only
};

struct hostbus_method {
    const char *name;
    enum hostbus_method_kind kind;
};

// Reasons passed to the close callback.
enum hostbus_close_reason {
    HOSTBUS_CLOSE_DONE = 0,      // call answered, or provider closed
    HOSTBUS_CLOSE_GUEST = 1,     // guest sent CLOSE or CANCEL
    HOSTBUS_CLOSE_PEER_GONE = 2, // last descriptor closed (exit, kill, close)
    HOSTBUS_CLOSE_PROTOCOL = 3,  // malformed frame broke the connection
    HOSTBUS_CLOSE_TIMEOUT = 4,   // call timeout expired
};

enum hostbus_lifecycle {
    HOSTBUS_SUSPEND = 1,
    HOSTBUS_RESUME = 2,
};

struct hostbus_service_ops {
    // A guest opened a channel or made a call. Return 0 to accept (a call
    // then expects hostbus_reply or hostbus_fail with id 0, possibly later
    // and from another thread) or a negative errno to refuse.
    int (*open)(void *ctx, struct hostbus_chan *chan, const char *method,
            const void *params, size_t len);
    // REQUEST frame on a stream channel; answer with hostbus_reply(chan, id).
    void (*request)(void *ctx, struct hostbus_chan *chan, uint32_t id,
            const char *method, const void *params, size_t len);
    // DATA from the guest. eof: the guest half-closed its direction.
    void (*data)(void *ctx, struct hostbus_chan *chan, const void *buf, size_t len, bool eof);
    // Credit is available again after hostbus_send/hostbus_emit returned -EAGAIN.
    void (*writable)(void *ctx, struct hostbus_chan *chan);
    // The guest canceled request id (0: the call itself). A terminal error
    // has already been sent; later replies are dropped.
    void (*cancel)(void *ctx, struct hostbus_chan *chan, uint32_t id);
    // Exactly once for every channel whose open returned 0.
    void (*close)(void *ctx, struct hostbus_chan *chan, int reason);
    // App suspend or resume (enum hostbus_lifecycle).
    void (*lifecycle)(void *ctx, int event);
};

// Service flags.
#define HOSTBUS_SVC_MANUAL_CREDIT 0x1 // provider returns guest credit with hostbus_ack
#define HOSTBUS_SVC_TRUSTED 0x2       // built-in only: skips the policy hook

struct hostbus_service {
    const char *name;
    uint32_t version;
    const char *capabilities; // JSON array text, or NULL
    const struct hostbus_method *methods;
    size_t n_methods;
    const struct hostbus_service_ops *ops;
    void *ctx;
    unsigned flags;
};

// Registers a service. The struct and its strings must stay valid for the
// process lifetime. Returns 0, -EEXIST or -EINVAL. Services cannot be removed.
int hostbus_register(const struct hostbus_service *service);

// Provider to guest. All return 0 (or bytes accepted) or a negative errno:
// -EPIPE when the connection or channel is gone, -ECANCELED when the call or
// request was canceled or timed out, -EAGAIN when there is no credit.
int hostbus_reply(struct hostbus_chan *chan, uint32_t id, const void *buf, size_t len);
int hostbus_fail(struct hostbus_chan *chan, uint32_t id, int err, const char *code, const char *message);
long hostbus_send(struct hostbus_chan *chan, const void *buf, size_t len);
int hostbus_send_eof(struct hostbus_chan *chan);
int hostbus_emit(struct hostbus_chan *chan, const void *json, size_t len);
int hostbus_ack(struct hostbus_chan *chan, size_t bytes);
int hostbus_close(struct hostbus_chan *chan, int err);

void hostbus_chan_retain(struct hostbus_chan *chan);
void hostbus_chan_release(struct hostbus_chan *chan);
void hostbus_chan_set_data(struct hostbus_chan *chan, void *data);
void *hostbus_chan_data(struct hostbus_chan *chan);
const struct hostbus_caller *hostbus_chan_caller(struct hostbus_chan *chan);
const char *hostbus_chan_method(struct hostbus_chan *chan);
// The token of the policy decision that allowed the channel's open or call,
// as the policy saw it in hostbus_policy_request.token; 0 when no policy was
// asked (the built-in service). Lets a provider tie its work to exactly what
// a prompt showed.
uint64_t hostbus_chan_policy_token(struct hostbus_chan *chan);
// Ends the channel's whole connection as a protocol error, from any thread:
// every channel on it closes and the guest reads end of file. For a guest
// that breaks a provider's own rules. 0 or -EPIPE.
int hostbus_break_connection(struct hostbus_chan *chan);

// Authorisation. Called on the bus thread for every OPEN and REQUEST except
// on the built-in "bus" service. Without a policy every request is denied.
enum hostbus_decision {
    HOSTBUS_ALLOW = 0,
    HOSTBUS_DENY = 1,
    HOSTBUS_DEFER = 2, // answer later with hostbus_policy_complete
};

struct hostbus_policy_request {
    const struct hostbus_caller *caller;
    const char *service;
    const char *method;
    const char *operation; // "open", "call" or "request"
    const char *request;   // method named by a REQUEST frame, else NULL
    uint64_t token;
    // The params of the OPEN or REQUEST, for a prompt that names what is
    // asked (JSON text, or raw bytes when binary). Valid during the call only;
    // a policy that defers copies what it needs.
    const void *params;
    size_t params_len;
    bool binary;
};

typedef int (*hostbus_policy_fn)(void *ctx, const struct hostbus_policy_request *req);
void hostbus_set_policy(hostbus_policy_fn fn, void *ctx);
// Completes a deferred decision from any thread. -ENOENT for an unknown token.
int hostbus_policy_complete(uint64_t token, int decision);
// Whether a deferred decision is still wanted: false once its channel ended
// (the guest canceled, closed or exited) or it was completed. Any thread.
bool hostbus_policy_waiting(uint64_t token);

struct hostbus_audit_record {
    const struct hostbus_caller *caller;
    const char *service;
    const char *method;
    const char *operation; // "open", "call", "request" or "close"
    const char *request;
    int decision;          // enum hostbus_decision; -1 for "close"
    int err;               // close: errno or 0
    uint64_t bytes_in, bytes_out;
};
typedef void (*hostbus_audit_fn)(void *ctx, const struct hostbus_audit_record *rec);
void hostbus_set_audit(hostbus_audit_fn fn, void *ctx);

// App lifecycle: providers and "bus lifecycle" listeners are notified.
void hostbus_suspend(void);
void hostbus_resume(void);

// The bus-wide byte budget (assembly buffers, work items, queued frames and
// a fixed charge per connection): bytes charged now, and a limit for tests
// (0 restores the default of 8 MiB).
size_t hostbus_bytes_in_use(void);
void hostbus_set_budget(size_t bytes);

// Registers the device (dynamic char major, DEV_HOSTBUS_MINOR) and the
// built-in "bus" service. Idempotent. The bus thread starts on first open.
int hostbus_init(void);

#endif
