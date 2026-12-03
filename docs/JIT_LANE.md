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
guest: termios jit tsc --noEmit -p .
   |  writes a small request (TLP1): tool, arguments, project root
   v
termios jit-exec REQUEST RESPONSE        (app, app/GuestJit.m)
   |  lists and hashes the project and the tool's own files through the
   |  guest filesystem, then drives a WKWebView the user never sees
   v
runner.html (termios-lane: scheme, no network)
   |  content cache, then a Web Worker per tool
   v
tool adapter over an in-memory filesystem (tsc, esbuild)
   |  stdout, stderr, exit status, diagnostics, output files
   v
termios jit prints the output, writes outputs inside the project, exits
with the tool's status; with no lane it runs the guest's own tool
```

| Part | Where |
|---|---|
| Runner page and tool adapters (app resource) | [`app/JitLane.bundle/`](../app/JitLane.bundle/) |
| `termios jit-exec` | [`app/GuestJit.m`](../app/GuestJit.m), [`app/GuestJitPure.m`](../app/GuestJitPure.m) (message checks, container), [`app/GuestJitCore.c`](../app/GuestJitCore.c) (portable: manifest, scheme paths) |
| Guest front end and `termios jit setup` (root filesystem overlay) | [`app/RootfsPatch.bundle/files/usr/local/`](../app/RootfsPatch.bundle/files/usr/local/) |
| Lock file, test host, tests, timing | [`tools/wasm-lane/`](../tools/wasm-lane/) |

This document covers the measurements, the page and its protocol, how the
tools reach the phone, the guest front end, `termios jit-exec`, security,
limits, later phases and the first session on a device.

## Status

| Part | State | Verified by |
|---|---|---|
| Runner page, protocol, content cache, workers, limits | Built | CI: headless Chrome (DevTools and WebDriver) on `ubuntu-latest`, Safari through `safaridriver` on `macos-26` |
| `tsc` adapter (TypeScript 6.0.3) | Built | Output equal to `tsc` under Node on every fixture, in both engines |
| `esbuild` adapter (esbuild-wasm 0.28.2) | Built | Output, messages and output file bytes equal to esbuild-wasm under Node |
| Guest front end `termios jit` | Built | Tests through an in-process transport and the HTTP test bridge; runs in the guest for the timing |
| `termios jit setup` | Built | CI: with BusyBox tools only on `ubuntu-latest`, and in the Termios guest (BusyBox `wget` over HTTPS, before Python is installed) on `ubuntu-24.04-arm` |
| `termios jit-exec` | Built | CI: the app compiles (`IPA build`); its portable parts are unit-tested on Linux and macOS, and its manifest equals the front end's on every fixture; the `jit` capability is tested with the permission core |
| Behaviour inside `WKWebView` on a device | Unknown | Nothing yet; see [First device session](#first-device-session) |

## Measurements

The workflow [`wasm-lane-tests.yml`](../.github/workflows/wasm-lane-tests.yml)
type-checks a generated, service-shaped project of 410 TypeScript files plus
`@types/node` 24.19.2 (`tsc --noEmit -p .`, 16 seeded errors) on three
runners. Ratios are against Node with its JIT on the same machine.

Run [46590473296](https://github.com/xalrk/termios/actions/runs/46590473296)
(medians of three runs, two on macOS; wall time in milliseconds, ratio to
Node with its JIT in parentheses). The tools' own files travel with the job,
as they do on a phone:

| Run | `ubuntu-latest` x86-64, Chrome 158 | `macos-26` arm64, Safari 27.2 | `ubuntu-24.04-arm` |
|---|---:|---:|---:|
| `tsc` 6.0.3 under Node, JIT | 3,337 (1.00) | 3,815 (1.00) | 3,079 (1.00) |
| `tsc` 6.0.3 under `node --jitless` | 11,636 (3.49) | 11,307 (2.96) | 8,419 (2.73) |
| TypeScript 7.0.2 native binary | 711 (0.21) | | 477 (0.15) |
| Lane, cold | 3,752 (1.12) | 5,737 (1.50) | |
| Lane, warm | 2,007 (0.60) | 3,682 (0.97) | |
| Lane, one file changed | 1,662 (0.50) | 3,818 (1.00) | |
| Guest: `tsc` 6.0.3 under guest Node | | | 338,684 (110) |
| Guest: TypeScript 7.0.2 binary | | | 31,907 (10.4) |
| Guest: TypeScript 7.0.2 binary, `--singleThreaded` | | | 25,709 (8.3) |
| Guest: Python front end listing and hashing (706 entries, 16 MB) | | | 3,250 first run, 347 with its hash cache |

Over four workflow runs the guest's `tsc` 6 took 308, 331, 339 and 429
seconds (98 to 134 times Node with its JIT on the same runner). Diagnostics
were identical in every engine and in the guest.

What the numbers say:

- In WebKit the lane type-checks at about the speed of Node with its JIT
  (warm 1.0 times, cold 1.5 times with the 16 MB of compiler and library
  files sent once), and in Chrome slightly faster. The guest's own `tsc` is
  about 100 times slower than that. If WebKit on a phone keeps the same ratio
  to the phone's native speed, the lane turns a five-minute check into
  seconds.
- The TypeScript 7 binary, which `npm install typescript` now installs, is a
  native Go program; interpreted in the guest it is about 8 to 10 times
  slower than `tsc` under a JIT, so the lane is still about 8 to 10 times
  faster than the guest's best option once warm, but no longer 100 times.
- `node --jitless`, which the guest uses, costs 2.7 to 3.5 times. The
  interpreter multiplies that by a further 40.
- Listing and hashing the job's files in interpreted Python takes 3.3 seconds
  the first time and 0.35 seconds once the hash cache knows the files.
  `termios jit-exec` lists and hashes natively instead (see
  [termios jit-exec](#termios-jit-exec)); its cost on a phone is one of the
  [first device session](#first-device-session) measurements.
- `termios jit setup` ran in the guest in 6.4 seconds (BusyBox `wget` over
  HTTPS under the interpreter, two downloads and their sha512 checks), and a
  lock entry with a wrong sha512 was refused with status 1.

The same project bundled with esbuild (`src/main.ts --bundle
--platform=node`):

| Run | `ubuntu-latest`, Chrome | `macos-26`, Safari | `ubuntu-24.04-arm` |
|---|---:|---:|---:|
| esbuild-wasm 0.28.2 under Node | 1,425 (1.00) | 1,643 (1.00) | 1,509 (1.00) |
| Lane, cold (sends the 14 MB `esbuild.wasm` once) | 2,333 (1.64) | 2,723 (1.66) | |
| Lane, warm | 366 (0.26) | 480 (0.29) | |
| Guest: Alpine's native `esbuild` 0.27.1 | | | 1,552 (1.03) |

esbuild is a Go program, and its native build interpreted in the guest is
already as fast as its WebAssembly build under Node; the lane is 3 to 4 times
faster than either once warm.

Notes on the table:

- "Lane cold" starts a new tool worker and an empty content cache: it includes
  sending the compiler (9 MB) and its library files, loading them into the
  worker, sending every project file and the run. "Warm" repeats the run with the worker alive and every file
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

The file transfer cost was measured in run
[46581225129](https://github.com/xalrk/termios/actions/runs/46581225129) by
shipping generated file sets of 3, 20 and 100 MB into the page with a trivial
run:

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
mid-sized project sends 112 KB (the manifest, the tool's files included) and
a run with one changed file 225 KB, against 16 MB for a cold run; keeping the
page alive between jobs saves the 0.2 to 0.5 s of loading the compiler as
well. TypeScript's own `--incremental` mode works on top of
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
and its library files another 4 MB, the WebAssembly build of esbuild is 14
MB, and the lock file records exactly what was fetched. The registry's ECDSA
signatures in the package metadata are not checked; the pinned digest is.

### How the tools reach the phone

The app bundle carries only this project's code: the runner page and the two
adapters (`app/JitLane.bundle`, 52 KB) and the guest front end in the root
filesystem overlay (`termios-jit`, `termios_jit.py`, `setup.sh` and
`vendor.lock.tsv`, 73 KB). The app downloads nothing. The tools' own files are
installed inside the guest by the user:

```sh
termios jit setup          # once; about 27 MB in /usr/local/lib/termios-jit/vendor
termios jit setup --check  # exit 0 when installed
```

`setup.sh` is POSIX `sh` that needs only BusyBox (`wget` or `curl`,
`sha512sum`, `tar`), so it works on a fresh root filesystem before Python is
installed. It reads `vendor.lock.tsv`, generated from `vendor.lock.json` by
`fetch_vendor.py --write-tsv` and checked against it in CI: one line per lane
package with the tarball URL (only `https://registry.npmjs.org/` is
accepted), the sha512 in hex, the target directory and the files to install.
A tarball whose sha512 differs is refused before anything is unpacked; only
the listed regular files (with the licence files) are installed, and a
marker records the version and digest. `--from DIR` installs from tarballs
copied into the guest instead of the network.

