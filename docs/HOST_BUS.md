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
- **Work items.** `OPEN`, `REQUEST` and `DATA` frames each queue one work item
  for the bus thread; a connection holds at most 256, including items waiting
  behind a consent decision. `DATA` with no payload and no `EOF` flag is a
  protocol error.
- **Writes.** When every reply slot or work item is taken, a call, request or
  data frame is left unconsumed: `write` blocks, or returns `EAGAIN` with
  `O_NONBLOCK`, or returns the bytes of the frames before it. A frame that
  cannot be admitted in the write that began it is handed back the same way,
  so a byte count `write` reported is never left waiting. Frames that need no slot (`DATA`,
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
struct hostbus_caller { int32_t pid; uint32_t uid, gid; char exe[256]; uint64_t conn_id; };
struct hostbus_policy_request {
    const struct hostbus_caller *caller;
    const char *service, *method;
    const char *operation;      // "open", "call" or "request"
    const char *request;        // method named by a REQUEST, else NULL
    uint64_t token;             // for hostbus_policy_complete
    const void *params;         // the OPEN or REQUEST params, for the prompt
    size_t params_len;
    bool binary;
};
typedef int (*hostbus_policy_fn)(void *ctx, const struct hostbus_policy_request *req);
void hostbus_set_policy(hostbus_policy_fn fn, void *ctx);
int hostbus_policy_complete(uint64_t token, int decision);
```

The callback returns `HOSTBUS_ALLOW`, `HOSTBUS_DENY` or `HOSTBUS_DEFER`. Defer
lets the application show a prompt without blocking any thread: it later calls
`hostbus_policy_complete(token, decision)` from any thread, even before the
callback has returned (the work item is parked before the callback runs). Frames for that
channel wait behind the decision, and cancel and timeout still apply. The
caller fields are taken when the guest writes the frame: thread-group id,
effective uid and gid, and the executable path of the writing process.
`conn_id` names the connection (one `open` of the device), so a provider can
tie the calls of one client together. The params are valid during the call
only; a policy that defers copies what it needs.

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
- **frames and processes**: the process that writes the first byte of a frame
  must write the rest of it; a frame completed by another process breaks the
  connection. The policy therefore names the process that began the frame.
- **close while blocked**: closing the descriptor wakes every thread blocked
  in `read` or `write` on it, which return `EBADF`; the close waits until they
  have left before the connection is freed.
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

The programs `termios-bus` (C), run as `termios bus`, and `termios-bus.sh`
(BusyBox shell, JSON calls only) come from `tools/guest/termios-bus/`:

```sh
termios bus list
termios bus call SERVICE METHOD '{"a":1}'
printf 'raw' | termios bus call -b SERVICE METHOD > reply.bin
termios bus stream SERVICE METHOD < input > output
termios bus listen clipboard changes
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
| 69 | device missing, unknown service or method, or the compiled client is needed |
| 77 | refused by policy |
| 124 | timeout |
| 130 / 143 | interrupted by `SIGINT` / `SIGTERM` |

C programs include `termios_bus.h` (installed in `/usr/local/include`):
`tb_open`, `tb_call`, `tb_open_chan`, `tb_send`, `tb_recv` and the frame
encoders. The kernel compiles the same header with `TERMIOS_BUS_WIRE_ONLY`, so
both sides share one wire definition.

### How the tools reach the guest

The app installs them through the root file system overlay
(`app/RootfsPatch.bundle`, manifest version 15) as source plus scripts:

| Guest path | Content |
|---|---|
| `/usr/local/bin/termios-bus` | dispatcher: runs the compiled client; without one, `list` and `call` use the shell client |
| `/usr/local/bin/termios-ssh-agent` | dispatcher for the agent shim |
| `/usr/local/bin/termios-bus-build` | builds both programs into `/usr/local/libexec/termios-bus` |
| `/usr/local/share/termios-bus/termios-bus.sh` | the shell client |
| `/usr/local/src/termios-bus/` | the C sources |
| `/usr/local/include/termios_bus.h` | the C header |

The programs are built on first use with the guest's own compiler
(`apk add build-base`); a dispatcher builds them by itself when a compiler is
installed. Without a compiler, `termios bus list` and `termios bus call`
still work through the shell client; `stream`, `listen`, `call -b` and the SSH
agent print the build command and exit with 69.

This delivery was chosen over building binaries in CI because the app is
built on macOS, which has no Linux musl toolchain without third-party
packages, and the build workflow belongs to the app build, not to this
feature; binaries are not committed. Building in the guest also matches the
guest's own C library exactly. A later step can cross-compile in the app
build with Alpine's `musl-dev` package and an LLVM linker, and ship the
binaries in the overlay without changing the dispatchers. The overlay copies of
the sources must equal `tools/guest/termios-bus/`; `run.sh native` checks it.

## Services in the app

`app/HostBus.m` maps every (service, method) to a capability of the
[permission broker](GUEST_POLICY.md) with the table in `app/HostBusCore.c`.
Anything not in the table is denied and logged.

| Service | Method | Kind | Broker capability | Rule |
|---|---|---|---|---|
| `clipboard` | `changes` | events | `clipboard.read` | the broker decides; then only with a standing grant |
| `ssh-agent` | `request-identities` | call | `ssh.sign` | no prompt while `ssh.sign` is not off: public keys only |
| `ssh-agent` | `session-bind` | call | `ssh.sign` | no prompt while `ssh.sign` is not off: names the server of a login |
| `ssh-agent` | `message` | call | `ssh.sign` | no prompt while `ssh.sign` is not off: every other message is refused |
| `ssh-agent` | `sign` | call | `ssh.sign` | the broker decides, every time, unless the key's approval window is open |

The first step runs on the bus thread without a prompt
(`hb_policy_step`): a capability that is off, or safe mode, refuses at once,
approval windows included, so with the defaults nothing reaches the SSH agent.
Requests that need the broker are deferred: one serial queue calls
`guest_policy_request_for`, which may show the consent prompt and wait, then
completes the decision, so neither the bus thread nor the app's shared worker
threads wait for a prompt. At most 16 requests wait for a decision across all
connections; more are refused at once, since each holds its frame's params in
the kernel until it is decided. The prompt names the calling program by its
executable path and pid (from the kernel, as the program's file is named) and
shows the request in plain words, then what the provider adds (key, server,
host key), one labelled row each. A request the provider would refuse anyway
(a malformed or unknown key, a signature for another login) is refused
without a prompt.

Audit records go to the activity log for what the broker does not record
itself: requests allowed without a broker request, refusals, and channels
that carried guest data or ended with an error.

**Lifecycle.** Leaving the screen counts as a suspension only when the
keep-alive coordinator holds nothing (`keepalive_held()`); then providers and
`bus lifecycle` listeners get `suspend`, and `resume` when Termios returns. A
freeze the coordinator's gap detector finds while the app was supposed to be
held is reported on thaw as a suspend and a resume.

### Clipboard

Reading and replacing the clipboard are `termios clipboard`'s
([Clipboard](GUEST_COMMANDS.md#clipboard)), with its images, its
terminal-safe output and the `xclip`, `wl-paste` and `pbpaste` launchers; the
bus has no second way to the clipboard's contents. It adds change notices:

| Method | Params | Result |
|---|---|---|
| `changes` | none | one event `{"change": N, "has_text": BOOL}` per change |

A notice tells a program that something was copied and whether it is text, as
`termios clipboard types` does, so it needs `clipboard.read`, the capability
`termios clipboard get` asks for. The channel stays open, so it needs a
standing grant: "Allow for This Session" at the default level, or `always`.
At `ask`, or after "Allow Once", the channel is refused. Before each notice
the grant is checked again; once it is gone (the session cleared, the level
lowered, safe mode on) the channel ends with `denied`.

Change detection reads only the change count, which shows no paste prompt.
Changes made by other apps are noticed within a second while Termios is
active and when it becomes active again. A reader that falls behind gets the
latest change, not every one.

```sh
termios bus listen clipboard changes | while read -r change; do
    termios clipboard get
done
```

## SSH key agent

The `ssh-agent` service implements the part of the agent protocol that OpenSSH
uses: `REQUEST_IDENTITIES`, `SIGN_REQUEST` (flags accepted; they only select
RSA hashes) and the `session-bind@openssh.com` extension, with `FAILURE` for
everything else. Each agent message is one `BINARY` call whose method is named
by the message type, so the policy sees every signature as `ssh-agent sign`;
a message sent under another method is refused without signing.

In the guest, `termios ssh-agent` listens on a Unix socket, prints
`SSH_AUTH_SOCK` and `SSH_AGENT_PID` lines like `ssh-agent(1)`, and forwards each
message. A refused or failed call is answered with `FAILURE`.

```sh
termios ssh-key create github            # consent, then Face ID or the passcode
termios ssh-key public github            # add this line to the git host
eval "$(termios ssh-agent)"
ssh -T git@github.com
git -c gpg.format=ssh -c user.signingkey="key::$(termios ssh-key public github)" commit -S
```

### Keys

`termios ssh-key` manages the keys:

| Action | Consent | Output |
|---|---|---|
| `create NAME [--approve-for MINUTES] [--biometry-only]` | `ssh.key` prompt, then device owner authentication | the public key line |
| `list [--json]` | none | name, fingerprint, policy, storage |
| `public NAME` | none | `ecdsa-sha2-nistp256 AAAA… NAME@termios` |
| `policy NAME ask\|window:MINUTES` | `ssh.key` prompt and authentication | |
| `delete NAME` | `ssh.key` prompt and authentication | |

Keys are P-256 keys created in the Secure Enclave
(`kSecAttrTokenIDSecureEnclave`) with private-key usage access control; the
private key cannot be read, exported or copied, by the guest or by Termios.
The access control is a deliberate choice per key:

- **Default, `kSecAccessControlUserPresence`**: Face ID, Touch ID or the
  device passcode. A key keeps working when faces or fingers are enrolled
  again, and when biometry fails (a mask, gloves). Anyone who knows the
  passcode and holds the unlocked phone can approve a signature.
- **`--biometry-only`, `kSecAccessControlBiometryCurrentSet`**: only the
  faces or fingers enrolled when the key was made. No passcode fallback;
  enrolling a new face or finger makes the key unusable for good, which
  protects it against someone who learnt the passcode and added their own
  face.

The access class is `kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly`: a
device without a passcode cannot create keys (`termios ssh-key create` says
so), removing the passcode deletes them, and they are usable only while the
phone is unlocked. While the phone is locked a signature fails and the agent
answers `FAILURE`; the consent prompt is not shown in the background either.

Keys live in the app's default Keychain access group, which is tied to the
signing team and bundle identifier. Reinstalling Termios under another signing
identity, which free developer signing and re-signing by sideloading tools
do, loses access to every key, by design. Keys are not in backups and cannot
be restored or moved to another phone: keep another way into each server, and
treat a key as replaceable.

### Signing

`ssh.sign` and `ssh.key` are off by default: until the user turns them on
in the permission settings (`termios permissions open`), which needs Face ID,
Touch ID or the passcode, no program can list the keys, name a server or ask
for a signature, and `termios ssh-key create` is refused. Safe mode turns
both off again.

Each signature needs, in this order:

1. **A consent tap** in the broker's prompt (capability `ssh.sign`, which can
   be set to `ask` or `off` only, never `session` or `always`). The prompt
   names the program, the key and its fingerprint, and the server when ssh
   sent a session-bind.
2. **User presence** through the system prompt for the key, whose reason
   names the key and the server, for example "sign in to github.com with SSH
   key github". Face ID shows the reason only when it falls back to the
   passcode.

A key's policy can open an approval window: `window:N` (1 to 5 minutes) means
that after one signature approved in both steps, signatures with that key
skip both prompts for N minutes, by reusing the evaluated authentication
context; the default is `ask`, every time. The window ends early when the key's
policy changes, when it is deleted, or when Termios is suspended. A window
skips prompts only: safe mode or `ssh.sign` set to `off` still refuses. Face ID on
its own is passive (looking at the phone is enough), which is why the
consent tap comes first unless a window is open.

`CANCEL` or a timeout from the guest, or the end of the agent client's
connection, invalidates the authentication context, which dismisses the
system prompt; the signature then fails.

### Which server

ssh sends `session-bind@openssh.com` after key exchange with the server's host
key, the session identifier and the server's signature over it. The shim
forwards it with a host name hint, the first name of the matching line in the
guest's `~/.ssh/known_hosts` or `/etc/ssh/ssh_known_hosts` (hashed entries
are skipped). The provider:

- verifies the server's signature over the session identifier for ECDSA
  (P-256, P-384, P-521) and RSA (`rsa-sha2-256`, `rsa-sha2-512`) host keys
  with the Security framework; a bad signature refuses the binding. Ed25519
  host keys are shown as "not checked": the Security framework has no
  Ed25519, and CryptoKit's is Swift-only;
- shows the host key fingerprint (`SHA256:…`, as `ssh-keygen -l` prints it)
  and whether Termios has seen it before (a list of fingerprints in the app's
  Application Support folder, outside the guest's reach);
- shows the host name as the guest's claim: a program can write any name
  into `known_hosts`, while the fingerprint is what a server cannot forge.

Bindings are kept per bus connection (`conn_id`), and the shim opens one
connection per agent client, so a signature is matched with the session-bind
of the same ssh process. On a connection with a binding, the data to sign must
start with that session's identifier, as SSH user authentication data does;
any other signature is refused without a prompt, as OpenSSH's own agent
refuses it, so the server a prompt names is the one the signature logs in to.
`ssh-keygen -Y sign` sends no session-bind; its prompt says the server is not
named. Session-binds need no prompt, so what a program can make the app keep
from them is bounded: the bindings of the 64 most recent connections (an hour
at most) and the 512 most recently seen host key fingerprints.

### Simulator

The simulator has no Secure Enclave. Simulator builds create software keys
in the Keychain instead, without access control, shown as
`simulator-software` in `termios ssh-key list` and with a `-simulator`
comment. Device builds contain no software-key path; CI checks both objects.

## Tests

`tests/arm64/hostbus/run.sh` has four modes; the workflow
`.github/workflows/hostbus-tests.yml` runs all of them and compiles the app
files for the device and simulator SDKs.

| Mode | Where | Covers |
|---|---|---|
| `native` | any Linux host, with address, undefined-behaviour and thread sanitizers in CI | wire format, admission, slots, credit, cancellation, timeouts, deny and defer policy, events, lifecycle, teardown, concurrent connections, agent framing, a deterministic fuzzer, the client tool through a pseudo-terminal bridge, and the app's pure code: policy table and its first step against the broker's defaults, levels and safe mode, the session identifier check, SHA-256 and fingerprints (checked against `ssh-keygen -l`), DER and SSH signature encodings, RSA key encoding, session-bind parsing, key names and policies |
| `linked` | AArch64 Linux | the unit tests and fuzzer against the real `libish.a` |
| `prepare` | AArch64 Linux with `sudo` | Alpine root file system with OpenSSH and the overlay's files; the tools built by the overlay's `termios bus-build` in an Alpine chroot |
| `guest` | AArch64 Linux | under the emulator: ordering, cancellation, a flooding provider against a slow reader, six concurrent processes, fork inheritance, `O_CLOEXEC`, `SIGKILL` with open channels, `poll`, `EINTR`, latency and throughput; the command line, the dispatcher without a compiled client and the shell client; the SSH agent with `ssh-add -l`, `ssh-keygen -Y sign` and verify, a login with strict host key checking to an sshd on the runner, a verified session-bind with the known_hosts name, the login's signature carrying the bound session's identifier, policy records for every signature, and policy denial |

The broker side, `guest_policy_request_for` with the SSH capabilities and a
clipboard grant shared with `termios clipboard`, is tested by
`tests/policy/policy-broker.m` (macOS, in the policy tests).

The test key store (`agent-openssl.c`) converts signatures with the app's own
code (`hb_ecdsa_der_to_ssh`, `hb_p256_blob`), so the login covers it. The fake
providers and the recording policy are linked only into the test command line
built by `run.sh guest`, which compiles `main.c` with
`ISH_HOSTBUS_TEST_PROVIDERS`. Normal command-line builds register the device and
the `bus` service only.

## Checks on a device

Nothing in the app part has run on an iPhone. To check, with Termios signed
for the device and a passcode set:

1. `apk add build-base openssh-client && termios bus-build`, then
   `termios bus list`: `clipboard` and `ssh-agent` are listed.
   `termios ssh-key create test` and `ssh-add -l` under `termios ssh-agent`
   are refused while `ssh.key` and `ssh.sign` are off (the default); turn
   both to "Ask every time" in the permission settings, which asks for Face
   ID or the passcode.
2. `termios ssh-key create test`: the consent prompt, then device owner
   authentication; a public key line is printed. `termios ssh-key list` shows
   `secure-enclave`.
3. Add the public key to a git host. `eval "$(termios ssh-agent)"`, then
   `ssh -T git@github.com`: the consent prompt names the key, the server
   (`github.com` once it is in `known_hosts`), the host key fingerprint
   (Ed25519: "not checked") and "first time seen"; after Allow, Face ID or the
   passcode; the host greets the key. Repeat: "seen before".
4. `git push` over SSH to a repository: one consent and one Face ID per
   connection.
5. Deny path: Deny in the consent prompt; ssh reports the agent refused and
   falls back to other methods. Cancel path: start `ssh`, then Ctrl-C while
   Face ID shows; the system prompt disappears.
6. `termios ssh-key policy test window:2`, sign twice within two minutes: the
   second signature shows no prompt. Check after three minutes: both prompts
   again. Check that leaving Termios without keep-alive ends the window.
7. Lock the phone during a running `ssh` with keep-alive on: a signature
   fails while locked, and works again after unlocking.
8. A device without a passcode: `termios ssh-key create` refuses with the
   passcode message.
9. `termios bus listen clipboard changes`: the prompt for `clipboard.read`;
   "Allow Once" ends the channel with `denied`, "Allow for This Session"
   keeps it. Copy text in another app: one event within a second of
   returning to Termios. Then set "Read the clipboard" to Off in the
   permission settings: the channel ends with `denied`.
10. Reinstall Termios under another signing team: `termios ssh-key list` is
    empty.

Also to confirm on a device: that reusing an evaluated context really skips
the system prompt for a Secure Enclave key, and that the reason string appears
in the passcode fallback.
