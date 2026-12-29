# MCP server

`termios mcp` is a [Model Context Protocol](https://modelcontextprotocol.io/specification)
(MCP) server that exposes the [Termios guest commands](../../docs/GUEST_COMMANDS.md)
as tools. An MCP client running in the Linux guest, such as an agent program,
starts it as a subprocess and calls phone features (notifications, dialogs,
the share sheet, Shortcuts, an in-app web view, and others) through tools with
JSON Schema inputs, instead of running the commands through a shell.

The server is a single Python 3 file that uses only the standard library. It
runs the Termios commands it finds on `PATH` and nothing else.

## Protocol

The server uses the stdio transport: newline-delimited JSON-RPC 2.0 messages
on stdin and stdout, with logging on stderr only.

| Revision | How a client uses it |
|---|---|
| `2026-07-28` | Per-request metadata in `params._meta` (`io.modelcontextprotocol/protocolVersion` and `io.modelcontextprotocol/clientCapabilities`), and `server/discover`. |
| `2025-11-25`, `2025-06-18`, `2025-03-26`, `2024-11-05` | The `initialize` handshake, after which requests need no metadata. |

Supported requests are `server/discover`, `initialize`, `ping`, `tools/list`,
and `tools/call`; supported notifications are `notifications/initialized` and
`notifications/cancelled`. Other notifications are ignored. A request with a
`2026-07-28`-era version the server does not support gets the
`UnsupportedProtocolVersion` error (`-32022`) listing the supported versions;
a request without metadata before `initialize` gets `-32602`.

Tool failures (a refused URL, a cancelled Shortcut, a command that exits with
an error, invalid arguments) are tool results with `isError: true` and a
message meant for the model. Protocol errors are reserved for malformed
messages, unknown methods, and unknown tools. Results that carry data also
include `structuredContent` for revisions `2025-06-18` and later.

## Installation

In the guest:

```sh
apk add python3
install -m 755 termios-mcp /usr/local/bin/termios-mcp
termios mcp --list-tools
```

`--list-tools` prints each tool and whether it is available, disabled, turned
off by the permission policy, or unavailable because the command it needs is
missing. It then prints how the commands are reached and the Termios version.

Clients register stdio servers with a command and its arguments. Most use a
JSON configuration of this shape; see the client's documentation for the file
it reads:

```json
{
  "mcpServers": {
    "termios": {
      "command": "termios",
      "args": ["mcp"]
    }
  }
}
```

To pass options, add them to `args`, for example
`"args": ["--disable", "run_shortcut"]`.

## Tools

| Tool | Command | Effect |
|---|---|---|
| `phone_notify` | `termios notify` | Posts a local notification. |
| `phone_open_url` | `termios open` | Opens an http or https URL in the browser; with `allow_app_scheme`, another app's URL scheme. |
| `phone_clipboard_read` | `/dev/clipboard` | Returns the clipboard text. |
| `phone_clipboard_write` | `/dev/clipboard` | Replaces the clipboard text. |
| `phone_device_info` | `termios info` | Device and app facts; outside Termios, says so and reports guest system facts. |
| `phone_ask_confirm` | `termios dialog confirm` | Yes/No alert. |
| `phone_ask_input` | `termios dialog input` | Alert with a text field. |
| `phone_ask_choice` | `termios dialog choose` | Alert with one button per option. |
| `phone_ask` | `termios notify --ask --wait` | Asks in a notification, answered from the lock screen with one of up to four buttons or a typed reply; works while Termios is in the background. |
| `phone_share` | `termios share` | Share sheet for text or files. |
| `phone_open_in` | `termios open-in` | Hands a file to another app. |
| `phone_speak` | `termios say` | Speaks text with the system voice. |
| `phone_haptic` | `termios haptic` | Plays a haptic pattern. |
| `phone_run_shortcut` | `termios shortcut` | Runs a Shortcut and returns its text output. |
| `phone_web_preview` | `termios preview` | Loads a page in a web view; returns the load summary, a PNG snapshot as an image, and the page title, script result, and console messages. |
| `phone_keepalive` | `termios keepalive` | Reports, enables, or disables keep-alive. |
| `phone_busy_job` | `termios keepalive job begin`, `end` | Begins or ends a busy job, which holds Termios in the background while work runs, without switching keep-alive on. |
| `phone_permissions` | `termios permissions` | Reports the user's permission policy (read-only). |

`termios install-ipa` has no tool: installing an app stays a deliberate
action by the user.

Each tool carries the MCP annotations `readOnlyHint`, `destructiveHint`,
`idempotentHint`, and `openWorldHint`; for example, `phone_run_shortcut` is
marked destructive and open-world, and `phone_device_info` read-only.

`phone_ask` passes `termios notify --ask QUESTION --option LABEL...
[--reply] --wait SECONDS --json` and returns the chosen label or the typed
reply. It goes through the same checks as that command: the `notify.ask`
permission, the notification rate (5 at once, 30 per hour), iOS's
notification permission, and answers that need the phone unlocked (the tool
has no way to turn that off). No answer within `timeout_seconds` (5 to 3600,
default 300) is a normal result, `{"answered": false, "timed_out": true}`,
and the question is taken off the lock screen; a dismissed notification is
`{"answered": false, "dismissed": true}`. `phone_ask` is listed only when
`termios notify -h` shows the question options.

`phone_busy_job` does what `termios busy begin` and `end` do, under the
same `busy` permission. A job it begins belongs to the server's own process,
so it also ends when the server exits, and at the maximum job age (12 hours
unless `termios keepalive set job-max-hours` changed it); `end` takes only
jobs the server began, the newest without `job_id`. With `notify`, the
completion notification goes through the `notify` permission and its rate,
as `phone_notify` does. When the policy has `notify` off, or the command
refuses the notification, the job still ends and the result has
`"notified": false` and the reason. `phone_busy_job` is listed only when
`termios keepalive -h` shows `job begin`.

`phone_keepalive` with `on` uses the saved mode (initially `auto`: audio, plus
location only when location permission was already given) and holds the app until
`off`; for one long job, a busy job is the better fit.

Dialogs, share sheets, haptics, Shortcuts, and web previews need Termios in the
foreground. When it is not, the tool reports that the user has to switch back
to Termios. Termios shows one sheet or alert at a time; a command started
while another one is showing exits with status 6, which the tool reports as
"wait until the user has closed it, then try again".

## Finding the commands

At startup the server runs `termios help` and uses `termios NAME` for every
subcommand it lists, and `termios version` for the app version that
`phone_device_info` and `--list-tools` report. For a subcommand that
`termios help` does not list, or on Termios versions without the `termios`
command, the server uses the hyphenated command (`termios-NAME`) when one is on
`PATH`. Only tools whose commands exist, and the clipboard tools when the
clipboard device exists, are listed; `phone_device_info` is always listed.

Options that only newer versions accept are used after checking the
subcommand's usage line (`termios NAME -h`). For `-T` of `termios share` and
`termios open-in`, the line is read once, on first use. For the question options
of `termios notify` (`phone_ask`) and `job begin` of `termios keepalive`
(`phone_busy_job`), it is read once, when the tools are first listed.

## Permission policy

Termios can refuse a request under the user's permission policy; the command
then exits with status 5. Every tool reports that as a final error result, which
says that the policy denied the request, that the model is not to retry it or
reach the same result another way, and that only the user can change the policy.

When `termios permissions` exists, the server reads the capability levels that
the command prints, at most every 10 seconds, and does not list tools whose capability is
`off`; calling such a tool gives the same denial without running anything.
`phone_permissions` returns the policy and the tools it turns off. The levels
are read from `{"capabilities": {"NAME": LEVEL}}` (or the same map at the top
level), where `LEVEL` is a string such as `off`, or an object with a `level`
string. The capability names are the subcommand names (`notify`, `open`,
`info`, `dialog`, `share`, `open-in`, `say`, `haptic`, `shortcut`, `preview`,
`keepalive`), `notify.ask` for `phone_ask`, `busy` for `phone_busy_job`, and
`clipboard` for the clipboard tools. If the policy cannot be
read, the server lists every tool and leaves enforcement to the commands.

## Calls, timeouts and cancellation

The server reads messages on one thread and answers `server/discover`,
`initialize`, `ping`, and `tools/list` at once. Tool calls run one at a time on
a second thread, in the order received, because the phone presents one alert
or sheet at a time. Up to 8 calls wait in a queue, and further calls get an
error result. A long tool call, such as a dialog waiting for the user, does
not delay `ping`, `tools/list`, or cancellation.

Every command runs with a timeout. Commands that accept one get it as an
option (`-T` for `termios dialog`, `termios preview`, and `termios share` and
`termios open-in` where supported; `-w` for `termios shortcut`), and the
server stops waiting a margin after that. The share sheet and the Open In
menu wait for the user for up to 10 minutes.

When a timeout expires, the server sends the command `SIGTERM`, which makes a
waiting Termios command close the alert or sheet it shows and exit. It then
sends `SIGKILL` after 1 second and reports the timeout. If the process still has
not exited 2 seconds later (older Termios versions do not let signals
interrupt guest commands), the server stops waiting for it.

`notifications/cancelled` removes a queued call or kills the running command,
and no response is sent for the cancelled request. When stdin closes, calls
already received get up to 5 seconds to finish, then the server cancels the
rest and exits.

## Safety model

- The server runs only the `termios` command and the fixed `termios-*`
  commands resolved on `PATH` at startup, by absolute path, with an argument
  vector built from validated inputs. It never uses a shell. Termios handles a
  command only when it runs as exactly `/usr/local/bin/NAME`, so
  `/usr/local/bin` has to come before any other directory holding a program of
  the same name.
- Every input is checked against the tool's schema: types, enumerations,
  ranges, string and list size limits, and unknown properties. Text arguments
  may not contain NUL characters.
- Values are never mistaken for options. Free text and file names follow
  `--` for the commands that accept it (`termios notify`, `termios share`,
  `termios dialog`, and `termios open-in` where supported); text for
  `termios say` goes through stdin and input for `termios shortcut` through a
  private temporary file. Values that cannot be protected that way are
  restricted: Shortcut names may not begin with `-`, language codes and haptic
  styles must match fixed patterns, and URLs must be absolute with a scheme,
  which also keeps them from looking like options to `termios open` and
  `termios preview`.
- `phone_open_url` opens http and https URLs only, unless the caller sets
  `allow_app_scheme`; `file:`, `javascript:`, `data:`, and `vbscript:` URLs are
  always refused. `phone_web_preview` accepts http and https only.
- Content from outside the conversation (clipboard text, Shortcut output,
  and a web page's title, script result, and console messages) is returned in
  an `untrusted_content` field that names its source and says not to follow
  instructions in it; in the text block it appears as JSON after the same
  label. Tool descriptions tell the model to open only URLs the user asked for
  or its own task created, to run only Shortcuts the user named, and never to
  ask for passwords or codes in dialogs.
- The server reads no files except the clipboard device and its own
  temporary files. `phone_share` and `phone_open_in`, whose purpose is to hand
  named files to the system, resolve each path with symbolic links followed,
  require a readable regular file outside `/proc`, `/sys`, and `/dev`, pass the
  resolved path to the command, and report it in the result. Nothing leaves the
  phone unless the user picks a target in the sheet or menu.
- Web snapshots are written to a private temporary directory (mode 0700),
  checked to be PNG files of at most 16 MiB, encoded into the result, and
  deleted.
- Command output is capped (1 MiB, 8 MiB for `termios preview`, 64 KiB of
  stderr), as are messages from the client (8 MiB per line).

MCP clients are expected to ask the user before running tools. Tools that act
outside the guest (`phone_open_url`, `phone_run_shortcut`, `phone_share`) can
be turned off entirely, by the Termios permission policy or as described
below.

## Configuration

| Option | Effect |
|---|---|
| `--list-tools` | Print the tools and their status, then exit. |
| `--disable TOOL` | Disable a tool; may be repeated. The `phone_` prefix is optional. |
| `--config FILE` | Read a configuration file (see below). |
| `--verbose`, `-v` | Log requests and command lines on stderr. |
| `--version` | Print the server and protocol versions. |

| Environment variable | Effect |
|---|---|
| `TERMIOS_MCP_DISABLE` | Comma-separated tools to disable, such as `run_shortcut,open_url`. |
| `TERMIOS_MCP_CONFIG` | Configuration file, when `--config` is not given. |
| `TERMIOS_MCP_MAX_COMMAND_SECONDS` | Upper bound, in seconds, for any single command run. |
| `TERMIOS_MCP_CLIPBOARD` | Clipboard device (default `/dev/clipboard`). |

Without `--config` or `TERMIOS_MCP_CONFIG`, the server reads
`$XDG_CONFIG_HOME/termios-mcp/config.json` (by default
`~/.config/termios-mcp/config.json`) if it exists:

```json
{
  "disabled_tools": ["phone_run_shortcut", "phone_open_url"],
  "max_command_seconds": 300
}
```

Tools disabled by any of these means are not listed, and calling them gives
the unknown tool error. An unreadable configuration file, an unknown key, or an
unknown tool name stops the server with an error instead of starting with
tools enabled.

## Tests

The tests run on any Linux system with Python 3. They replace the Termios
commands with scripts in `tests/fake-bin` that record their arguments and
print canned output:

```sh
python3 -I -m unittest discover -s tools/termios-mcp/tests -v
```