At run time the tool's files are part of the job like the project's files:
`termios jit-exec` (or the Python front end) lists and hashes them under
`options.tool_dir`, the page asks for the contents it does not hold, and the
worker loads the compiler and `esbuild.wasm` from those bytes. After the first
job they stay in the page's content cache, so later jobs send only their
hashes.

TypeScript 7.0 is a native program and ships no JavaScript compiler, so the
lane uses 6.0, the last JavaScript release. TypeScript 6.0 and 7.0 are meant
to give the same results; see [Limits](#limits).

## The runner page

[`runner.html`](../app/JitLane.bundle/runner.html) loads three plain scripts
from `lane/`; there is no build step, framework or remote load. The page:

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
Content-Security-Policy whatever headers the host sends with the scripts. The
tool's own scripts (the compiler, Go's `wasm_exec.js`) arrive with the job;
the worker runs them through `blob:` URLs made from those bytes, which is why
the policy allows `blob:` scripts. That permits nothing on the network, and
`eval` and `Function` stay forbidden.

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
| `ready` | `protocol`, `tools` (the tool names), `limits`, `cache`, `engine` (user agent), `wasm`, `isolated` |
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

Job options: `tool_dir` (required: the directory in the manifest that holds
the tool's own files, with their `package.json`), `timeout_ms` (at most
600,000), `lib_dir` (tsc), `require_version` (refuse to run unless the tool's
version, read from its `package.json`, equals it or starts with it followed by
a dot), `verify` (default true: hash every blob), `run_when_complete`. A
change in the tool's files starts a new worker.

