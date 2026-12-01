# Host bus

The host bus is one bidirectional, multiplexed and pollable message channel
between guest programs and services supplied by the host application. A
service (Bluetooth LE, MIDI, sensors, a key agent, an on-device model) is a
provider registered with the bus; guest programs reach it through one device
node and one client tool. Adding a service needs no new system call, no
offload registry entry and no guest thread blocked per call, and every open and
call passes one policy hook.

The kernel side is `kernel/hostbus.c` and `kernel/hostbus.h`. The wire format
and a header-only C client are in `tools/guest/termios-bus/termios_bus.h`; the
`termios bus` command and the `termios ssh-agent` shim are built from the same
directory. Tests are in `tests/arm64/hostbus/`.

## Design

### Guest endpoint: a character device

The guest opens `/dev/termios-bus` (dynamic character device, major 240, minor
`DEV_HOSTBUS_MINOR`). Each `open` creates one connection. The descriptor
supports `read`, `write`, `poll`/`select`/`epoll`, `O_NONBLOCK`, `O_CLOEXEC`
and `close`.

Two endpoints were evaluated:

| Option | Fit with this kernel | Risk |
|---|---|---|
| Character device | `fs/dyndev.c` already registers runtime character devices (`/dev/clipboard`, `/dev/location`). A device descriptor gets its own `fd_ops`; readiness uses `poll_wakeup`, as `kernel/eventfd.c` does, and non-host descriptors already take the userspace readiness path in `fs/poll.c`. | New code only; one minor number and one `mknod`. |
| AF_UNIX path answered by the kernel | Guest Unix sockets in `fs/sock.c` are host sockets under a temporary directory. A kernel-answered path needs a second, synthetic socket backend inside `sock.c` (connect, accept, `SCM_RIGHTS`, shutdown, peer credentials). | Large change in a 2,000-line file that other work also edits; every socket path would gain a special case. |

