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
  It needs no permission because it tells a program nothing new:
  `/run/termios/events.log` and `termios keepalive wait-event` already give
  every guest program the app's `foreground`, `background` and `resume`
  events ([Events](BACKGROUND.md#events)). Nothing in Termios uses it; it is
  kept for guest programs that pause work while the app is suspended.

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
providers ignore unknown ids.

### Memory across connections

One byte budget of 8 MiB covers every connection together: assembly
buffers, work-item payloads, queued frames, and 16 KiB charged for each open
connection. Past it, `open` fails with `ENFILE`, and a frame that would need a
new assembly buffer is handed back unconsumed: `write` returns `EAGAIN` with
`O_NONBLOCK`, or the bytes before it, or waits (looking again every 10 ms,
since memory freed on another connection does not wake it). Frames without a
payload (`CANCEL`, `CLOSE`, `CREDIT`) always pass. Provider frames and work
items made from an already assembled frame are charged but never refused, so a
reply never fails for lack of budget; each connection's own bounds above
limit them. Every charge is given back when its buffer, item or frame is
freed (`hostbus_bytes_in_use`; the unit test and the fuzzer check that it
returns to zero).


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
| `/usr/local/bin/termios-bus` | dispatcher: runs the compiled client when it matches the installed sources; otherwise `list` and `call` use the shell client |
| `/usr/local/bin/termios-ssh-agent` | dispatcher for the agent shim, which runs only when it matches the installed sources |
| `/usr/local/bin/termios-bus-build` | builds both programs into `/usr/local/libexec/termios-bus` and records `sources.sha256` there |
| `/usr/local/share/termios-bus/termios-bus.sh` | the shell client |
| `/usr/local/src/termios-bus/` | the C sources |
| `/usr/local/include/termios_bus.h` | the C header |

The programs are built on first use with the guest's own compiler
(`apk add build-base`); a dispatcher builds them by itself when a compiler is
installed. `termios bus-build` writes a SHA-256 of the three sources beside the
programs, and the dispatchers run a program only while that hash matches the
sources the overlay installed: after a Termios update that changes them, they
rebuild (with a compiler) or refuse with the rebuild command. Without a
compiler, `termios bus list` and `termios bus call` still work through the
shell client; `stream`, `listen`, `call -b` and the SSH agent print the build
command and exit with 69.

The programs, the hash and the sources are root-owned files in the guest
(`termios bus-build` refuses to run when it cannot write there). A program
running as root in the guest can replace any of them, and a replaced shim
keeps running until the next rebuild. That gives it nothing it lacks
otherwise: a guest program can open `/dev/termios-bus` and ask the SSH agent
directly, and every request passes the same policy and prompts.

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
| `ssh-agent` | `sign` | call | `ssh.sign` | the broker decides, every time ([SSH key agent](#ssh-key-agent)) |

The first step runs on the bus thread without a prompt
(`hb_policy_step`): a capability that is off, or safe mode, refuses at once,
so with the defaults nothing reaches the SSH agent. Nothing skips the broker
after that. A request the provider would refuse anyway (malformed, an unknown
key, data it never signs, a server key that does not match its pinned name)
is refused without a prompt.

Requests that need the broker are deferred and decided on worker threads,
never on the bus thread or the app's shared queues, by
`guest_policy_request_for`:

- **Who asks.** The prompt names the program by the executable path and pid
  the kernel recorded for the frame. That is the file's name in the guest, so
  a program can name itself anything. Behind the SSH agent socket it reads
  "through the SSH agent socket (the program that asked cannot be
  identified), carried by `/usr/local/libexec/termios-bus/termios-ssh-agent`
  (pid N)": the shim forwards for every client of its socket.
- **Per program.** A program is its executable path, so every fork and
  connection of one program shares its limits; a process is its pid and
  executable path. A program is **known** once Termios first saw it five
  minutes ago (`HB_PROGRAM_SETTLE_SECONDS`) or allowed one of its requests;
  a name not seen before is **new**. Each process has at most one request
  waiting for a decision; one program holds at most 8 of the 16 places, new
  programs together at most 8, and the last place is kept for a known
  program with nothing waiting (`hb_admit`). A known program's cooldown after
  a denial or a timeout (30 seconds) and its prompt rate (3 at once, then one
  each 10 seconds) are its own; all new programs share one such bucket, so a
  program that copies itself under new names gains no prompts by it. A shared
  backstop bounds all programs together (10 prompts at once, then one each 2
  seconds), and its last prompt is kept for a program that has not prompted
  in the last minute.
- **Order.** Requests are decided one at a time: known programs before new
  ones; among known programs, that of the program served least recently,
  then of its least recently served process, then the oldest; new programs
  oldest first (`hb_pick_next`). A known program that has not asked
  recently, the user's `ssh` through the agent socket included, waits behind
  at most the prompt that is open, however many connections, forks or copies
  another program uses. A prompt says how many other requests are waiting.
  The broker also waits for a prompt of a guest command no longer than such a
  prompt may stay open by itself (60 seconds). A request whose program
  canceled, closed its connection or exited is dropped before its prompt, and
  an open prompt for it is dismissed (`hostbus_policy_waiting`).
- **Limits.** The kernel records no process start time, so a pid reused by
  the same program counts as that program. Every client of the SSH agent
  socket shares the shim's program; within it, the oldest request goes first.
  Termios remembers the 256 programs seen most recently. A root guest can
  deny service in many ways; these rules keep one program from doing it by
  opening connections or copying itself.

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
standing grant: "Allow All Programs for Now" at the default level, or `always`.
At `ask`, or after "Allow Once", the channel is refused. Before each notice
the grant is checked again; once it is gone (Termios went to the background,
15 minutes passed without a clipboard read under it, the session was cleared,
the level lowered, safe mode on) the channel ends with `denied`.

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
message. A refused or failed call is answered with `FAILURE`, and the
reason Termios gives goes to the agent's standard error. The socket is mode
0600 in a directory of mode 0700 (`XDG_RUNTIME_DIR` when it is the user's own
private directory, otherwise a new directory under `TMPDIR` or `/tmp`), so
only processes of the user who started the agent can use it, and any of them
can: Termios cannot tell which one asked.

```sh
termios ssh-key create github            # consent, then Face ID or the passcode
termios ssh-key public github            # add this line to the git host
eval "$(termios ssh-agent)"
ssh -T git@github.com
termios ssh-key policy github sshsig:git # only to sign git commits with it
git -c gpg.format=ssh -c user.signingkey="key::$(termios ssh-key public github)" commit -S
```

### Keys

`termios ssh-key` manages the keys:

| Action | Consent | Output |
|---|---|---|
| `create NAME [--biometry-only]` | `ssh.key` prompt, then device owner authentication | the public key line |
| `list [--json]` | none | name, fingerprint, `sshsig:off` or `sshsig:` and its namespaces, storage |
| `public NAME` | none | `ecdsa-sha2-nistp256 AAAA… NAME@termios` |
| `policy NAME sshsig:off\|sshsig:NAMESPACE[,NAMESPACE…]` | `ssh.key` prompt and authentication | |
| `delete NAME` | `ssh.key` prompt and authentication | |
| `forget-host HOST` | `ssh.key` prompt and authentication | |

`list` and `public` show public data and need no permission.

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

Keys, their settings and the pinned host keys live in the app's own Keychain
access group (its application identifier, `TEAM.BUNDLE`), named in every
query. Reinstalling Termios under another signing identity, which free
developer signing and re-signing by sideloading tools do, loses access to
every key, by design. Keys are not in backups and cannot be restored or moved
to another phone: keep another way into each server, and treat a key as
replaceable.

**Container apps.** When Termios runs inside another app, such as
LiveContainer, the Keychain is that app's and every app it hosts shares it: a
hosted app could add its own keys under Termios's names, or ask for Termios's
keys (their own access control still applies). Termios checks at run time
that its application identifier is its own bundle identifier's and that the
access group can be written; otherwise `termios ssh-key create` refuses and no
key is offered or used. On a device, only keys in the Secure Enclave are
offered; a software key under Termios's names could only come from another
app. The check cannot tell a container app that presents Termios's own
identifiers.

### Signing

`ssh.sign` and `ssh.key` are off by default: until the user turns them on
in the permission settings (`termios permissions open`), which needs Face ID,
Touch ID or the passcode, no program can list the keys, name a server or ask
for a signature, and `termios ssh-key create` is refused. Safe mode turns
both off again.

**What may be signed.** The agent parses the data of every signature request
(`agent_classify_sign_data` in `app/HostBusAgentProto.c`) and signs only:

- **An SSH login**: user authentication data for the `publickey` method
  (RFC 4252, section 7: session identifier, user name, service
  `ssh-connection`, the key) or its host-bound variant
  (`publickey-hostbound-v00@openssh.com`, which also names the server's host
  key). Only on a connection whose session-bind has the same session
  identifier (and, host-bound, the same host key), for this key and
  `ecdsa-sha2-nistp256`.
- **An SSHSIG document** (`ssh-keygen -Y sign`, git commit and tag signing),
  only in a namespace the key's policy names: `sshsig:git` for git commits
  and tags, `sshsig:git,file` to add `ssh-keygen -Y` files. Up to 4
  namespaces of `[a-z0-9._@-]`; off by default. A setting stored as
  `sshsig:on` by an earlier build reads as `sshsig:git`.

Anything else, and any login without a matching session-bind, is refused
without a prompt.

**What an approval allows.** The prompt says it in one row:

- a login: "this program may log in as USER to github.com (known key), once",
  or "… to the server holding host key SHA256:…, once";
- a document: "one signature over a document, not a login, in namespace
  "git" (a git commit or tag)".

Approving lets that program do, once, what the key can do on that server: a
login with a key that GitHub accepts reaches every repository the key
reaches. Prefer a key per purpose: a login key added as a deploy key to one
repository (or to a separate machine account), and a separate key with
`sshsig:git` and no login rights for signing commits.

Each signature needs, in this order:

1. **A consent tap** in the broker's prompt (capability `ssh.sign`, which can
   be set to `ask` or `off` only, never `session` or `always`). The prompt
   names the program, the key and its fingerprint, what the approval allows,
   and the server (see below).
2. **User presence** through the system prompt for the key, with a new
   authentication context every time. Its reason names the server only when
   the server's key is pinned ("sign in to github.com with SSH key github");
   otherwise "sign in to an unverified server with SSH key github", or "sign
   a document with SSH key github". Face ID shows the reason only when it
   falls back to the passcode.

There are no approval windows: nothing reuses an authentication context, and
no signature skips either step. A stored key setting from an earlier build
that names a window (`window:N`) is read as no window.

`CANCEL` or a timeout from the guest, or the end of the agent client's
connection, invalidates the authentication context, which dismisses the
system prompt; the signature then fails. A program that stops waiting before
its consent prompt appears gets none.

### Which server

ssh sends `session-bind@openssh.com` after key exchange with the server's host
key, the session identifier and the server's signature over it. The shim
forwards it with a host name hint, the first name of the matching line in the
guest's `~/.ssh/known_hosts` or `/etc/ssh/ssh_known_hosts` (hashed entries
are skipped).

The provider verifies the server's signature over the session identifier for
every key type: Ed25519 with CryptoKit (`app/HostBusEd25519.swift`), ECDSA
(P-256, P-384, P-521) and RSA (`rsa-sha2-256`, `rsa-sha2-512`) with the
Security framework (`app/HostBusVerify.m`). A bind whose signature does not
verify, or with any other key type, is refused.

A verified bind proves only that the holder of that host key signed that
session identifier. A guest program can make its own host key and sign any
session with it, so neither the bind nor the name in `known_hosts` says
which server it is. Termios names a server only from its own pins
(`app/HostBusCore.c`, `hb_server_state`), which no guest program can write:

- **Shipped pins**: the host key fingerprints github.com, gitlab.com and
  bitbucket.org publish on their own pages
  ([GitHub](https://docs.github.com/en/authentication/keeping-your-account-and-data-secure/githubs-ssh-key-fingerprints),
  [GitLab](https://docs.gitlab.com/user/gitlab_com/),
  [Bitbucket](https://support.atlassian.com/bitbucket-cloud/docs/configure-ssh-and-two-step-verification/)).
  GitHub's DSA key is left out; OpenSSH no longer accepts DSA host keys.
- **Approved pins**: a name and a host key are paired only when the user
  approves a login whose prompt showed that very key as not approved before,
  with that claimed name and a row saying approving will trust it, and the
  signature is made. They are kept in the Keychain with the day of the
  approval, at most 4 keys for each of 256 names.
  `termios ssh-key forget-host HOST` removes a name's approved keys (for a
  server whose key really changed); shipped pins cannot be removed.

The prompt's server row has three states:

| State | Server row | System prompt reason |
|---|---|---|
| The host key is pinned for a name | "Server: github.com (known key, built into Termios)", or "(known key, approved by you on 2026-12-02)" | names the server |
| The host key is not pinned | "Server key SHA256:… has not been approved before"; on its own row "Name claimed by the program: …" when there is one; and a "Trust" row: approving also trusts this key as that name from then on, and `termios ssh-key forget-host NAME` undoes it (or, without a name, that nothing is remembered) | "an unverified server" |
| The claimed name is pinned to other keys | refused before any prompt: the bind is answered with an error the agent prints, and the user gets a notice in the activity strip and log | |

The third state is what an impersonation looks like: a program that presents
its own key as github.com is refused, and a program that only makes up its
own server gets the second state, never a known name. The notice is logged
every time and flashed at most once a minute for a name, so a program cannot
wear the alarm out. The claimed name is
shown only with lowercase letters, digits and `. - _ : [ ]`, at most 64
characters (longer names are cut, marked with "...", and never looked up or
pinned); a name with any other character is shown as no name.

Binds are kept in memory only, one per bus connection (`conn_id`), for the
64 most recent connections (and at most a week: ssh keeps one agent
connection for its whole session, which may authenticate again after
hours); nothing about a bind is
written anywhere before the user approves a signature. The shim opens one
connection per agent client, so a signature is matched with the session-bind
of the same ssh process. ssh sends one session-bind per agent connection, so
a second one on a connection is a protocol error: the connection ends, and
with it every request on it.

**What a prompt showed is what is signed.** The prompt's decision carries the
exact bind (by serial), the server state and the name it displayed
(`agent_sessions_show`, keyed by the decision token the provider gets with
`hostbus_chan_policy_token`). The record is written only once the request is
admitted to wait for its decision and dropped when the decision is not to
allow, so a burst of refused requests from another program cannot push it
out (32 records, twice the requests that can wait at once). At signing (`agent_sessions_check`), the
connection's bind must be that same bind and the state and name the same as
shown; otherwise nothing is signed. A pin is made only when that prompt
showed the key as not approved before (`agent_pin_allowed`). So a program
that shows the genuine github.com prompt and then tries to rebind the same
session under its own key cannot get that key signed for or pinned.

### Simulator

The simulator has no Secure Enclave. Simulator builds create software keys
in the Keychain instead, without access control, shown as
`simulator-software` in `termios ssh-key list` and with a `-simulator`
comment. Device builds contain no software-key path; CI checks both objects.

## Tests

`tests/arm64/hostbus/run.sh` has four modes; the workflow
`.github/workflows/hostbus-tests.yml` runs all of them, compiles the app
files (and the Ed25519 Swift file) for the device and simulator SDKs, and on
macOS checks the session-bind verifier (`verify-unit.m`) against real
Ed25519, ECDSA P-256, P-384, P-521 and RSA SHA-256 and SHA-512 signatures
made with OpenSSL (`verify-vectors.h`): each verifies, and each fails with a
changed bit in the signature, the session or the key, or with another key's
signature.

| Mode | Where | Covers |
|---|---|---|
| `native` | any Linux host, with address, undefined-behaviour and thread sanitizers in CI | wire format, admission, slots, credit, cancellation, timeouts, deny and defer policy, a deferred decision dropped once its channel ends, events, lifecycle, teardown, concurrent connections, the bus-wide byte budget (open and new frames refused past it, every charge given back), agent framing, a deterministic fuzzer, the client tool through a pseudo-terminal bridge, and the app's pure code: policy table and its first step against the broker's defaults, levels and safe mode, the sign data classifier (logins, host-bound logins, SSHSIG, malformed data and random bytes), the shipped pins (and whether each is built in or approved, and when) and the three server states, host name cleaning, key policies without windows and with namespace lists, one session-bind per connection and signing only against the bind a prompt showed (the rebind-during-prompt sequence), pins only after an unknown-key prompt, the fair admission and order of waiting requests (one program flooding, another going next), the policy token a provider sees and a provider ending a connection, SHA-256 and fingerprints (checked against `ssh-keygen -l`), DER and SSH signature encodings, RSA key encoding, session-bind parsing, key names and policies |
| `linked` | AArch64 Linux | the unit tests and fuzzer against the real `libish.a` |
| `prepare` | AArch64 Linux with `sudo` | Alpine root file system with OpenSSH and the overlay's files; the tools built by the overlay's `termios bus-build` in an Alpine chroot |
| `guest` | AArch64 Linux | under the emulator: ordering, cancellation, a flooding provider against a slow reader, six concurrent processes, fork inheritance, `O_CLOEXEC`, `SIGKILL` with open channels, `poll`, `EINTR`, latency and throughput; the command line, the dispatcher without a compiled client, a build older than the installed sources refused, and the shell client; the SSH agent with its socket 0600 in a 0700 directory with `ssh-add -l`, `ssh-keygen -Y sign` and verify, a login with strict host key checking to an sshd on the runner, a verified session-bind with the known_hosts name, the login's signature carrying the bound session's identifier, policy records for every signature, and policy denial |

The broker side, `guest_policy_request_for` with the SSH capabilities, cooldowns
per program, a program that stopped waiting, and a clipboard grant shared with
`termios clipboard`, is tested by `tests/policy/policy-broker.m` (macOS, in the
policy tests); per-program cooldowns, prompt limits and the backstop also in
`tests/policy/policy-core.c`, with the flood case: one program's many
connections share one bucket, and another program still prompts.

The test agent service (`agent-service.c`) is not the app's provider: the
guest tests cover the protocol and the shim with a real OpenSSH, not the
app's signing rules, pins or prompts.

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
   `secure-enclave` and `sshsig:off`.
3. Add the public key to a git host. `eval "$(termios ssh-agent)"`, then
   `ssh -T git@github.com`: the consent prompt names the key, "log in as git
   to github.com (known key), once" and "Server: github.com (known key)",
   and the program as "through the SSH agent socket"; after Allow, Face ID or
   the passcode, whose reason (passcode fallback) names github.com.
4. `git push` twice: one consent and one Face ID each time; nothing is
   skipped.
5. Deny path: Deny in the consent prompt; ssh reports the agent refused and
   the agent prints the reason. Cancel path: start `ssh`, then Ctrl-C while
   Face ID shows; the system prompt disappears. Ctrl-C while the consent
   prompt shows: the consent prompt disappears.
6. An unknown server: `ssh` to a server not pinned: "Server key SHA256:… has
   not been approved before" and "Name claimed by the program: …"; the
   passcode fallback says "an unverified server". After an approved login,
   the next login to it shows "(known key, approved by you on DATE)". The
   first prompt says that approving trusts the key under that name.
7. Impersonation (review B2): generate a host key, bind a made-up session
   with the name `github.com` through `termios bus call -b ssh-agent
   session-bind`: refused, with a notice in the activity strip; then sign
   data starting with that session: refused, no prompt.
8. Signatures the agent never makes: `ssh-keygen -Y sign -n git` with
   `sshsig:off`: refused without a prompt; after `termios ssh-key policy test
   sshsig:git`: a prompt "one signature over a document, not a login, in
   namespace "git""; `-n file` is still refused without a prompt. A `sign`
   of arbitrary bytes on a fresh connection: refused without a prompt.
   While a sign prompt is open, a second session-bind on the same connection
   ends the connection: the prompt goes away, nothing is signed, and no host
   is pinned (review NB1).
9. Two programs: from one shell, open 16 connections that each ask for a
   signature; then `ssh` from another shell: it is admitted and its prompt
   comes next, after the one that is open. After a Deny for one program,
   another program still gets its own prompt.
10. Lock the phone during a running `ssh` with keep-alive on: a signature
    fails while locked, and works again after unlocking.
11. A device without a passcode: `termios ssh-key create` refuses with the
    passcode message. Inside a container app (LiveContainer):
    `termios ssh-key create` refuses with the Keychain message.
12. `termios bus listen clipboard changes`: the prompt for `clipboard.read`;
    "Allow Once" ends the channel with `denied`, "Allow All Programs for Now"
    keeps it until Termios goes to the background. Copy text in another app: one event within a second of
    returning to Termios. Then set "Read the clipboard" to Off in the
    permission settings: the channel ends with `denied`.
13. Reinstall Termios under another signing team: `termios ssh-key list` is
    empty.
14. After a Termios update that changes the bus tool sources, without a
    compiler: `termios ssh-agent` refuses and names `termios bus-build`.