Error codes: `bad-request`, `bad-path`, `bad-hash`, `duplicate-id`,
`unknown-tool`, `unknown-job`, `too-large`, `hash-mismatch`, `bad-pack`,
`tool-missing`, `version-mismatch`, `tool-load-failed`, `tool-crashed`,
`output-too-large`.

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

[`adapters/tsc.js`](../app/JitLane.bundle/adapters/tsc.js) calls TypeScript's own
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

The compiler and its library files are part of the job, under
`options.tool_dir`; the compiler finds its library files next to itself, in
`tool_dir/lib`. When the project has its own `node_modules/typescript`, the
front end sets `lib_dir` to that package's `lib` directory, so `--listFiles`
output and diagnostics in library files print the same paths as the
project's own compiler, and asks for the same major and minor version
(`TERMIOS_JIT_TSC_VERSION=any` turns that off).

### esbuild

[`adapters/esbuild.js`](../app/JitLane.bundle/adapters/esbuild.js) runs the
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
   seven days, `sha512` integrity, licence, `group: "lane"`, the files to
   extract and the `guest_files` the lane needs), then regenerate the guest
   lock file with `fetch_vendor.py --write-tsv
   app/RootfsPatch.bundle/files/usr/local/lib/termios-jit/vendor.lock.tsv`.
