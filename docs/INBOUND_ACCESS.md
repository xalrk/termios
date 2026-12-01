# Inbound access

Other machines can reach the Linux guest while TermiOS runs. They can log in
over SSH, share one terminal session with the phone, copy and mount files,
forward ports, and open web servers that run in the guest. Guest programs use
the app's own BSD sockets, so a server listening in the guest listens on the
phone.

The kit is in `tools/inbound/`:

| File | Runs in | Purpose |
|---|---|---|
| `termios-sshd` | guest | Sets up, starts and checks a key-only SSH server, and manages authorized keys. |
| `termios-session` | guest | Named terminal sessions shared by the TermiOS terminal and SSH clients. |
| `tests/unit.sh` | Linux host | Tests argument handling of both scripts with stubs, under dash and BusyBox `sh`. |
| `tests/e2e.sh` | Linux host | End-to-end checks under the emulator CLI. |
| `tests/trace-probes.sh` | Linux host | Runs the failing programs with `ISH_SYSTRACE=1` and lists the system calls that failed. |

`tests/connect/tailscaled-userspace.sh` checks the userspace Tailscale daemon
in the guest without an account. The results below come from the
`Inbound access tests` workflow. It runs the Linux CLI on an `ubuntu-24.04-arm`
runner with the pinned Alpine 3.24 root and Alpine's packages: dropbear
2026.91, OpenSSH 10.3p1, tmux 3.7c, screen 5.0.3, dtach 0.9, abduco 0.6,
mosh 1.4.0, rclone 1.75.2, dufs 0.46.0, Samba 4.23.8, gcompat 1.1.0 and
tailscale 1.98.10. iOS behaviour is described from Apple's documentation. No
result here was measured on a phone.

## What works under the emulator

The SSH client, `curl`, `sshfs`, `mosh` and `smbclient` run on the host and
connect to servers in the guest. The CLI console stands in for the app's
terminal.

