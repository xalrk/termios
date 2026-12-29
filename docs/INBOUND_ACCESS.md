# Log in to the phone from another computer

A laptop on the same Wi-Fi, or on the same VPN such as Tailscale, can log in
to the Linux guest over SSH, copy files, forward ports, and keep terminal
sessions that survive a dropped connection. The server is Alpine's OpenSSH,
set up and started by `termios sshd`. Guest programs use the app's own
sockets, so a server listening in the guest listens on the phone.

The `Inbound access tests` workflow checks this on an AArch64 Linux runner,
with the runner as the laptop ([Tests](#tests)).

## Setting it up

On the phone, in Termios:

```sh
termios permissions open            # turn on Allow servers on the local network
termios sshd setup --listen wifi    # installs OpenSSH; wifi, vpn, all or loopback
termios sshd add-key --clipboard    # after copying the laptop's public key
termios sshd start                  # prints the address and the host key fingerprint
termios keepalive on                # stay reachable while Termios is in the background
```

On the laptop (any shell):

```sh
cat ~/.ssh/id_ed25519.pub           # copy this line to the phone; ssh-keygen -t ed25519 creates it
ssh -p 8022 root@PHONE-ADDRESS      # compare the fingerprint with the one start printed
```

`termios sshd status` prints the address to use, a `~/.ssh/config` entry, and
a `known_hosts` line. With an entry named `phone` (`Host phone`, `HostName`, `Port 8022`, `User root`, `HostKeyAlias termios`), `ssh phone` is enough.

## Commands

| Command | Effect |
|---|---|
| `termios sshd setup [--port PORT] [--listen WHERE] [--user NAME] [-y]` | Installs `openssh-server` when missing, creates an Ed25519 host key once, and writes a key-only configuration. Does not start the server. `PORT` is 1025 to 65535, default 8022. |
| `termios sshd start [--foreground]` | Starts the server and waits until it answers. `--foreground` stays attached and logs to standard error, for a supervisor. |
| `termios sshd stop`, `restart` | Stops the server. Sessions already logged in run until they end. |
| `termios sshd status` | State, who can reach the server, the host key, and how to connect. Exit status 0 running, 3 stopped, 4 not set up. |
| `termios sshd add-key [-y] [FILE\|-\|--clipboard]` | Authorizes public keys from a file, standard input, or the clipboard, after showing each fingerprint and asking. Private keys and URLs are refused. |
| `termios sshd list-keys`, `remove-key [-y] SELECTOR` | Lists keys; removes by number, `SHA256:` fingerprint, or comment. |
| `termios sshd doctor` | Checks the installation and says what to fix. |

`WHERE` decides who can connect:

| `--listen` | Address | Who can connect |
|---|---|---|
| `loopback` (default) | 127.0.0.1 | Programs on the phone only, including other apps. |
| `wifi` | the Wi-Fi address (en0) | Devices on the same Wi-Fi network. |
| `vpn` | the phone's address in 100.64.0.0/10 | Devices on the VPN, such as a tailnet. |
| `all` | 0.0.0.0 | Every network the phone is on: Wi-Fi, VPN, and cellular where the carrier lets connections in. |
| an IPv4 or IPv6 address | that address | Whoever can reach it. |

Every choice other than `loopback` asks first (`-y` confirms). `wifi` and
`vpn` look the address up again at each `start`, since it changes between
networks. State lives in `/etc/termios-sshd`.

Every choice other than `loopback` also needs **Allow servers on the local
network** (`net.listen`) in Settings > Permissions, which is off by default
and asks for Face ID, Touch ID, or the passcode to turn on. While it is off,
`setup` and `start` stop with one line naming it and `termios permissions
open`, and `-y` does not skip that; `status` and `doctor` say the server is
reachable from this phone only. A server on `loopback` needs nothing. mosh's
UDP ports (60000 to 61000) need the same permission, since `mosh-server` is
a guest program listening on the network
([Servers on the network](GUEST_POLICY.md#servers-on-the-network)).

## Sessions that survive a disconnect

A dropped connection ends the programs started in it. Programs started inside
tmux or screen, which hold terminal sessions independently of the connection,
keep running, and the next login attaches to them again:

```sh
ssh -t phone tmux new -s work     # Ctrl-B then D detaches
ssh -t phone tmux attach -t work  # later, from any computer
ssh -t phone screen -S work       # screen: Ctrl-A then D, then screen -r work
```

`termios session` names tmux sessions shared by the Termios terminal and SSH
logins:

```sh
termios session                     # attach to "main", creating it
termios session new -d agent -- my-agent --task build
termios session watch agent         # read-only: output only, keystrokes ignored
termios session list
termios session send agent 'git status'
termios session log agent /root/agent.log
termios session kill agent
```

`mosh` keeps the terminal over UDP while the network changes. It needs
`apk add mosh-server` in the guest and `mosh -p 60001 --ssh="ssh -p 8022"
root@PHONE-ADDRESS` on the laptop.

## Files and forwarding

```sh
scp notes.txt phone:/root/
sftp phone
rsync -av project/ phone:/root/project/
sshfs phone:/root ~/phone          # Linux; macOS with macFUSE or FUSE-T
ssh -N -L 8000:127.0.0.1:8000 phone      # a guest web server on the laptop's port 8000
ssh -N -R 5432:127.0.0.1:5432 phone      # the laptop's port 5432 inside the guest
ssh -A phone                         # the laptop's ssh-agent for ssh inside the guest
```

## When the phone sleeps

iOS suspends Termios a few seconds after it leaves the screen, and every
guest program stops with it, the SSH server included
([Background work](BACKGROUND.md)). While suspended, the phone still accepts
TCP connections but nothing answers them. A client with keep-alive probes
(`ServerAliveInterval`) gives up with `Timeout, server not responding`; one
without them waits, and carries on if Termios resumes before anything times
out.

- `termios keepalive on` holds Termios in the background. Mode `auto` uses a
  silent audio session, plus location when permission was given; `location`
  shows the location indicator and survives calls and alarms. Both cost
  battery, and every login costs processor time, since the key exchange runs
  in the interpreter.
- The SSH connection is not what keeps work alive: tmux, screen, or
  `termios session` is. A program inside one keeps its state across a
  dropped connection, and `tmux attach` shows it again.
- Closing Termios ends tmux too. `termios keep` records what a long-lived
  program was running and where, and starts it again with its own resume
  option at the next visit ([Kept programs](KEEP.md)).
- Closing Termios from the app switcher ends every guest program.

## Security

- Logins use public keys only. Password and keyboard-interactive logins
  are off, and no option turns them on. `start` refuses a configuration
  edited to allow passwords.
- The server runs only after `termios sshd start`. No installer, profile, or
  boot step starts it.
- The login account is root by default. Root in the guest owns every guest
  file and can run every `termios` command; commands that reach phone
  features still pass the app's permission policy, which cannot tell a
  laptop's login from the phone's terminal ([Guest policy](GUEST_POLICY.md)).
  `termios sshd setup --user NAME` logs in as an ordinary account instead,
  such as the one `termios setup base` creates; root logins are then refused.
- Guest programs listen on this phone only until `net.listen` is on: a
  wildcard address becomes 127.0.0.1 and the phone's network addresses are
  refused, whatever the program. `termios keepalive on`, which keeps the
  server reachable in the background, asks for its own permission
  (`keepalive`).
- Compare the host key fingerprint at the first connection, and keep the
  server on `loopback` or `vpn` when the Wi-Fi is not your own.

## Tests

`.github/workflows/inbound-tests.yml` runs `tools/inbound/tests/unit.sh` and
`tools/inbound/tests/e2e.py` on `ubuntu-24.04-arm`. The end-to-end checks
start the guest under the command-line runtime, set up the server with
`termios sshd`, and connect from the runner: commands and exit statuses,
`scp`, `sftp`, and `rsync` with checksums, terminals (size, SIGWINCH, Ctrl-C,
clean-up after a dropped connection), port and agent forwarding, tmux,
screen, mosh, the runtime stopped and continued as iOS suspends the app,
the listen choices, a non-root login, and the security defaults. The job
fails when a check listed in `tools/inbound/tests/expected-works` does not
work.