2. Write `app/JitLane.bundle/adapters/NAME.js`. It calls
   `LaneTools.register({name, init(ctx), run(job, vfs, io)})`. `init` loads
   the tool from its own files with `ctx.file(path)` (bytes) and
   `ctx.script(path)` (runs a script) and returns `{version}`; `run` gets
   `job.args`, `job.cwd`, `job.env` and `job.options` and a `LaneVFS`, and
   returns `{exit_code, stdout, stderr}` and optionally `diagnostics`. Files
   written to the VFS come back as outputs.
3. Add the tool to `TOOLS` in `lane/runner.js`, to `TOOLS` in
   `termios_jit.py` (collection policy, package directory, the files the lane
   needs) and to `jit_policy_named` and `jit_policy_supply` in
   `app/GuestJitCore.c`. `tests/manifest_equal.py` checks that the two
   collections agree.
4. Add fixtures and an equivalence test in `tests/run_tests.py` that compares
   the lane with the same package run under Node.

Tools fit when they are pure JavaScript or WebAssembly, read and write files
but need no native add-ons, sockets, subprocesses or file watching, and finish
within the time limit.

## Guest front end

[`termios-jit`](../app/RootfsPatch.bundle/files/usr/local/bin/termios-jit) is a
POSIX shell wrapper around
[`termios_jit.py`](../app/RootfsPatch.bundle/files/usr/local/lib/termios-jit/termios_jit.py)
(Python standard library). The root filesystem overlay installs
both, with `setup.sh` and `vendor.lock.tsv`, under `/usr/local`. Without
`python3` the wrapper runs the guest's own tool; `termios jit setup` works
without it.

```sh
termios jit setup
termios jit tsc --noEmit -p .
termios jit esbuild src/main.ts --bundle --platform=node --outfile=dist/main.js
```

The project root is the nearest directory with `.git`, else the current
directory. The job lists every file under it except `.git`, `.hg` and `.svn`
and hashes the files the tool's policy expects it to read: for `tsc`,
TypeScript sources and JSON files outside `node_modules`, and only
`package.json` and declaration files inside it; for `esbuild`, every file up
to 8 MiB outside `node_modules` and `package.json` inside it. Everything else
is listed and fetched when a tool reads it. The tool's own files under
`TERMIOS_JIT_HOME/vendor` are added the same way.

With the app's `termios jit-exec` as transport, the front end sends only the
tool, arguments, project root and options (`collect` in the request), and the
app lists and hashes natively, answers the page's requests for contents from
the guest filesystem and handles the extra rounds for missed files itself.
With other transports (the test bridge), the Python front end builds the
manifest, reusing hashes from `~/.cache/termios-jit/hashes.json` while a
file's size, modification time and inode are unchanged; the first request
carries only the manifest and only the contents the lane asks for follow.
`tests/manifest_equal.py` checks that both collections give the same manifest
on every fixture.

Output files are written only when the path is absolute, normalized, inside
the project root, and every existing parent directory resolves inside the
root; a symbolic link at the target is refused, and contents must match their
SHA-256. Files are written through a temporary file and renamed.

When the lane cannot run the job (no transport, the transport fails, the
tools are not installed, a version mismatch, a refused job or any non-`ok`
status), the front end runs `node_modules/.bin/TOOL` from the nearest
directory that has one, else `TOOL` from `PATH`, with the same arguments.