| Area | Result | Detail |
|---|---|---|
| dropbear and OpenSSH `sshd` on a port above 1024 | works | Started with `termios-sshd`. OpenSSH's privilege separation (the `sshd` user, `chroot` to `/var/empty`, `sshd-session`) runs. OpenSSH logs `sys_get_rdomain: cannot determine VRF` on each connection because `getsockopt(SO_BINDTODEVICE)` fails; logins are unaffected. |
| Key-only login, password refused | works | Both servers answer `Permission denied (publickey)` to password and keyboard-interactive attempts. |
| Interactive login with a terminal | works | `/dev/pts/N` is allocated, the window size arrives (`stty size` prints `40 120`), and the prompt and echo work. |
| `ssh host command`, `sh -c` exec channels | works | Dropbear runs commands with `PATH=/usr/sbin:/usr/bin:/sbin:/bin`, which omits `/usr/local/bin`. `termios-sshd` gives OpenSSH sessions a `PATH` with `/usr/local`. |
| `ssh -t host short-command` | output lost | Output written just before the command exits can be lost; see [pty hang-up](#pty-hang-up-when-the-slave-closes). |
| `scp -O` (legacy protocol) | works | Both servers. |
| `rsync -e ssh` | works | Both directions, incremental. |
| SFTP, `scp` (SFTP mode), `sshfs` | works | Both servers, after this branch added `PR_SET_DUMPABLE` and `PR_GET_DUMPABLE` to `prctl()` (`kernel/misc.c`). Before, `sftp-server` and OpenSSH's internal SFTP server call `prctl(PR_SET_DUMPABLE, 0)` at start and exit with `unable to make the process undumpable: Invalid argument` when it fails. |
| Port forwarding `-L`, `-R`, `-D` | works | Both servers; `-R` binds a port in the guest. |
| tmux | works | Detached sessions, two SSH clients on one session, the console and an SSH client on one session, read-only attach, detach. |
| screen | fails | `TIOCPKT ioctl: I/O error`, then `Sorry, could not find a PTY or TTY.` See [pty hang-up](#pty-hang-up-when-the-slave-closes). |
| dtach, abduco | works | Detached start and two SSH clients on one session. |
| mosh | works with `--no-ssh-pty` | `mosh-server` starts, and a session over UDP works with `mosh --no-ssh-pty`. Plain `mosh` fails with `Did not find mosh server startup message`, because the server's start-up line on the SSH terminal is lost ([pty hang-up](#pty-hang-up-when-the-slave-closes)). |
| Guest web server, host over loopback and LAN | works | `python3 -m http.server` bound to `127.0.0.1` and to `0.0.0.0`; BusyBox `httpd` from `busybox-extras`. |
| WebDAV with `rclone serve webdav` | works | Anonymous requests get 401. Authenticated GET, PUT and PROPFIND work. |
| WebDAV with `dufs` | needs netlink | Exits with `Failed to get local interface addresses: Address family not supported by protocol (os error 97)`, even when bound to `127.0.0.1`. Works with `ISH_NETLINK_STUB=1`. |
| Samba `smbd` on an unprivileged port | fails | Without netlink: `Could not determine network interfaces`. With `ISH_NETLINK_STUB=1`, `if_nametoindex()` fails (`SIOCGIFINDEX` returns `ENOTTY`), `unshare` is a stub, and the tree connect fails with `NT_STATUS_NO_MEMORY`. |
| glibc programs through `gcompat` | works | A small dynamically linked glibc program runs. |
| Interface list in the guest | needs netlink | `ip` gets `socket(AF_NETLINK, ...)`: `Address family not supported by protocol`, and `if_nameindex()` fails with `ENOBUFS`. `SIOCGIFCONF` is not implemented. |
| `tailscaled --tun=userspace-networking`, logged out | needs netlink | With `ISH_NETLINK_STUB=1`: reaches `NeedsLogin`, and the local API, SOCKS5 and HTTP proxies answer. Without the switch it exits with `netmon.New: route ip+net: netlinkrib: address family not supported by protocol`. Logged out, an SSH login through the SOCKS5 proxy (`ProxyCommand`) times out during the banner exchange, both to loopback and to the LAN address. The daemon's own outbound dials also time out (`logtail: dial ... i/o timeout`). Outbound TCP from another Go program (rclone) works, so the cause lies with the logged-out daemon; it needs a test with an account. |
| Outbound TCP from Go programs | works | `rclone` fetches from the guest's web server over loopback and over the LAN address. |

The `Inbound access tests` job fails when a check listed in
`tools/inbound/tests/expected-works` stops working.

## Install the kit

The scripts are POSIX shell and are not part of the app. Copy them into the
guest from a checkout of a commit you have reviewed:

```sh
apk add git
git clone https://github.com/xalrk/termios.git /root/termios
install -m 755 /root/termios/tools/inbound/termios-sshd \
    /root/termios/tools/inbound/termios-session /usr/local/bin/
```

## SSH server

```sh
termios-sshd setup                  # OpenSSH on 127.0.0.1:8022
termios-sshd add-key ~/laptop.pub   # or: termios-sshd add-key --github USER
termios-sshd start
termios-sshd status
termios-sshd setup --listen lan     # accept connections from other machines (asks first)
termios-sshd restart
```

| Command | Effect |
|---|---|
| `setup [--server openssh\|dropbear] [--port PORT] [--listen WHERE] [--no-install] [-y]` | Installs the server (default OpenSSH) with `apk` when missing, creates an Ed25519 host key and writes the configuration. `WHERE` is `loopback` (the default), `lan` (all interfaces), an IP address or an interface name. `PORT` is 1025–65535, default 8022. Listening beyond loopback prints a warning and asks for confirmation; `-y` confirms. |
| `start [--foreground]` | Starts the server, waits until it answers with an SSH banner and prints how to connect. |
| `stop`, `restart` | Stops the server (TERM, then KILL after ten seconds). |
| `status` | Server, state, listen address, host key fingerprint, the `ssh -p PORT USER@ADDRESS` line for each address other machines can use, an `~/.ssh/config` entry with `HostKeyAlias termios`, and the `known_hosts` line for that alias. Exit status 0 running, 3 stopped, 4 not set up. |
| `add-key [-y] [FILE\|-]`, `add-key [-y] --github USER` | Adds public keys from a file, standard input or `https://github.com/USER.keys`. Shows each key's SHA256 fingerprint and asks before adding; without a terminal, `-y` is required. Private keys, unknown key types and duplicates are refused. Keys from GitHub get the comment `github:USER`. |
| `list-keys`, `remove-key [-y] SELECTOR` | Lists keys with numbers and fingerprints; removes by number, `SHA256:` fingerprint or comment text, after confirmation. |
| `doctor` | Checks packages, the `sshd` privilege-separation user, key and directory permissions, `/dev/pts`, the listen address, whether the server answers, and `termios-keepalive`. Exit status 1 when a check fails. |

Every configuration is key-only. Dropbear runs with `-s`, which turns off
password logins. OpenSSH gets `PasswordAuthentication no`,
`KbdInteractiveAuthentication no`, `PermitRootLogin prohibit-password`,
`AllowUsers` set to the setup user, and the internal SFTP server. No
option enables passwords. `start` refuses an OpenSSH configuration that
someone edited to allow passwords or to include other files. State lives in
`/etc/termios-sshd` for root, otherwise in `~/.config/termios-sshd`.
Private host keys stay there with mode 600, and no command prints them.
Switching servers with `setup --server` creates a different host key, and
clients then warn that the key changed.

OpenSSH is the default. Its sessions get a `PATH` that includes
`/usr/local/bin`, so `ssh termios termios-session list` finds the kit, and its
SFTP server is built in. Dropbear (`--server dropbear`) is smaller and needs
no privilege-separation user, but runs commands with a `PATH` that lacks
`/usr/local/bin` and has no setting for it. With dropbear, call the kit by
its full path, for example
`ssh -t termios /usr/local/bin/termios-session attach agent`.

### Under a service supervisor

`termios-sshd start --foreground` keeps the server attached to the command.
The server logs to standard error, and the command writes the server's pid
to the pid file in the state directory. On TERM, INT or HUP, the command
passes the signal to the server and waits for it to exit. It then removes
the pid file and exits with the server's status. A supervisor runs that
command as the service, stops it with TERM, and can use `termios-sshd status`
(0 running, 3 stopped) as a health check. Without a supervisor, `start`
detaches the server and logs to `server.log` in the state directory.

## Shared terminal sessions

`termios-session` names tmux sessions on tmux's default socket, so the
TermiOS terminal and every SSH login of the same user see the same sessions:

```sh
termios-session                  # attach to "main", creating it
termios-session new -d agent -- my-agent --task build
termios-session list
termios-session attach agent
termios-session watch agent      # read-only: output only, keystrokes ignored
termios-session send agent 'git status'
termios-session log agent /root/agent.log
termios-session detach agent     # detach every client
termios-session kill agent
```

Detach from inside a session with Ctrl-B, then D. A session and its
programs keep running with no client attached, for as long as the app runs.

To follow a long-running agent program from the laptop, start it in a
session from the phone: `termios-session new -d agent -- COMMAND`. Then
attach from the laptop with `ssh -t termios termios-session watch agent`.
`watch` attaches read-only, so stray keystrokes cannot reach the program.
`attach` lets the laptop take over, and the phone's terminal shows the same
screen. `log` keeps a copy of everything the program prints. Turn
`termios-keepalive on` before leaving the app, or iOS suspends the program
within seconds.

`termios-session` is tmux underneath, and plain `tmux` commands see the same
sessions. dtach and abduco also work for keeping one program attachable:
`dtach -c /tmp/agent.sock -z COMMAND`, then `dtach -a /tmp/agent.sock` from
another terminal. They have no windows, names or logging, and dtach has no
read-only attach. screen does not start under the emulator
([pty hang-up](#pty-hang-up-when-the-slave-closes)).

## Files over SSH

With the `~/.ssh/config` entry from `termios-sshd status` on the laptop:

```sh
scp notes.txt termios:/root/            # SFTP protocol (OpenSSH 9.0 and later)
scp -O notes.txt termios:/root/         # the older scp protocol
sftp termios
rsync -av project/ termios:/root/project/
sshfs -o reconnect termios:/root ~/phone   # Linux; unmount with fusermount -u ~/phone
```

All five work with both servers. SFTP needs the `prctl()` change in this branch; without it, `sftp-server` and OpenSSH's internal SFTP server call `prctl(PR_SET_DUMPABLE, 0)` at start and exit with `unable to make the process undumpable: Invalid argument` when it fails, and `scp` without `-O`, `sftp` and `sshfs` fail with `Connection closed`. `scp -O` and `rsync` work either way.

## Desktop editors

Remote editing over SSH needs one of two things on the guest side. Some
editors only need an SFTP subsystem and `sh -c` exec channels; Emacs TRAMP
and Vim's netrw are examples. Others install their own server program on the
remote host. The guest runs Alpine, with musl and no glibc, on AArch64.

| Tool | Needs on the remote | In the guest |
|---|---|---|
| Emacs TRAMP (`/ssh:termios:/root/`, `/scp:`, `/sshfs:`) | a POSIX shell and `sh -c` exec channels; `scp` or SFTP | `/ssh:` works: exec channels and inline transfer use the shell. `/scp:` and `/sshfs:` need SFTP. |
| Vim netrw (`vim scp://termios//root/file`) | `scp` | works; netrw runs `scp`, and both protocols work with SFTP available |
| sshfs or SFTP mounts, then any local editor | SFTP | works (SFTP) |
| Zed remote development | its `zed-remote-server`, a static musl binary for Linux AArch64 that Zed downloads or uploads to `~/.zed_server` | not tested; static musl builds need no glibc |
| VS Code Remote-SSH | the VS Code Server | the [support table](https://code.visualstudio.com/docs/remote/linux) lists Remote-SSH to Alpine as "not yet supported", and lists Alpine only for x86_64. Microsoft publishes an `alpine-arm64` server build but does not support it over Remote-SSH. |
| JetBrains Gateway | a glibc-based backend (glibc 2.28 or later, four cores) | unsupported; JetBrains dropped Alpine after 2022.3, and its backend fails under musl with `gcompat` |

`gcompat` (an Alpine package) lets simple glibc programs run on musl. A
small glibc-linked test program runs with it under the emulator.
It does not supply all of glibc, and it is not a supported route for the
VS Code or JetBrains servers. For those editors, mount the guest with sshfs or
sync with `rsync` and edit locally; terminals can still use SSH.

Mounting from a laptop:

- Linux: `sshfs -o reconnect termios:/root ~/phone` (with the `~/.ssh/config`
  entry from `termios-sshd status`); unmount with `fusermount -u ~/phone`.
  File managers also accept `sftp://termios/root`.
- macOS: sshfs over [macFUSE](https://github.com/macfuse/macfuse/wiki/File-Systems-%E2%80%90-SSHFS)
  or [FUSE-T](https://www.fuse-t.org/); or an SFTP-capable client.
- The iOS and iPadOS Files app: **Connect to Server** connects to SMB servers
  only (SMB2 or later), not SFTP or WebDAV. Apple's guide names no protocol,
  so this rests on third-party reports. See [file servers](#file-access-without-ssh)
  for the SMB result.

## File access without SSH

Desktop file managers can mount a WebDAV share. Among the servers Alpine
packages, `rclone serve webdav` is the one that works without changes to the
app:

```sh
apk add rclone apache2-utils
htpasswd -B -c /root/.config/rclone/htpasswd laptop      # asks for a password
rclone serve webdav /root/share --addr 127.0.0.1:8090 \
    --htpasswd /root/.config/rclone/htpasswd
```

This form passes in the tests. Keep it on `127.0.0.1` and reach it through `ssh -L 8090:127.0.0.1:8090
termios` or the tailnet: plain HTTP sends the Basic authentication password
unencrypted. For direct LAN access, bind `0.0.0.0` and add `--cert` and
`--key` with a certificate the laptop trusts. macOS Finder (**Go > Connect to
Server**, `https://…`), Windows Explorer and Linux file managers (`davs://`)
mount WebDAV. The iOS Files app does not.

- `dufs` works only with `ISH_NETLINK_STUB=1` (see the results).
- `smbd` does not run, so the Files app's **Connect to Server**, which speaks
  SMB, cannot mount the guest.
- `python3 -m http.server` serves files read-only, without authentication.
  Use it only on `127.0.0.1` or a network you trust.

## Ports and previews

A web server in the guest can listen on `127.0.0.1` or on all interfaces:

| From | To reach a guest server on port 8000 |
|---|---|
| The phone | `termios-preview http://127.0.0.1:8000/` ([guest commands](GUEST_COMMANDS.md#termios-preview)) |
| A laptop, server on `127.0.0.1` | `ssh -N -L 8000:127.0.0.1:8000 termios`, then `http://127.0.0.1:8000/` |
| A laptop, server on `0.0.0.0` | `http://PHONE-ADDRESS:8000/` on the same Wi-Fi or tailnet |

`ssh -R 5432:127.0.0.1:5432 termios` gives guest programs the laptop's port
5432 on `127.0.0.1` in the guest. `ssh -D 1080 termios` makes the phone a
SOCKS proxy for the laptop. All three forwarding modes work with both servers.

## Reaching the phone from another network

### Tailscale in the guest without a VPN slot

Alpine packages `tailscale`. Its daemon can run in the guest in
userspace-networking mode. That mode needs no TUN device and creates no VPN
configuration on the phone, so it works alongside a sideloading VPN.
[NETLINK_TAILSCALE.md](NETLINK_TAILSCALE.md) describes the interface
snapshots the daemon uses; the app does not enable them yet.

```sh
apk add tailscale
tailscaled --tun=userspace-networking --statedir=/var/lib/tailscale \
    --socks5-server=127.0.0.1:1055 --outbound-http-proxy-listen=127.0.0.1:1056 \
    > /var/log/tailscaled.log 2>&1 &
tailscale up      # prints a login URL; termios-open opens it
```

The state directory keeps the node's identity across restarts. Only run
`tailscale up` with your own account; the tests never log in.

- **Inbound.** In this mode, Tailscale's netstack accepts TCP connections to
  the node's Tailscale address and dials `127.0.0.1` on the same port
  ([source](https://github.com/tailscale/tailscale/blob/main/wgengine/netstack/netstack.go)).
  A guest SSH server set up with `--listen loopback` is therefore reachable
  from the tailnet at the node's `100.x` address or MagicDNS name. It is not
  reachable from the Wi-Fi network. The server sees these connections as
  coming from `127.0.0.1`. Tailnet access controls and SSH keys decide who
  gets in.
- **Outbound.** Guest programs reach tailnet addresses through the proxies.
  For OpenSSH, install `netcat-openbsd`; BusyBox `nc` has no proxy support.

  ```sh
  # ~/.ssh/config in the guest
  Host *.ts.net 100.*
      ProxyCommand nc -X 5 -x 127.0.0.1:1055 %h %p
  ```

  HTTP clients use `ALL_PROXY=socks5://127.0.0.1:1055` or
  `http_proxy=http://127.0.0.1:1056`.
- **Suspension.** The daemon stops while the app is suspended, like every
  guest process. Use `termios-keepalive on` while the phone should stay
  reachable.

Under the emulator, the daemon starts only with `ISH_NETLINK_STUB=1`, which
the app does not set (see the [results](#what-works-under-the-emulator) and
the [proposal](#report-the-phones-addresses-to-the-guest)). Logged in, the
tests have not run, so inbound and outbound tailnet traffic is unverified.

### The Tailscale app

The Tailscale iOS app is a packet-tunnel VPN. It takes the phone's one VPN
slot, so it cannot run while a sideloading VPN is connected. With it
connected, a guest server listening on all interfaces (`--listen lan`) or on
the phone's `100.x` address may be reachable from the tailnet. Tailscale
does not document this for other apps' sockets, and no test here covers it.
The local network permission does not apply: VPN interfaces are not local
networks under TN3179, and accepting connections never needs it.

### Reverse SSH tunnel to a machine you control

When neither side can accept connections, the guest can hold an outbound
tunnel open to a server you run:

```sh
# In the guest: publish the guest's SSH port as port 2222 on the server's loopback.
ssh -N -o ExitOnForwardFailure=yes -o ServerAliveInterval=30 \
    -R 127.0.0.1:2222:127.0.0.1:8022 tunnel@server.example
# From the laptop: jump through the server.
ssh -J tunnel@server.example -p 2222 root@127.0.0.1
```

Use a dedicated key and account on the server for the tunnel. Keep the
forwarded port on the server's loopback (`GatewayPorts no`, the OpenSSH
default), so it is not public. Run the tunnel in a `termios-session`, with
`termios-keepalive on`, so it survives closing the terminal; it ends when iOS
suspends the app. Hosted tunnel services that need accounts or tokens are not
covered here.

## iOS behaviour

### Local network privacy

Apple's [TN3179](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy)
lists which operations need the Local Network permission. They include
outgoing TCP connections and UDP sends to the local network, and every
Bonjour operation. **Listening for and accepting incoming TCP connections
needs no permission**, and neither does receiving unicast UDP. A guest SSH,
web or WebDAV server can therefore accept connections from the LAN without a
prompt. The checks apply to BSD sockets as well as to Apple's networking
APIs. TN3179 counts Wi-Fi and Ethernet as local, but not cellular or VPN
interfaces. Loopback (`127.0.0.1`, `::1`) is
[exempt](https://developer.apple.com/forums/thread/650810).

Guest programs still trigger the prompt when they connect out to a LAN
address, for example `ssh` from the guest to a laptop on the same Wi-Fi.
Answering mosh traffic means sending UDP back to the client. If the
client's address is on the LAN, iOS may count that as an outgoing local
send.

The app's `Info.plist` already has `NSLocalNetworkUsageDescription`. Its
text mentions only localhost and `ping`. The app has no `NSBonjourServices`,
so it cannot advertise a service yet (see [proposals](#proposed-app-changes)).
iOS shows the permission alert only while the app is in the foreground. A
local network operation made in the background before the user has answered
is denied, with no alert and no recorded decision.

### Background suspension

iOS suspends TermiOS shortly after it leaves the foreground, and every guest
process stops with it. Apple's
[TN2277](https://developer.apple.com/library/archive/technotes/tn2277/_index.html)
describes what follows for a listening socket:

- The kernel still accepts incoming connections, but nothing reads them, so
  clients hang until they time out.
- If the system reclaims the socket's resources during a suspension, the
  socket stops listening for good. Operations on it then fail, often with
  `EBADF`, even after the app resumes. Run `termios-sshd stop` and
  `termios-sshd start` to listen again.

`termios-keepalive on` keeps TermiOS running in the background, so the
server keeps answering. It costs battery: location updates stay active and
the location indicator shows. Every connection also wakes the emulator, and
the emulator runs SSH's cryptography in interpreted code. A key exchange
costs far more CPU time than on a native server. Turn the keep-alive off and
stop the server when no one needs them.

### Addresses change

The phone's Wi-Fi address can change when it rejoins a network. It is
different on every network, and cellular addresses are usually behind
carrier NAT. Use the `HostKeyAlias` entry that `termios-sshd status` prints:
the host key then stays verified when the address changes. A Tailscale
address or MagicDNS name stays the same across networks. A server set up
with `--listen` and an interface name looks up that interface's address
again on each `start`. Without the netlink switch (below), the guest cannot
list interfaces. Use `loopback`, `lan` or a literal address there.

### One VPN at a time

iOS runs one enterprise VPN configuration, the packet-tunnel kind, at a time.
It can run one built-in personal VPN alongside it
([NETunnelProviderManager](https://developer.apple.com/documentation/networkextension/netunnelprovidermanager),
[personal VPN](https://developer.apple.com/documentation/networkextension/personal-vpn)).
The Tailscale app is a packet-tunnel extension. So are the local VPN apps
that sideloading tools use, such as LocalDevVPN for SideStore. Only one of
them can be connected. While the sideloading VPN is connected, the
Tailscale app is disconnected. The
[userspace daemon](#tailscale-in-the-guest-without-a-vpn-slot) avoids the
conflict because it creates no VPN configuration.

## Emulator limits found

### pty hang-up when the slave closes

`pty_slave_close()` in `fs/pty.c` hangs up the master once the last user
reference to the slave closes (`pty_hangup_other()`). That sets `hung_up` on
the master permanently. From then on, `tty_ioctl()` in `fs/tty.c` fails every
ioctl on the master with `EIO`. `tty_read()` also fails at once, discarding
output still buffered, and stays failed after the slave is opened again.
Linux marks the master instead: reads return the buffered output and then
`EIO`, ioctls keep working, and opening the slave again clears the mark.
`pty_is_half_closed_master()` already gives reads, writes and poll that
reversible behaviour. The permanent hang-up was added with the pty close
handling for mosh-server and dtach (commit `fc43939a`), which needs blocked
readers woken when the slave closes.

Consequences:

- screen 5 opens a pty pair with `openpty()`, closes the slave, and sets
  packet mode on the master (`ioctl(fd, TIOCPKT, &1)`) before its child
  reopens the slave. The ioctl fails with `EIO`, and screen exits with
  `TIOCPKT ioctl: I/O error` and `Sorry, could not find a PTY or TTY.`
  `screen -dmS` fails the same way, with no message.
- Output a program writes just before its terminal closes can be lost. This
  affects `ssh -t host short-command`. It also affects mosh's start-up line,
  which `mosh-server` prints on the SSH terminal just before its parent
  exits.

Reproduction in the guest (`apk add python3`); Linux prints `ok` twice:

```sh
python3 -c '
import os, pty, fcntl, termios, struct
m, s = pty.openpty(); os.write(s, b"x"); name = os.ttyname(s); os.close(s)
print("read", os.read(m, 8))          # Linux: b"x"; emulator: EIO
fcntl.ioctl(m, termios.TIOCPKT, struct.pack("i", 1)); print("ok")  # emulator: EIO
s = os.open(name, os.O_RDWR); os.write(s, b"y"); print("ok", os.read(m, 8))'
```

The checks `kernel.pty-master-after-slave-close` and
`kernel.pty-output-kept-after-slave-close` record the current behaviour.

### prctl(PR_SET_DUMPABLE)

`sys_prctl()` in `kernel/misc.c` handled only `PR_SET_KEEPCAPS` and
`PR_SET_NAME` and returned `EINVAL` for the rest. OpenSSH calls
`prctl(PR_SET_DUMPABLE, 0)` in `sftp-server` and in its internal SFTP server,
and exits if it fails. This branch adds `PR_SET_DUMPABLE` (0 or 1,
`EINVAL` otherwise) and `PR_GET_DUMPABLE`. The state is kept per process
(`struct tgroup`), inherited across `fork` and reset by `execve`, which
leaves a set-user-ID or set-group-ID program undumpable. The check
`kernel.prctl-dumpable` covers it.

### Interfaces need route-netlink

Programs that list interfaces get `EAFNOSUPPORT` for `AF_NETLINK` unless the
emulator starts with `ISH_NETLINK_STUB=1`, and no iOS scheme sets it. musl's
`getifaddrs()` and `if_nameindex()` use netlink. dufs, Samba, `ip` and
`tailscaled` stop there. Even with the switch, `SIOCGIFINDEX` and
`SIOCGIFCONF` are not implemented, so `if_nametoindex()` fails with `ENOTTY`.

### Unix socket paths on iOS (not measured)

A guest Unix socket is backed by a host socket at
`<prefix><host pid>.<id>` (`sockaddr_read_bind()` in `fs/sock.c`). On iOS the
prefix is `NSTemporaryDirectory()` followed by `ishsock`. For
`/private/var/mobile/Containers/Data/Application/<UUID>/tmp/ishsock` that is 96
bytes, or 88 without `/private`. Darwin's `sun_path` holds 104 bytes,
including the terminating zero. The id counts every new socket inode since
the app started. With the 96-byte prefix and a five-digit app pid, `bind()`
and `connect()` would fail with `ENAMETOOLONG` from the tenth socket on. With
a four-digit pid, they would fail from the hundredth. tmux, screen, dtach and
abduco all rely on Unix sockets. This could explain tmux failing on a phone
while it works on the Linux CLI. To check on a device:

```sh
python3 -c '
import socket
for i in range(200):
    try: socket.socket(socket.AF_UNIX).bind("/tmp/u%d" % i)
    except OSError as e: print(i, e); break'
```

## Proposed app changes

These changes need native code in the app; the kit does not make them.

### Advertise guest services over Bonjour

A laptop on the same Wi-Fi could find the phone's SSH server by name, for
example in a file manager's network view or with `dns-sd -B _ssh._tcp`,
instead of being given an address.

- **API.** `DNSServiceRegister` from `dns_sd.h`. It takes a port number, not a
  socket, so it can advertise a port that a guest program listens on through
  an ordinary BSD socket. `NetService` also takes a bare port, but Apple marks
  it deprecated. `NWListener` advertises only its own listener.
- **Info.plist.** Add `NSBonjourServices` with `_ssh._tcp`, `_sftp-ssh._tcp`,
  `_http._tcp` and `_webdav._tcp`. A type missing from the list cannot be
  registered (`NetService` reports `missingRequiredConfigurationError`), and
  Bonjour reports `kDNSServiceErr_PolicyDenied` (-65570) when the user has
  refused local network access. Reword
  `NSLocalNetworkUsageDescription`, for example: "TermiOS uses the local
  network when Linux programs connect to devices on your network, and to
  announce servers you run, such as SSH." No entitlement is needed for
  declared service types; the multicast entitlement is only for arbitrary
  types and raw multicast.
- **Guest command.** A legacy offload handler like the other
  [guest commands](GUEST_COMMANDS.md):

  ```sh
  termios-advertise add TYPE PORT [NAME]   # TYPE: ssh, sftp-ssh, http, webdav
  termios-advertise remove TYPE PORT
  termios-advertise list                   # one JSON object
  ```

  `NAME` defaults to the device name. Exit statuses follow the shared table:
  1 when the system refuses (permission denied), 2 for a usage error, 3 when
  the first registration needs the app in the foreground to show the
  permission alert. Registrations end when the app quits. Per TN2277 they
  should be withdrawn when the app is suspended without a keep-alive and
  restored on resume, because a suspended server does not answer.
  `termios-sshd start` would call `termios-advertise add ssh PORT` when the
  command exists and the server listens beyond loopback, and `stop` would
  remove it.
- **Scope.** Bonjour does not cross VPN or Tailscale interfaces; it helps
  only on the same Wi-Fi.

### Report the phone's addresses to the guest

The guest cannot list the phone's addresses: route-netlink answers only with
`ISH_NETLINK_STUB=1`, which no iOS scheme sets, and `SIOCGIFCONF` is not
implemented. Either change would let `termios-sshd status` print real
connection lines:

- add an `addresses` array to `termios-info` from `getifaddrs()`, each entry
  with `interface`, `family`, `address` and `prefix` (`en0` is Wi-Fi, `utun*`
  are VPNs, `pdp_ip*` cellular); or
- set `ISH_NETLINK_STUB=1` in the app's environment, which also enables
  `ip addr` and Tailscale's interface discovery
  ([NETLINK_TAILSCALE.md](NETLINK_TAILSCALE.md)).

## Tests

The `Inbound access tests` workflow (`.github/workflows/inbound-tests.yml`)
runs on `workflow_dispatch` and on pushes to `feature/inbound-access`. It
builds the CLI on `ubuntu-24.04-arm` and creates the fakefs from the
minirootfs and checksum pinned in `app/GuestARM64.xcconfig`. The SSH keys
are generated in the job and thrown away. The job summary holds the results
table. The job fails when a check listed in `tools/inbound/tests/expected-works`
does not work, or when a unit test fails. The `emulator_ref` input builds the
emulator from another ref, such as a branch with kernel fixes, and runs the
same tests against it.

On an AArch64 Linux host with the [CLI and a fakefs](LINUX_DEVELOPMENT.md):

```sh
sh tools/inbound/tests/unit.sh dash
sh tools/inbound/tests/unit.sh 'busybox sh'
cp -a alpine-arm64-fakefs /tmp/inbound-fakefs     # the tests install packages
FAKEFS=/tmp/inbound-fakefs WORK=/tmp/inbound bash tools/inbound/tests/e2e.sh
FAKEFS=/tmp/inbound-fakefs OUT=/tmp/inbound/tailscale bash tests/connect/tailscaled-userspace.sh
sh tools/inbound/tests/check-expected.sh tools/inbound/tests/expected-works \
    /tmp/inbound/results.tsv /tmp/inbound/tailscale/results.tsv
```

The end-to-end script needs `ssh`, `scp`, `sftp`, `rsync`, `sshfs`, `mosh`,
`smbclient`, `curl`, `gcc` and Python 3 on the host. It drives the guest
through a request directory bind-mounted at `/mnt/ctl` and types into
terminals through `tests/ptyrun.py`.
