# JIT lane

The guest runs Node with `--jitless` and without WebAssembly (see
[Architecture](ARCHITECTURE.md#guest-compatibility-settings)), and the
interpreter executes Node itself instruction by instruction, so JavaScript
tools such as the TypeScript compiler, bundlers and linters are slow in the
guest. Every iOS app can create a `WKWebView`, whose JavaScript and
WebAssembly run with a full JIT in Apple's WebContent process, which free
signing does not restrict. The JIT lane runs selected tools in a hidden web
view and exchanges files with the guest:

```text
guest: termios-jit tsc --noEmit -p .
   |  collects the project's files, builds a request (TLP1)
   v
jit-exec REQUEST RESPONSE                (planned app subcommand; not built yet)
   |  hands the request to a hidden WKWebView
   v
runner.html (no network, own URL scheme)
   |  content cache, then a Web Worker per tool
   v
tool adapter over an in-memory filesystem (tsc, esbuild)
   |  stdout, stderr, exit status, diagnostics, output files
   v
termios-jit prints the output, writes outputs inside the project, exits
with the tool's status; with no lane it runs the guest's own tool
```

The code is in [`tools/wasm-lane/`](../tools/wasm-lane/). This document covers
the measurements, the page and its protocol, the supply chain, the guest front
end, the contract for the app, security, limits and later phases.

## Status

| Part | State | Verified by |
|---|---|---|
| Runner page, protocol, content cache, workers, limits | Built | CI: headless Chrome (DevTools and WebDriver) on `ubuntu-latest`, Safari through `safaridriver` on `macos-26` |
| `tsc` adapter (TypeScript 6.0.3) | Built | Output equal to `tsc` under Node on every fixture, in both engines |
| `esbuild` adapter (esbuild-wasm 0.28.2) | Built | Output, messages and output file bytes equal to esbuild-wasm under Node |
| Guest front end `termios-jit` | Built | Tests through an in-process transport and the HTTP test bridge; runs in the guest for the timing |
| App transport, the planned `jit-exec` subcommand | Contract only | Nothing: the app side is a later step |
| Behaviour inside `WKWebView` on a device | Unknown | Nothing yet; see [What a device has to show](#what-a-device-has-to-show) |

## Measurements

The workflow [`wasm-lane-tests.yml`](../.github/workflows/wasm-lane-tests.yml)
type-checks a generated, service-shaped project of 410 TypeScript files plus
`@types/node` 24.19.2 (`tsc --noEmit -p .`, 16 seeded errors) on three
runners. Ratios are against Node with its JIT on the same machine.

Run [46581225129](https://github.com/xalrk/termios/actions/runs/46581225129)
(medians of three runs, two on macOS; wall time in milliseconds, ratio to
Node with its JIT in parentheses):

| Run | `ubuntu-latest` x86-64, Chrome 158 | `macos-26` arm64, Safari 27.2 | `ubuntu-24.04-arm` |
|---|---:|---:|---:|
| `tsc` 6.0.3 under Node, JIT | 2,126 (1.00) | 2,693 (1.00) | 3,132 (1.00) |
| `tsc` 6.0.3 under `node --jitless` | 7,375 (3.47) | 13,118 (4.87) | 8,361 (2.67) |
| TypeScript 7.0.2 native binary | 451 (0.21) | | 470 (0.15) |
| Lane, cold | 2,036 (0.96) | 4,810 (1.79) | |
| Lane, warm | 1,299 (0.61) | 2,706 (1.00) | |
| Lane, one file changed | 1,138 (0.54) | 3,432 (1.27) | |
| Guest: `tsc` 6.0.3 under guest Node | | | 307,983 (98) |
| Guest: TypeScript 7.0.2 binary | | | 30,790 (9.8) |
| Guest: TypeScript 7.0.2 binary, `--singleThreaded` | | | 23,237 (7.4) |
| Guest: `termios-jit` collecting and hashing the file set | | | 4,073 |

Over three workflow runs the guest's `tsc` 6 took 308, 331 and 429 seconds
(98 to 134 times Node with its JIT on the same runner). Diagnostics were
identical in every engine and in the guest.

What the numbers say:

- In WebKit the lane type-checks at about the speed of Node with its JIT (1.0
  to 1.8 times), and in Chrome slightly faster. The guest's own `tsc` is about
  100 times slower than that. If WebKit on a phone keeps the same ratio to
  the phone's native speed, the lane turns a five-minute check into seconds.
- The TypeScript 7 binary, which `npm install typescript` now installs, is a
  native Go program; interpreted in the guest it is about 10 times slower than
  `tsc` under a JIT, so the lane is still 4 to 10 times faster than the
  guest's best option, but no longer 100 times.
- `node --jitless`, which the guest uses, costs 2.7 to 4.9 times. The
  interpreter multiplies that by a further 30 to 40.
- The front end costs about 4 seconds in the guest for this project (Python
  start-up, listing 595 entries and hashing 3 MB under the interpreter). With
  the lane's run at about 3 seconds, collection is a large share of the total;
  the app could list and hash natively instead (see [the contract](#contract-for-the-app)).

The same project bundled with esbuild (`src/main.ts --bundle
--platform=node`):

| Run | `ubuntu-latest`, Chrome | `macos-26`, Safari | `ubuntu-24.04-arm` |
|---|---:|---:|---:|
| esbuild-wasm 0.28.2 under Node | 947 (1.00) | 2,434 (1.00) | 1,517 (1.00) |
| Lane, cold | 832 (0.88) | 893 (0.37) | |
| Lane, warm | 230 (0.24) | 422 (0.17) | |
| Guest: Alpine's native `esbuild` 0.27.1 | | | 1,496 (0.99) |

esbuild is a Go program, and its native build interpreted in the guest is
already as fast as its WebAssembly build under Node; the lane is 4 to 6 times
faster than either once warm.

Notes on the table:

- "Lane cold" starts a new tool worker and an empty content cache: it includes
  loading the 9 MB compiler and its library files into the page, sending every
  file and the run. "Warm" repeats the run with the worker alive and every file
  cached; only the manifest travels. "One file changed" edits one file between
  runs, so one file's contents travel.
- Times for the lane are wall times from the front end's call to its result,
  through the test driver (Chrome DevTools or WebDriver), which adds its own
  overhead.
- `node --jitless` is the guest's JavaScript engine mode without the
  interpreter's cost; the guest rows add the interpreter. The guest runs Node
  as the runtime launches it: `kernel/exec.c` injects `--jitless --no-lazy
  --max-old-space-size=512` into every Node `execve` (plus `--require`
  polyfills when the root filesystem has them; the plain minirootfs used here
  has none), and the guest's `process.execArgv` showed exactly those flags.
- TypeScript 7, the current `typescript` release on npm, is a native Go
  program. In the guest it runs as an interpreted AArch64 binary, which is the
  comparison that matters for a user who runs `npm install typescript` today.

The file transfer cost was measured by shipping generated file sets of 3, 20
and 100 MB into the page with a trivial run:

| Engine | Set | Inline base64: host ms | Page ms | Binary pack: host ms | Page ms | Already cached: host ms |
|---|---|---:|---:|---:|---:|---:|
| Chrome 158 | 400 files, 3.2 MB | 162 | 22 | 7 | 26 | 3 |
| Chrome 158 | 2,000 files, 20 MB | 927 | 133 | 30 | 152 | 14 |
| Chrome 158 | 5,000 files, 100 MB | 4,601 | 649 | 103 | 721 | 33 |
| Safari 27.2 | 400 files, 3.2 MB | 151 | 31 | 18 | 44 | 10 |
| Safari 27.2 | 2,000 files, 20 MB | 1,122 | 244 | 91 | 271 | 19 |

"Page" is the page's own work: decoding, checking each SHA-256 and caching.

Checking and caching in the page take about 7 ms per MB in Chrome and 13 ms
in Safari; once the files are cached a run costs only the manifest. Base64
inside WebDriver or DevTools messages is the test driver's cost; the app's
transport can hand the page one binary pack through its URL scheme handler
instead, which the "binary pack" columns approximate.

The incremental strategy follows from these figures: content hashes in the
manifest, a content cache in the page that outlives jobs, a warm worker per
tool, and only the contents the page asks for on the wire. A warm run of the
mid-sized project sends 91 KB (the manifest) and a run with one changed file
182 KB; keeping the page alive between jobs saves the 0.2 to 0.5 s of loading
the compiler as well. TypeScript's own `--incremental` mode works on top of
this but was not measured.

## Supply chain

Nothing is installed with npm and nothing from a package runs at install time.
[`vendor.lock.json`](../tools/wasm-lane/vendor.lock.json) pins each tarball by
URL, version and the npm registry's `sha512` integrity value;
[`fetch_vendor.py`](../tools/wasm-lane/fetch_vendor.py) downloads it over HTTPS
from `registry.npmjs.org` only, refuses it unless the digest matches, then
extracts only the listed regular files (no links, absolute paths or `..`) into
`tools/wasm-lane/vendor/`, which Git ignores. It writes `vendor/index.json`
with each file's size and SHA-256 next to the package's name, version,
licence, publication date and tarball digest, and the runner page serves only
the files listed there.

| Package | Version | Published | Licence | Used for |
|---|---|---|---|---|
| `typescript` | 6.0.3 | 2026-04-16 | Apache-2.0 | `lib/typescript.js` and the `lib.*.d.ts` files in the lane; `lib/tsc.js` under Node as the reference |
| `esbuild-wasm` | 0.28.2 | 2026-08-08 | MIT | `esbuild.wasm` and Go's `wasm_exec.js` in the lane; `bin/esbuild` under Node as the reference |
| `@types/node`, `undici-types` | 24.19.2, 7.24.6 | 2026-10-09, 2026-03-25 | MIT | Test fixtures only |
| `@typescript/typescript-linux-x64`, `-linux-arm64` | 7.0.2 | 2026-07-08 | Apache-2.0 | Timing only: the native TypeScript 7 compiler |

Every version was published more than seven days before it was pinned. The
packages are fetched, not committed: the TypeScript compiler alone is 9 MB
and its library files another 10 MB, the WebAssembly build of esbuild is 14
MB, and the lock file records exactly what was fetched. An app build would
fetch them the same way as `app/download-root.sh` fetches the root
filesystem, and bundle the extracted files with their licence files
(`LICENSE.txt` and `ThirdPartyNoticeText.txt` for TypeScript, `LICENSE.md` for
esbuild), which the fetcher extracts. The registry's ECDSA signatures in the
package metadata are not checked; the pinned digest is.

TypeScript 7.0 is a native program and ships no JavaScript compiler, so the
lane uses 6.0, the last JavaScript release. TypeScript 6.0 and 7.0 are meant
to give the same results; see [Limits](#limits).

## The runner page

[`runner.html`](../tools/wasm-lane/runner.html) loads three plain scripts from
`lane/`; there is no build step, framework or remote load. The page:

- keeps a content cache keyed by SHA-256 (384 MiB, least recently used
  dropped first; files of the running job are kept);
- starts one Web Worker per tool and keeps it between jobs, so the tool's code
  stays parsed and compiled;
- builds an in-memory filesystem per job (`lane/vfs.js`) that mirrors the
  guest's absolute paths, so tools print the same file names they would print
  in the guest;
- enforces the limits below, cancels a job by terminating its worker, and
  replaces the worker after a cancellation, a time-out or a crash.

The worker is created from a `blob:` URL, so it inherits the page's
Content-Security-Policy whatever headers the host sends with the scripts.

### Message protocol (version 1)

Messages are JSON objects with a type `t` and, for jobs, an `id` chosen by the
host. The host delivers a message by calling `termiosLane.post(message)` (the
object or its JSON text). The page answers through the first available path:
the `WKScriptMessageHandler` named `termiosLane`, the parent window when the
page is framed (there `ArrayBuffer`s may be transferred), or a queue that
`termiosLane.drain(milliseconds)` returns, which resolves early when a message
arrives.

| Host to page | Fields | Effect |
|---|---|---|
| `hello` | | Page answers `ready`. |
| `begin` | `id`, `tool`, `args`, `cwd`, `env`, `options`, `files`, `roots` | Validates the manifest and answers `need`. |
| `data` | `id`, `blobs: [{h, b64}]` or `[{h, buf}]` | Contents for hashes the page asked for. Each blob is hashed and checked. |
| `pack` | `id`, `url` | The page fetches one TLP1 container from its own origin and takes the blobs in it. |
| `run` | `id` | Runs as soon as nothing is missing; repeats `need` if something is. |
| `cancel` | `id` | Stops the job; the page answers `result` with status `cancelled`. |
| `stats`, `drop-cache`, `stop-workers` | | Cache and worker housekeeping. |

| Page to host | Fields |
|---|---|
| `ready` | `protocol`, `tools` (package and version per tool), `limits`, `cache`, `engine` (user agent), `wasm`, `isolated` |
| `need` | `id`, `h`: the hashes whose contents the page does not hold |
| `progress` | `id`, `phase`, `n` (for example files read so far) |
| `out` | `id`, `files: [{p, h, n, b64}]`: output files, in messages of at most 4 MiB |
| `result` | `id`, `status` (`ok`, `timeout`, `cancelled`), `exit_code`, `stdout`, `stderr`, `truncated`, `diagnostics`, `outputs` (`{p, h, n}`), `removed`, `misses`, `outside`, `tool_version`, `timing`, `memory` |
| `error` | `id`, `code`, `message` |

A manifest entry in `files` is one of `{p, s, h, m}` (a file with contents,
size, SHA-256 and mode), `{p, s}` (a file that exists but was not sent),
`{p, l}` (a symbolic link and its target) or `{p, d: true}` (a directory).
Paths are absolute and normalized. `roots` names the directories whose
complete listing is in `files`.

Job options: `timeout_ms` (at most 600,000), `lib_dir` (tsc),
`require_version` (refuse to run unless the tool's version equals it or starts
with it followed by a dot), `verify` (default true: hash every blob),
`run_when_complete`.

Error codes: `bad-request`, `bad-path`, `bad-hash`, `duplicate-id`,
`unknown-tool`, `unknown-job`, `too-large`, `hash-mismatch`, `bad-pack`,
`version-mismatch`, `tool-load-failed`, `tool-crashed`, `output-too-large`,
`vendor-missing`.

| Limit | Value |
|---|---|
| Entries in one job | 200,000 |
| Listed sizes (sent or not) | 2 GiB |
| Contents in one job | 512 MiB |
| Content cache | 384 MiB |
| Output files of one job | 64 MiB |
| stdout and stderr, each | 16 MiB (then cut, `truncated: true`) |
| Run time | the job's `timeout_ms`, at most 10 minutes |

### Files the job did not supply

The guest cannot answer a tool's file reads synchronously during a run (that
is phase 2), so the page records two things and returns them with the result:

- `misses`: files that were listed without contents and that the tool read;
- `outside`: paths the tool looked up outside every listed root.

The front end sends the missing contents, adds the outside paths that exist,
and runs again, at most four times. A project whose `tsconfig.json` extends a
file in a parent directory, or with an `allowJs` file the collection policy did
not send, completes in a second round; a fixture tests both.

### TLP1 container

Requests, responses and packs share one binary layout: the 4 bytes `TLP1`, a
32-bit little-endian header length, a UTF-8 JSON header, then the blob
region. The header's `blobs` array lists `{h, o, n}`: SHA-256, offset from the
start of the blob region and length. Implementations are
`lane/pack.js` and `encode_pack`/`decode_pack` in `termios_jit.py`; a test
round-trips a container through both.

## Tools

### tsc

[`adapters/tsc.js`](../tools/wasm-lane/adapters/tsc.js) calls TypeScript's own
`ts.executeCommandLine` with a `ts.System` over the in-memory filesystem. All
command-line behaviour is therefore the compiler's: option parsing, `-p` and
`-b`, `tsconfig.json` with `extends`, `include`, `exclude`, `files`, `paths`,
`typeRoots` and `types`, `node_modules/@types`, `package.json` `exports` and
`types`, symbolic links, `--showConfig`, `--listFilesOnly`, emitting into the
returned output files, and `--incremental` with its build information file. The
result also carries the diagnostics as JSON (`file`, `line`, `column`, `code`,
`category`, `message`, `start`, `length`), collected the same way the compiler
reports them, and `diagnostics_match_text`, which is true when the printed
text begins with exactly those diagnostics. `--watch` reports that the host
does not support it.

The compiler's library files are mounted read-only at `lib_dir`, by default
`/__termios_lane__/typescript/lib`. When the project has its own
`node_modules/typescript`, the front end mounts them at that package's `lib`
directory so that `--listFiles` output and diagnostics in library files print
the same paths, and asks for the same major and minor version
(`TERMIOS_JIT_TSC_VERSION=any` turns that off).

### esbuild

[`adapters/esbuild.js`](../tools/wasm-lane/adapters/esbuild.js) runs the
official `esbuild.wasm` as the `esbuild` command. Go's js/wasm runtime makes
its file and process calls through `globalThis.fs` and `globalThis.process` in
Node's callback style; the adapter provides both over the in-memory
filesystem, with stdout and stderr captured and files written on close. Every
option, the resolver, the output and the messages are therefore esbuild's
own. The same shim fits other Go programs built for js/wasm.

Guest Node cannot run `esbuild-wasm` at all, because the runtime starts Node
without WebAssembly; the guest alternative is Alpine's native `esbuild`
package under the interpreter, which the guest timing includes.

### Adding a tool

1. Pin its package in `vendor.lock.json` (registry tarball, version older than
   seven days, `sha512` integrity, licence, the files to extract) and add the
   files the page needs to the `lane` group.
2. Write `adapters/NAME.js`. It calls `LaneTools.register({name, init(ctx),
   run(job, vfs, io)})`. `init` loads the tool from `ctx.base + 'vendor/...'`
   and returns `{version}`; `run` gets `job.args`, `job.cwd`, `job.env` and
   `job.options` and a `LaneVFS`, and returns `{exit_code, stdout, stderr}` and
   optionally `diagnostics`. Files written to the VFS come back as outputs.
3. Add the tool to `TOOLS` in `lane/runner.js` and to `TOOLS` in
   `termios_jit.py`, with a collection policy (which files to send with
   contents; the rest are listed and fetched on a miss).
4. Add fixtures and an equivalence test in `tests/run_tests.py` that compares
   the lane with the same package run under Node.

Tools fit when they are pure JavaScript or WebAssembly, read and write files
but need no native add-ons, sockets, subprocesses or file watching, and finish
within the time limit.

## Guest front end

[`termios-jit`](../tools/wasm-lane/termios-jit) is a POSIX shell wrapper around
[`termios_jit.py`](../tools/wasm-lane/termios_jit.py) (Python standard library).
Without `python3` the wrapper runs the guest's own tool.

```sh
termios-jit tsc --noEmit -p .
termios-jit esbuild src/main.ts --bundle --platform=node --outfile=dist/main.js
```

It finds the project root (the nearest directory with `.git`, else the
current directory), lists every file under it except `.git`, and sends
contents by tool policy: for `tsc`, TypeScript sources and JSON files outside
`node_modules`, and only `package.json` and declaration files inside it; for
`esbuild`, every file up to 8 MiB outside `node_modules` and `package.json`
inside it. Everything else is listed and fetched when a tool reads it. The
first request carries only the manifest; the lane answers with the hashes it
lacks, and only those contents are sent. It then prints stdout and stderr
and exits with the tool's status.

Output files are written only when the path is absolute, normalized, inside
the project root, and every existing parent directory resolves inside the
root; a symbolic link at the target is refused, and contents must match their
SHA-256. Files are written through a temporary file and renamed.

When the lane cannot run the job (no transport, the transport fails, a
version mismatch, a refused job or any non-`ok` status), the front end runs
`node_modules/.bin/TOOL` from the nearest directory that has one, else `TOOL`
from `PATH`, with the same arguments.

| Variable | Effect |
|---|---|
| `TERMIOS_JIT=off` | Always run the guest tool. |
| `TERMIOS_JIT_TRANSPORT` | `cmd:PROGRAM ARGS` (runs `PROGRAM ARGS REQUEST RESPONSE`) or `http://HOST:PORT` (the test bridge). Default: `cmd:/usr/local/bin/termios jit-exec` when that file exists. |
| `TERMIOS_JIT_FALLBACK=0` | Exit 69 instead of running the guest tool. |
| `TERMIOS_JIT_SEND=all` | Send all contents in the first request. |
| `TERMIOS_JIT_TIMEOUT` | Seconds for the run (default 600). |
| `TERMIOS_JIT_STATS=1` | Print a timing line on stderr. |
| `TERMIOS_JIT_RESULT=FILE` | Write the lane's response header as JSON. |
| `TERMIOS_JIT_TSC_VERSION=any` | Skip the TypeScript version check. |

The test transport is `host/lane_host.py serve`, which runs the page in a
browser and accepts requests on `POST /job`; `lane_host.py client URL REQUEST
RESPONSE` behaves like the planned `jit-exec` subcommand against it.

## Contract for the app

### The planned `jit-exec` subcommand

```text
jit-exec [-T SECONDS] REQUEST RESPONSE
```

A planned subcommand of the `termios` command, in the style of [the other guest
commands](GUEST_COMMANDS.md), that reads one request file and writes one response file through the guest
filesystem.

**Request.** A TLP1 container whose header is:

| Key | Value |
|---|---|
| `protocol` | 1 |
| `kind` | `"request"` |
| `tool` | `"tsc"` or `"esbuild"` |
| `args` | Arguments as the tool receives them, without the tool name. |
| `cwd` | Absolute guest path. |
| `env` | Selected environment variables (`NODE_ENV`, `NO_COLOR`, `TZ`). |
| `options` | Job options from the page protocol. |
| `files`, `roots` | The manifest as in `begin`. |

The blobs are the contents to send; any subset of the manifest's hashes.

**Response.** A TLP1 container whose header is the page's `result` message
without `t` and `id`, plus `protocol: 1` and `kind: "response"`, with the
output files' contents as blobs. `status` is one of:

| Status | Meaning | Front end does |
|---|---|---|
| `ok` | The tool ran; `exit_code`, `stdout`, `stderr`, `outputs`, `misses`, `outside` are set. | Sends misses or runs again if needed, else finishes. |
| `need` | `missing` lists hashes neither the request nor the lane's cache holds. Nothing ran. | Sends a new request carrying those contents. |
| `timeout` | The run passed `timeout_ms`; the worker was stopped. | Falls back. |
| `cancelled` | The job was cancelled. | Exits 130. |
| `error` | `error: {code, message}` with a page error code, or `lane-unavailable`, `lane-crashed`, `too-large`. | Falls back. |

**Exit status of `jit-exec`.** 0 when a response file was written
(whatever its status); 2 for a usage error or an unreadable or invalid
request; 4 when the whole exchange passed `-T` (default: the job's timeout
plus 60 seconds); 5 when denied by policy; 69 when the lane cannot start (no
web view, page failed to load); 128 plus the signal number when cancelled.

**Behaviour the app must provide:**

- Read the request through the guest filesystem; refuse requests above 512 MiB
  with exit 2.
- Optionally accept a request whose manifest the front end left empty with a
  `collect` option naming the project root and tool, and list and hash the
  files natively; the front end's collection costs about 4 seconds in the guest
  for a 600-file project. This is not built and not part of version 1.
- Keep one hidden runner per app process between jobs, so the worker stays
  warm and the content cache holds; run one job at a time and queue others.
- Deliver the request: either serve it to the page as `pack` from the URL
  scheme handler (one binary read, no base64) after `begin`, or send `begin`
  and `data` messages through `callAsyncJavaScript`. Then send `run`.
- Answer `need` from the request's blobs; when the request lacks them, write a
  `need` response.
- Cancel on Ctrl-C and the other signals the guest commands handle, by posting
  `cancel`, and on its own deadline.
- Treat `webViewWebContentProcessDidTerminate` as `error`/`lane-crashed`
  (usually the WebContent memory limit), drop the runner, and create a new one
  for the next job.
- Write the response atomically.

### Hosting the page in WKWebView

- Serve `runner.html`, `lane/`, `adapters/` and the extracted vendor files
  from the app bundle through a `WKURLSchemeHandler` on a private scheme (for
  example `termios-lane:`), read-only, with correct MIME types
  (`text/javascript`, `application/wasm`, `application/json`), and send the
  page's Content-Security-Policy as a header on every response, as
  `host/lane_host.py` does.
- Use `WKWebsiteDataStore.nonPersistentDataStore` and a configuration with no
  other script message handlers than `termiosLane` and no user scripts.
- Allow navigation only to the runner page's URL; cancel every other
  navigation and return `nil` from `createWebViewWithConfiguration`.
- Keep the view hidden: in the window hierarchy but not visible, or offscreen.
  Whether a view that is not on screen is throttled is unknown.
- Never pass page output to the guest except as the response file; the
  front end treats it as data.

## Security

- **No network.** The page's policy is `default-src 'none'; script-src 'self'
  'wasm-unsafe-eval'; worker-src blob:; connect-src 'self'` plus `none` for
  styles, images, fonts, media, objects, frames, forms and base URIs. Tool code
  runs in workers created from `blob:` URLs, which inherit that policy. A test
  tries `fetch`, `WebSocket`, an image, a script element and `sendBeacon` from
  the page, and `fetch`, synchronous `XMLHttpRequest`, `importScripts`,
  `WebSocket`, `eval` and `Function` from a worker, against a server on
  another port; all must fail and the server must see no request. It runs with
  and without the server's CSP header. `connect-src 'self'` reaches only the
  page's own origin: the app's scheme handler, which serves the read-only
  bundle and the job's pack.
- **File access** is limited to the supplied set: the tool sees an in-memory
  filesystem built from the manifest, and nothing else exists for it.
- **Outputs** go through the front end's path checks before anything is
  written in the guest.
- **Contents** are verified against their SHA-256 in the page; the front end
  verifies outputs the same way.
- **Resources.** Runs are bounded by `timeout_ms`, after which the worker is
  terminated; sizes are bounded by the limits above. Memory is bounded only by
  the WebContent process limit; when the process is killed the job fails and
  the next one starts a new page.
- **The app host** must use a non-persistent data store, register no message
  handlers beyond `termiosLane`, allow no navigation, and serve nothing from
  the scheme handler except the bundle and the current job's pack.
- **Trust.** The lane runs third-party tool code (TypeScript, esbuild) pinned
  by digest. Projects are untrusted input to those tools, which are built to
  handle them; their output is untrusted text for the guest.

## Limits

- Each tool needs an adapter. This is not Node compatibility: tools that need
  native add-ons, child processes, sockets, file watching (`tsc --watch`, dev
  servers) or a terminal do not fit.
- A tool's file reads are answered from the supplied set. Reads of files that
  were not sent cost another round trip, and files outside the project root
  are found only when a tool looks them up (parent `tsconfig.json`, a
  `node_modules` higher up); probes under `/proc`, `/sys` and `/dev` are
  ignored.
- TypeScript in the lane is 6.0.3. A project pinned to another 6.x minor, or
  to 5.x, falls back to its own compiler unless the version check is turned
  off; a project on TypeScript 7 also falls back by default. TypeScript 6.0
  deprecates options such as `baseUrl`, `moduleResolution: node10` and
  `target: es5` (error TS5101 unless `ignoreDeprecations` is set).
- Files are type-checked as of the moment they were collected; file
  modification times are not carried.
- Every run sends at least the manifest. For very large trees (tens of
  thousands of files) the listing itself costs time in the interpreted
  front end.

## Later phases

### Phase 2: synchronous file access

A worker can block on `Atomics.wait` while the host answers a file request,
which turns the lane's filesystem into a synchronous view of the guest's: no
collection policy, no extra rounds, and large `node_modules` trees cost only
what the tool reads. This needs `SharedArrayBuffer`, which needs
cross-origin isolation (`Cross-Origin-Opener-Policy: same-origin` and
`Cross-Origin-Embedder-Policy: require-corp` on the page's responses, which the
scheme handler can send; `lane_host.py serve --isolate` sends them for
trying it; with them, headless Chrome reports `crossOriginIsolated` and the
lane runs unchanged). A WASI-shaped interface (`path_open`, `fd_read`, `fd_readdir`,
`path_filestat_get`) between the worker and the native side keeps it
tool-neutral. To be proven on a device: that `crossOriginIsolated` becomes true
for a page served from a custom scheme in WKWebView on iOS 26 and 27; the
latency of one request through a script message handler and back into a
waiting worker; and that the WebContent process is not suspended while the
app's guest thread waits.

### Phase 3: guest Node's WebAssembly through the lane

The runtime starts guest Node with `--no-expose-wasm` and relies on polyfills
for packages that need WebAssembly. A guest-side `WebAssembly` object could
instead compile and run modules in the lane, with memory and imports
marshalled across the bridge. That suits coarse calls (one `transform` of a
whole file, as esbuild-wasm, swc or a Rust formatter make) and not
fine-grained calls into shared memory. To be proven: the cost of one call
round trip from guest Node through the native side into the page; whether
modules that import many host functions can be served at all; and the memory
needed when the guest and the page each hold a copy of large buffers.

## What a device has to show

None of the following can be checked without an iPhone:

- that the page loads from the app's scheme handler and the CSP header and
  `blob:` workers behave as in desktop Safari;
- the WebContent memory ceiling for the type-check of a real project, and
  what happens at it;
- whether a hidden or off-screen web view, or a backgrounded app, slows or
  suspends the worker;
- the real costs of the request path: guest filesystem read, native
  hand-off, and the page's fetch of the pack;
- the speed of WebKit's JIT on the phone relative to the guest, which the
  ratios above only estimate from desktop Safari and a Linux runner.

`termios preview -e` can time the runner page on a device today, with no new
app code, by serving `tools/wasm-lane` from the guest over HTTP and
evaluating a job script in the preview sheet.