| Variable | Effect |
|---|---|
| `TERMIOS_JIT=off` | Always run the guest tool. |
| `TERMIOS_JIT_TRANSPORT` | `cmd:PROGRAM ARGS` (runs `PROGRAM ARGS REQUEST RESPONSE`) or `http://HOST:PORT` (the test bridge). Default: `cmd:/usr/local/bin/termios jit-exec` when that file exists. |
| `TERMIOS_JIT_HOME` | Where `vendor/` is (default: the directory of `termios_jit.py`, `/usr/local/lib/termios-jit`). |
| `TERMIOS_JIT_COLLECT` | `python` or `native`; by default native when the transport is `termios jit-exec`. |
| `TERMIOS_JIT_HASH_CACHE=off` | Do not reuse hashes. |
| `TERMIOS_JIT_FALLBACK=0` | Exit 69 instead of running the guest tool. |
| `TERMIOS_JIT_SEND=all` | Send all contents in the first request. |
| `TERMIOS_JIT_TIMEOUT` | Seconds for the run (default 600). |
| `TERMIOS_JIT_STATS=1` | Print a timing line on stderr. |
| `TERMIOS_JIT_RESULT=FILE` | Write the lane's response header as JSON. |
| `TERMIOS_JIT_TSC_VERSION=any` | Skip the TypeScript version check. |

The test transport is `host/lane_host.py serve`, which runs the page in a
browser and accepts requests on `POST /job`; `lane_host.py client URL REQUEST
RESPONSE` behaves like `termios jit-exec` against it.

## termios jit-exec

```text
jit-exec [-T SECONDS] REQUEST RESPONSE
```

A guest command (see [Guest commands](GUEST_COMMANDS.md)) in
[`app/GuestJit.m`](../app/GuestJit.m) that reads one request file and writes
one response file through the guest filesystem. Programs call it through
`termios jit`; it is not meant to be typed.