The device was chosen. Programs that only speak sockets, such as OpenSSH's
`SSH_AUTH_SOCK` users, reach the bus through a small guest shim (see
[SSH key agent](#ssh-key-agent)). One open per connection follows the
`/dev/fuse` model.

### Framing

The descriptor carries a byte stream of frames in both directions. Reads and
writes may split or join frames; the kernel reassembles writes and keeps a read
cursor. Every frame has a 16-byte little-endian header followed by `len`
payload bytes:

| Offset | Size | Field | Meaning |
|---|---|---|---|
| 0 | 1 | `version` | 1 |
| 1 | 1 | `type` | frame type below |
| 2 | 2 | `flags` | `CALL` 0x1, `BINARY` 0x2, `EOF` 0x4, `END` 0x8 |
| 4 | 4 | `chan` | channel id, chosen by the guest, nonzero |
| 8 | 4 | `arg` | request id, credit bytes or timeout, by type |
| 12 | 4 | `len` | payload length, at most 65,536 |

| Type | Direction | `arg` | Payload |
|---|---|---|---|
| 1 `OPEN` | guest to host | call timeout in ms (0 = none) | `service NUL method NUL params` |
| 2 `OPENED` | host to guest | 0 | JSON, for example `{"window":65536}` |
| 3 `REQUEST` | guest to host | request id (nonzero) | `method NUL params` |
| 4 `REPLY` | host to guest | request id, 0 for a call | result |
| 5 `DATA` | both | 0 | raw bytes; `EOF` flag half-closes that direction |
| 6 `EVENT` | host to guest | 0 | one JSON value |
| 7 `CREDIT` | both | bytes granted | empty |
| 8 `CANCEL` | guest to host | request id, 0 for the call or channel | empty |
| 9 `CLOSE` | both | 0 | empty, or error JSON from the host |
| 10 `ERROR` | host to guest | request id, 0 for the call or channel | error JSON |

Names (service, method) are 1 to 63 bytes of `[A-Za-z0-9._-]`. Params are JSON
text unless the `BINARY` flag is set, in which case they are raw bytes and the
reply is raw bytes as well. JSON keeps control messages drivable from a shell
through `termios bus`; bulk and binary traffic uses `DATA` or `BINARY` calls.
The kernel never parses JSON: it splits names at NUL bytes and passes params
through. Payloads the kernel itself creates (errors, `bus` service replies) are
generated JSON.

The host marks the last frame of a call, request or channel with `END`. A guest
may reuse a channel or request id after it has read that frame.

### Channels, calls and requests

A channel is opened by `OPEN` and bound to one service and method. The method's
kind, declared by the provider, fixes how the channel is used:

- **call**: `OPEN` with the `CALL` flag; one `REPLY` (`arg` 0) or `ERROR`
  ends it. `arg` of the `OPEN` sets a host-side timeout.
- **stream**: `OPENED`, then `DATA` both ways with per-direction half-close,
  `REQUEST`/`REPLY` pairs with guest-chosen ids, and `EVENT`s; `CLOSE` from
  either side ends it.
- **events**: like stream, with `EVENT` frames from the host only.

Many channels and calls can be outstanding on one connection; replies may
arrive in any order and are matched by channel and request id. A guest may
pipeline `DATA` and `REQUEST` frames after `OPEN` without waiting for `OPENED`;
the bus keeps them in order behind the open.

### Flow control and bounded memory

Flow control is credit-based per channel and direction, with a fixed initial
window of 65,536 bytes in protocol version 1.

- **Guest to provider.** The guest may send `DATA` payload bytes up to its
  credit. The bus returns `CREDIT` after the provider has consumed the bytes:
  when the data callback returns, or when the provider calls `hostbus_ack` for
  services registered with manual credit. Sending beyond credit is a protocol
  error.
- **Provider to guest.** `DATA` and `EVENT` payloads consume the channel's
  credit. The guest returns `CREDIT` after it has consumed them (the client
  library does this). A provider send that does not fit returns `-EAGAIN`
  immediately and the provider later receives a `writable` callback. Granted
  credit is capped at 1 MiB per channel, and one connection queues at most
  4 MiB of `DATA` and `EVENT` payload.
- **Replies.** Every call and request reserves a reply slot when its frame is
  admitted, and frees it when the guest reads the reply. A connection has 64
  reply slots and 64 stream or event channels. The reply, `OPENED`, `CLOSE` and
  the error that ends a channel therefore never wait for space. Errors for
  frames that hold no slot (unknown service, unknown channel, channel limit)
  use a separate reserve of 64 unread errors. The host-to-guest queue of one
  connection is bounded by about 8 MiB (4 MiB of data and events, 64 replies
  of at most 64 KiB, small control and error frames).
- **Writes.** When every reply slot is taken, a call or request frame is left
  unconsumed: `write` blocks, or returns `EAGAIN` with `O_NONBLOCK`, or returns
  the bytes of the frames before it. Frames that need no slot (`DATA`,
  `CREDIT`, `CANCEL`, `CLOSE`) are still accepted, so a guest can always
  cancel. `POLLOUT` is reported only when a frame of any type fits. A `write`
  that reaches a malformed frame returns the bytes before that frame, or
  `EPROTO` if it was the first.

Consequences: a slow guest reader stops providers through `-EAGAIN`, never
through a blocked host thread; a flooding provider cannot grow memory past the
bounds; a guest that writes calls without reading replies waits in `write`
(or gets `EAGAIN`), never the host; a slow provider leaves guest writes
admitted until credit or slots run out. Provider callbacks never run on a guest
thread or with a bus lock held, so a slow provider cannot stall the emulator.
`CREDIT` and `bus` lifecycle notices to the guest are coalesced counters, not
queued frames, and are delivered ahead of queued frames; a `CREDIT` can arrive
before the `OPENED` of its channel. A provider send from inside its `open`
callback returns `-EAGAIN` and is followed by `writable` once `OPENED` is
queued, so `OPENED` always precedes the channel's data and events.

### Cancellation, timeouts and errors

`CANCEL` on a call or request makes the kernel queue the terminal
`ERROR {"code":"canceled"}` at once, using the reserved slot; the provider then
receives `cancel` and, for a call, `close`. A provider reply that arrives later
is dropped. `CANCEL` with `arg` 0 on a stream behaves like `CLOSE`. Call
timeouts work the same way with code `timeout`. The client tool also enforces
its own deadline and sends `CANCEL` on timeout or `SIGINT`.

Error payloads are JSON objects: `{"code":"denied","errno":13,"message":"..."}`.
Codes and Linux errno values:

| Code | errno | Cause |
|---|---|---|
| `no-service` | 2 `ENOENT` | unknown service or method |
| `denied` | 13 `EACCES` | refused by policy |
| `busy` | 24 `EMFILE` | channel limit reached |
| `canceled` | 125 `ECANCELED` | canceled by the guest |
| `timeout` | 110 `ETIMEDOUT` | call timeout expired |
| `closed` | 107 `ENOTCONN` | request on a channel that has ended |
| `suspended` | 11 `EAGAIN` | provider refused while the app is suspended |
| `provider` | any | error returned by the provider |

A malformed frame (bad version, type, flags, length, channel 0, invalid name,
duplicate channel or request id, `DATA` beyond credit) breaks the connection:
every channel is closed, providers are told, `write` returns `EPROTO`, and
`read` returns frames already queued and then end of file.

### Service discovery

The built-in service `bus` needs no provider and is exempt from the policy hook:

- `bus list` (call) returns
  `{"version":1,"services":[{"name":...,"version":...,"methods":[{"name":...,"kind":"call"}],"capabilities":[...]}]}`.
- `bus stats` (call) returns this connection's queue counters and limits.
- `bus lifecycle` (events) delivers `{"event":"suspend"|"resume","seq":N}`.

### Authorisation and audit hooks

Every `OPEN` and every `REQUEST`, except on `bus`, passes a policy callback on
the bus thread before the provider sees it:

```c
struct hostbus_caller { int32_t pid; uint32_t uid, gid; char exe[256]; };
struct hostbus_policy_request {
    const struct hostbus_caller *caller;
    const char *service, *method;
    const char *operation;      // "open", "call" or "request"
    const char *request;        // method named by a REQUEST, else NULL
    uint64_t token;             // for hostbus_policy_complete
};
typedef int (*hostbus_policy_fn)(void *ctx, const struct hostbus_policy_request *req);
void hostbus_set_policy(hostbus_policy_fn fn, void *ctx);
int hostbus_policy_complete(uint64_t token, int decision);
```

The callback returns `HOSTBUS_ALLOW`, `HOSTBUS_DENY` or `HOSTBUS_DEFER`. Defer
lets the application show a prompt without blocking any thread: it later calls
`hostbus_policy_complete(token, decision)` from any thread. Frames for that
channel wait behind the decision, and cancel and timeout still apply. The
caller fields are taken when the guest writes the frame: thread-group id,
effective uid and gid, and the executable path of the writing process.

With no policy installed every request is denied. The iOS application must
install its own policy; an allow-all policy exists only in the test providers.

An audit callback, `hostbus_set_audit`, receives one record per decision and
one per closed channel (caller, service, method, operation, decision, errno,
bytes each way). It runs on the bus thread and must not block.

### Lifetime: fork, exec, exit and app suspension

- **fork**: the descriptor is inherited like any open file; parent and child
  share one connection, its channels and its read cursor. Two processes must
  not read the same connection concurrently; each process should open its own.
  The policy sees the pid of the process that wrote each frame.
- **exec**: `O_CLOEXEC` closes the connection on exec; the client tool and
  library always set it. Without it, the connection survives exec.
- **close and process death**: when the last descriptor for a connection is
  closed, including by exit or `SIGKILL`, every open channel ends and each
  provider receives `close` with reason `HOSTBUS_CLOSE_PEER_GONE`. Provider
  calls on those channels then return `-EPIPE`. Channels belong to the
  connection, not to the process that opened them.
- **suspend and resume**: the application calls `hostbus_suspend()` and
  `hostbus_resume()`. Every provider with a `lifecycle` callback is told on
  the bus thread, and each `bus lifecycle` channel gets an event with an
  increasing `seq`. Notices are coalesced: a reader that was not scheduled
  sees the latest state and a `seq` gap, and should re-sync.

### Provider interface

Providers are plain C, callable from Objective-C. A provider registers a
service with a method table and callbacks:

```c
struct hostbus_service_ops {
    int  (*open)(void *ctx, struct hostbus_chan *chan, const char *method,
                 const void *params, size_t len);
    void (*request)(void *ctx, struct hostbus_chan *chan, uint32_t id,
                    const char *method, const void *params, size_t len);
    void (*data)(void *ctx, struct hostbus_chan *chan, const void *buf,
                 size_t len, bool eof);
    void (*writable)(void *ctx, struct hostbus_chan *chan);
    void (*cancel)(void *ctx, struct hostbus_chan *chan, uint32_t id);
    void (*close)(void *ctx, struct hostbus_chan *chan, int reason);
    void (*lifecycle)(void *ctx, int event);
};
```

All callbacks run on the single bus thread, in frame order per channel, with no
bus lock held. They must return quickly; a provider with slow work moves it to
its own queue and answers later. `open` returning 0 accepts the channel (for a
call, a reply is then expected); a negative errno refuses it. `close` is called
exactly once for every channel whose `open` returned 0.

Functions for providers, safe from any thread, never blocking:

| Function | Effect |
|---|---|
| `hostbus_reply(chan, id, buf, len)` | answer a call (`id` 0) or a request |
| `hostbus_fail(chan, id, errno, code, message)` | error answer |
| `hostbus_send(chan, buf, len)` | `DATA`; returns bytes accepted or `-EAGAIN` |
| `hostbus_send_eof(chan)` | half-close provider-to-guest data |
| `hostbus_emit(chan, json, len)` | `EVENT`; whole event or `-EAGAIN` |
| `hostbus_ack(chan, n)` | return guest credit (manual-credit services) |
| `hostbus_close(chan, errno)` | end the channel |
| `hostbus_chan_retain` / `hostbus_chan_release` | keep a channel past a callback |
| `hostbus_chan_set_data` / `hostbus_chan_data` | provider state per channel |
| `hostbus_chan_caller(chan)` | the credentials that opened the channel |

### Locking

Lock order, outermost first:

1. existing `poll->lock` (taken by `poll_wait` before it calls the device's
   `poll` operation);
2. `hostbus` connection-list lock;
3. connection lock (`conn->lock`); `wait_for` on it may take
   `current->sighand->lock` inside, as for other device waits;
4. bus work-queue lock and deferred-decision lock (leaves).

`poll_wakeup` is always called with no bus lock held. Provider callbacks run
with no bus lock held, so a provider may hold its own lock while calling
`hostbus_*` functions (provider lock, then connection lock), but must not call
them from inside another kernel lock. The service registry is append-only and
read without locks.

### Limits of version 1

Services can be registered at any time but not removed. The initial window is
fixed per protocol version. The policy hook identifies the guest process that
wrote the frame; for the SSH agent that is `termios ssh-agent`, not the
program connected to its socket. A `cancel` callback can name a request the
provider never received when the cancel overtook a deferred decision;
providers ignore unknown ids. No bus-wide memory cap exists beyond the
per-connection bounds; the guest's descriptor limit bounds the number of
connections.

## Guest use

The programs `termios-bus` (C, static musl build), run as `termios bus`, and
`termios-bus.sh` (BusyBox shell, JSON calls only) are built from
`tools/guest/termios-bus/`:

```sh
termios bus list
termios bus call test.echo ping '{"a":1}'
printf 'raw' | termios bus call -b SERVICE METHOD > reply.bin
termios bus stream SERVICE METHOD < input > output
termios bus listen -n 10 SERVICE METHOD '{"interval_ms":100}'
termios bus -t 5 call SERVICE METHOD     # host timeout and client deadline
```

`stream` half-closes the channel at end of standard input and exits after the
host half-closes. `listen` prints one JSON line per event. `SIGINT` and
`SIGTERM` send `CANCEL` or `CLOSE` before exit. `TERMIOS_BUS` overrides the
device path.

| Exit status | Meaning |
|---|---|
| 0 | success |
| 1 | service or provider error (error JSON on standard error) |
| 2 | usage or invalid name |
| 69 | device missing, unknown service or method |
| 77 | refused by policy |
| 124 | timeout |
| 130 / 143 | interrupted by `SIGINT` / `SIGTERM` |

C programs include `termios_bus.h`: `tb_open`, `tb_call`, `tb_open_chan`,
`tb_send`, `tb_recv` and the frame encoders. The kernel compiles the same
header with `TERMIOS_BUS_WIRE_ONLY`, so both sides share one wire definition.

## SSH key agent

The `ssh-agent` service implements the subset of the agent protocol that
OpenSSH uses: `REQUEST_IDENTITIES` and `SIGN_REQUEST` (flags accepted; they
only select RSA hashes), with `FAILURE` for everything else, including
extensions such as `session-bind@openssh.com`. Each agent message is one
`BINARY` call whose method is named by the message type
(`request-identities`, `sign`, `message`), so the policy hook sees every
signature as `ssh-agent sign`. The service checks that the method matches the
message type before handling it.

In the guest, `termios ssh-agent` listens on a Unix socket, prints
`SSH_AUTH_SOCK` and `SSH_AGENT_PID` lines like `ssh-agent(1)`, and forwards each
message over the bus; a refused or failed call is answered with `FAILURE`.

```sh
eval "$(termios ssh-agent)"
ssh-add -l
git -c gpg.format=ssh -c user.signingkey="$(ssh-add -L | head -1)" commit -S
```

The protocol code (`tests/arm64/hostbus/agent-proto.c`) takes its keys from a
`struct agent_backend` (`count`, `key`, `sign`). The test backend holds a
software P-256 and Ed25519 key generated with the host's libcrypto
(`agent-openssl.c`).

### Secure Enclave backend (application side, not implemented)

An application backend follows the same interface:

- **Keys.** `SecKeyCreateRandomKey` with `kSecAttrTokenIDSecureEnclave`,
  `kSecAttrKeyTypeECSECPrimeRandom`, 256 bits, and access control
  `kSecAccessControlPrivateKeyUsage | kSecAccessControlBiometryCurrentSet`
  (or `.userPresence`). The public key from `SecKeyCopyExternalRepresentation`
  is the 65-byte point for the `ecdsa-sha2-nistp256` blob. Only P-256 is
  possible; keys are re-enrollable because their survival across reinstalls
  is not documented.
- **Signing.** `SecKeyCreateSignature` with
  `kSecKeyAlgorithmECDSASignatureMessageX962SHA256` returns DER; convert `r`
  and `s` to SSH `mpint`s as the test backend does.
- **Prompting.** The signature call shows the biometric prompt, so it must not
  run on the bus thread: `open` returns 0 at once, the work moves to the
  provider's queue, and `hostbus_reply` answers later. Alternatively the
  application policy returns `HOSTBUS_DEFER` for `ssh-agent sign` and calls
  `hostbus_policy_complete` after its own prompt, which shows the caller's
  executable path.
- **Cancellation.** `cancel` invalidates the `LAContext`, so a guest `CANCEL`
  or timeout dismisses the prompt.

## Application integration

The iOS application does not use the bus yet. To expose real services:

1. Add `kernel/hostbus.c` to the Xcode project only if the `libish` Meson
   build is bypassed; the Meson source list already includes it.
2. During startup, before the first guest thread runs, in the code that
   registers `/dev/clipboard`: call `hostbus_init()` and create
   `/dev/termios-bus` with `generic_mknodat(AT_PWD, "/dev/termios-bus",
   S_IFCHR|0666, dev_make(DYN_DEV_MAJOR, DEV_HOSTBUS_MINOR))`.
3. Install the permission system with `hostbus_set_policy` (prompts through
   `HOSTBUS_DEFER`) and an audit sink with `hostbus_set_audit`. Without a
   policy every request is denied.
4. Register providers with `hostbus_register`: a static method table and
   callbacks that hand work to a dispatch queue and answer with the
   `hostbus_*` functions.
5. Call `hostbus_suspend()` and `hostbus_resume()` from the scene lifecycle.
6. Ship the programs `termios-bus`, `termios-bus.sh` and `termios-ssh-agent` in the root
   file system.

## Tests

`tests/arm64/hostbus/run.sh` has four modes; the workflow
`.github/workflows/hostbus-tests.yml` runs all of them.

| Mode | Where | Covers |
|---|---|---|
| `native` | any Linux host, with address, undefined-behaviour and thread sanitizers in CI | wire format, admission, slots, credit, cancellation, timeouts, deny and defer policy, events, lifecycle, teardown, concurrent connections, agent framing, a deterministic fuzzer, and the client tool through a pseudo-terminal bridge |
| `linked` | AArch64 Linux | the unit tests and fuzzer against the real `libish.a` |
| `prepare` | AArch64 Linux with `sudo` | Alpine root file system with OpenSSH; static guest programs built in an Alpine chroot |
| `guest` | AArch64 Linux | under the emulator: ordering, cancellation, a slow reader against a flooding provider, six concurrent processes, fork inheritance, `O_CLOEXEC`, `SIGKILL` of a process with open channels, `poll`, `EINTR`, latency and throughput; the `termios bus` command line and shell fallback; the SSH agent with `ssh-add -l`, `ssh-keygen -Y sign` and verify, a login to an sshd on the runner, policy records for every signature, and policy denial |

The fake providers (`test-providers.c`) and the policy that records decisions
are linked only into the test command line built by `run.sh guest`, which
compiles `main.c` with `ISH_HOSTBUS_TEST_PROVIDERS`. Normal builds register the
device and the `bus` service only.