The job runs code the program supplies, so every job asks the permission
broker for the capability `jit` ("Run tools in the JIT lane"), which is off
until the user turns it on in Settings, Permissions, and off in safe mode
([Guest permission policy](GUEST_POLICY.md#capabilities)). The prompt, at
`ask` or `session`, shows the tool, its arguments, the directory, where the
files come from and the tool's directory. While it is off, `termios jit-exec`
exits 5 and `termios jit` runs the guest's own tool.

**Request.** A TLP1 container, at most 600 MiB, whose header is:

| Key | Value |
|---|---|
| `protocol` | 1 |
| `kind` | `"request"` |
| `tool` | `"tsc"` or `"esbuild"` |
| `args` | Arguments as the tool receives them, without the tool name. |
| `cwd` | Absolute, normalized guest path. |
| `env` | Selected environment variables (`NODE_ENV`, `NO_COLOR`, `TZ`). |
| `options` | Job options from the page protocol; `tool_dir` is required. |
| `files`, `roots` | The manifest as in `begin`, with the contents as blobs (any subset of the manifest's hashes). |
| `collect` | Instead of a manifest: `{policy, roots, tool_dir, tool_files}`. The command lists and hashes `roots` with the tool's policy and the files under `tool_dir` matching `tool_files`, and answers the page's requests for contents from the guest filesystem, checking each against its hash. |

Every path must be absolute and normalized before the permission check
(`GuestJitPure.m`, `jit_check_request`), and every blob must match its
SHA-256 before anything runs.

**Response.** A TLP1 container whose header is the page's `result` message
without `t` and `id`, plus `protocol: 1`, `kind: "response"`, `engine` and
timing added by the command (`rounds`, `native_collect_ms`,
`native_total_ms`, `entries`), with the output files' contents as blobs.
`status` is one of:

| Status | Meaning | Front end does |
|---|---|---|
| `ok` | The tool ran; `exit_code`, `stdout`, `stderr`, `outputs`, `misses`, `outside` are set. With `collect`, missed files were already supplied and the job run again (at most four rounds). | Without `collect`: sends misses and runs again if needed. Then finishes. |
| `need` | Without `collect`: `missing` lists hashes neither the request nor the page's cache holds. Nothing ran. | Sends a new request carrying those contents. |
| `timeout` | The run passed `timeout_ms`; the worker was stopped. | Falls back. |
| `cancelled` | The job was cancelled. | Exits 130. |
| `error` | `error: {code, message}` with a page error code, or `lane-unavailable`, `lane-crashed` (the WebContent process ended, usually at its memory limit), `too-large`, `file-changed`, `output-missing`. | Falls back. |

**Exit status.** 0 when a response file was written (whatever its status); 2
for a usage error or an unreadable or invalid request; 3 to 7 when the
permission check did not allow the job (5: denied or turned off; the others as
in [Guest permission policy](GUEST_POLICY.md#the-broker)); 4 also when the
whole exchange passed `-T` (default: the job's time limit plus 60 seconds); 6
also while another job runs (one at a time; `termios jit` then falls back); 69
when the runner page cannot start; 128 plus the signal number when cancelled
by Ctrl-C or another signal, after posting `cancel` to the page.

**How it hosts the page.**

- A `WKWebView` with `WKWebsiteDataStore.nonPersistentDataStore`, one script
  message handler (`termiosLane`), no user scripts, JavaScript windows off,
  media off, and a navigation delegate that allows exactly one navigation, to
  `termios-lane://lane/runner.html`, cancels every other and every response
  but that page's (so nothing becomes a download);
  `createWebViewWithConfiguration` returns `nil`, and requests for the
  camera, the microphone and the motion sensors are denied without a prompt.
- A `WKURLSchemeHandler` for `termios-lane:` that serves only `runner.html`,
  `lane/NAME.js` and `adapters/NAME.js` from `JitLane.bundle`, read-only, and
  the current job's pack (`jobs/ID.pack`, served once), each with its MIME
  type, the page's Content-Security-Policy as a header, `nosniff` and
  `no-store` (`jit_scheme_resolve` in `GuestJitCore.c`).
- A compiled `WKContentRuleList` that blocks every load except
  `termios-lane:` and `blob:` URLs, as a second layer under the CSP. Without
  it the page does not start (exit 69), and the next job tries to compile it
  again.
- Messages from the page are accepted only from the main frame of that view
  with the `termios-lane` origin, and only after `jit_check_page_message`
  (`GuestJitPure.m`) has checked them: known types only, the running job's
  id, hashes as 64 hex digits, paths absolute and normalized, numbers finite,
  `exit_code` 0 to 255, strings and lists within limits (stdout 16 MiB, 2,000
  misses, 40 MiB per message), output contents matching their size and
  SHA-256. Unknown fields are dropped. After 100 invalid messages the job
  fails. The command also keeps its own counts, whatever the page reports:
  output contents of one job beyond 64 MiB end it with `output-too-large`,
  and more than 64 requests for contents with `bad-request`.
- The view is 1 x 1 point in a window of its own, one level below the
  terminal window, with interaction and accessibility off: in the window
  hierarchy and on screen as far as WebKit can tell, never visible and never
  touched. A view outside any window, hidden or at zero alpha counts as not
  visible to WebKit, which throttles timers and may suspend the page; the
  same placement keeps `termios web`'s headless sessions rendering. Whether
  the workers keep running at full speed this way, and while the app is in
  the background, is to be measured on a device.
- One page serves the jobs of one set of guest credentials (effective user
  and group, supplementary groups) while it is warm: the worker keeps the
  compiler compiled, and the content cache (384 MiB at most) keeps files
  between jobs. A job with other credentials gets a new page, and the
  remembered hashes are dropped. Two minutes after the last job the view is
  torn down, which releases all of it; after a time-out, a cancellation or any
  failure it is torn down at once, with any worker still running. If the
  WebContent process ends, the job fails with `lane-crashed` and the next call
  starts a new page.
- Hashes of guest files are kept for the app session, by path, size,
  modification time and inode, so a warm run hashes only changed files. A
  remembered hash is used only while the calling program may still read the
  file.

## Security

The tool's own files arrive with the job, so any guest program that may use
`termios jit-exec` runs JavaScript and WebAssembly of its choice in the lane:
`termios jit setup` pins what it installs, but the command does not check what
a request carries. The lane is therefore treated like guest code that WebKit
compiles: it gets nothing the guest does not already have.

- **Permission.** Every job asks for `jit`, off by default and in safe mode
  (see [termios jit-exec](#termios-jit-exec)).
- **Where the code runs.** The tool's code runs only in dedicated Web Workers
  of the runner page, inside WebKit's WebContent process for the lane's
  non-persistent data store, not in the Termios process. Workers have no DOM,
  no `window.open`, no navigation, no geolocation, camera, microphone,
  clipboard or `RTCPeerConnection`. The page's own code comes from the app
  bundle and never runs code from a job outside a worker.
- **No network.** The page's policy is `default-src 'none'; script-src 'self'
  blob: 'wasm-unsafe-eval'; worker-src blob:; connect-src 'self'` plus `none`
  for styles, images, fonts, media, objects, frames, forms and base URIs. Tool
  code runs in workers created from `blob:` URLs, which inherit that policy;
  `blob:` scripts are the tool's own files from the job. In the app a content
  rule list that blocks every load except `termios-lane:` and `blob:` adds a
  second layer, and the page does not start without it. The lane makes no
  connection at all, so the guest network policy's refusals (the phone's
  device services, see [Guest permission policy](GUEST_POLICY.md#the-phones-device-services))
  have nothing to apply to. A test
  tries `fetch`, `WebSocket`, an image, a script element and `sendBeacon` from
  the page, and `fetch`, synchronous `XMLHttpRequest`, `importScripts`,
  `WebSocket`, `eval` and `Function` from a worker, against a server on
  another port; all must fail and the server must see no request. It runs with
  and without the server's CSP header. `connect-src 'self'` reaches only the
  page's own origin: the app's scheme handler, which serves the read-only
  bundle and the job's pack.
- **Storage.** The data store is non-persistent and new for every page:
  cookies, IndexedDB and caches a tool creates are gone when the page is torn
  down, and no other web view of the app shares them.
- **Files.** WebKit gets no file URL. The scheme handler serves the runner's
  files from the app bundle and, once, the current job's pack from memory;
  nothing of a job is written to the app's storage, so there is no directory
  for the page or the guest to reach. Guest files are listed and read, and
  the response file written, through the guest filesystem with the calling
  program's own credentials, as any file the program names; a remembered hash
  is used only while the caller may still read the file. The tool sees an
  in-memory filesystem built from the manifest, and nothing else exists for
  it.
- **Other jobs.** One job runs at a time. A page serves the jobs of one set of
  guest credentials only; jobs with other credentials get a new page, cache
  and workers. A job's pack is served once, under a random 128-bit name. A
  time-out, a cancellation or a failure tears the page down.
- **Outputs** go through the front end's path checks before anything is
  written in the guest.
- **Contents** are verified against their SHA-256 in the page; the front end
  verifies outputs the same way.
- **Resources.** Runs are bounded by `timeout_ms`, after which the worker is
  terminated and the page torn down; sizes are bounded by the limits above,
  and the command counts output contents and requests for contents itself.
  Memory is bounded only by the WebContent process limit; when the process is
  killed the job fails and the next one starts a new page.
- **The app host** registers no message handler beyond `termiosLane`, allows
  no navigation after the runner page, and checks every message from the page
  before using it.
- **Tools on the phone** are installed by `termios jit setup` from the npm
  registry over HTTPS, refused unless their sha512 matches the lock file; the
  app downloads nothing.
- **Trust.** Projects are untrusted input to the tools, and the tools'
  output is untrusted text for the guest.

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

## First device session

These five measurements need an iPhone; everything else is covered in CI.
Run them in the Termios terminal (guest `sh`), with Termios in the
foreground unless a step says otherwise, and keep each command's output.

**Preparation** (once; downloads about 40 MB):

```sh
apk add nodejs npm python3 git
termios jit setup
termios jit setup --check
git clone --depth 1 https://github.com/xalrk/termios.git ~/termios
python3 ~/termios/tools/wasm-lane/tests/gen_midsize.py ~/midsize
cd ~/midsize && npm install --ignore-scripts --no-audit --no-fund @types/node@24.19.2 typescript@6.0.3
```

Then turn on "Run tools in the JIT lane" in Settings, Permissions, at Always
for the timing. Before that, `TERMIOS_JIT_FALLBACK=0 termios jit tsc
--noEmit -p .` prints `termios jit-exec: denied by policy (jit: turned off)`
and exits 69; at Ask every job shows the prompt.

**1. The page runs in WKWebView.** The runner page loads from the scheme
handler, its policy and `blob:` workers work, and the results equal the
guest's own compiler:

```sh
cd ~/termios/tools/wasm-lane/tests/fixtures/errors
TERMIOS_JIT_FALLBACK=0 TERMIOS_JIT_STATS=1 termios jit tsc --noEmit -p . > lane.txt; echo "lane $?"
TERMIOS_JIT=off ~/midsize/node_modules/.bin/tsc --noEmit -p . > guest.txt; echo "guest $?"
diff guest.txt lane.txt && echo same
```

Expected: both statuses 2 and `same`. Exit 69 means the page did not start:
note the message.

**2. Speed against the guest.** In `~/midsize`:

```sh
cd ~/midsize
time TERMIOS_JIT=off node_modules/.bin/tsc --noEmit -p .      # the guest's own compiler
termios jit setup --check
time env TERMIOS_JIT_RESULT=/tmp/cold.json termios jit tsc --noEmit -p .
time env TERMIOS_JIT_RESULT=/tmp/warm.json termios jit tsc --noEmit -p .
echo 'export const touched = 1;' >> src/domains/order/mapper.ts
time env TERMIOS_JIT_RESULT=/tmp/changed.json termios jit tsc --noEmit -p .
time env TERMIOS_JIT_RESULT=/tmp/esbuild.json termios jit esbuild src/main.ts --bundle --platform=node --outfile=/tmp/main.js
```

Record the four wall times and, from each JSON file, `timing.run_ms`,
`timing.tool_load_ms`, `timing.data_ms` and `timing.native_total_ms`.

**3. The request path.** From the same files: `timing.native_collect_ms`
(listing and hashing 700 entries natively, cold in `cold.json`, warm in
`warm.json`), `timing.entries` and `timing.rounds`. For a large set:

```sh
python3 ~/termios/tools/wasm-lane/tests/gen_midsize.py ~/large --domains 400
cd ~/large && ln -s ~/midsize/node_modules node_modules
time env TERMIOS_JIT_RESULT=/tmp/large.json termios jit tsc --noEmit -p .
```

**4. The memory ceiling.** Raise the size until the job fails with
`lane-crashed` (status 69 is a start failure, not this):

```sh
for n in 400 800 1600 3200; do
  python3 ~/termios/tools/wasm-lane/tests/gen_midsize.py ~/size$n --domains $n
  ln -sf ~/midsize/node_modules ~/size$n/node_modules
  cd ~/size$n && TERMIOS_JIT_FALLBACK=0 TERMIOS_JIT_RESULT=/tmp/size$n.json termios jit tsc --noEmit -p . > /dev/null
  echo "$n: $? $(grep -o '"code": *"[a-z-]*"' /tmp/size$n.json)"
done
```

Note the largest size that completes, whether a failure leaves Termios
running, and whether the next small job works.

**5. Hidden, background and cancelled.** Start the warm check, then switch
to another app for 30 seconds before returning:

```sh
cd ~/midsize && time termios jit tsc --noEmit -p .   # switch away at once
termios keepalive on
cd ~/midsize && time termios jit tsc --noEmit -p .   # again, switched away
termios keepalive off
cd ~/midsize && termios jit tsc --noEmit -p .        # press Ctrl-C after 1 s
cd ~/midsize && termios jit tsc --noEmit -p .; echo "after cancel $?"
```

Compare the times with step 2. Expected after Ctrl-C: status 130, and the
next run works (status 2).

Before this session `termios preview -e` can already time the runner page in
a visible web view, with no app change, by serving `app/JitLane.bundle` from
the guest over HTTP and evaluating a job script in the preview sheet.
