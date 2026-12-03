# JIT lane

Runs selected JavaScript and WebAssembly tools in a web page, where the
engine's JIT is available, instead of in the guest's interpreted, JIT-less
Node. [docs/JIT_LANE.md](../../docs/JIT_LANE.md) describes the design, the
measurements, the protocol, `termios jit-exec` and the first device session.

| Path | Contents |
|---|---|
| `app/JitLane.bundle/` | The runner page (app resource): message protocol, content cache, tool workers, in-memory filesystem, TLP1 container, SHA-256, and the `tsc` and `esbuild` adapters. |
| `app/GuestJit.m`, `app/GuestJitPure.m`, `app/GuestJitCore.c` | `termios jit-exec`: the web view host, message checks, native listing and hashing. |
| `app/RootfsPatch.bundle/files/usr/local/` | The guest front end (`termios-jit`, which `termios jit` runs, and `termios_jit.py`) and `termios jit setup` with its lock file. |
| `tools/wasm-lane/vendor.lock.json`, `fetch_vendor.py` | Pinned npm tarballs with their registry integrity values; the fetcher for tests and the generator of the guest lock file. |
| `tools/wasm-lane/host/` | Test host: serves the page, drives Chromium (DevTools) or Safari and Chrome (WebDriver), and offers the front end's test transport. |
| `tools/wasm-lane/tests/` | Fixtures, equivalence and protocol tests, native tests, timing scripts. |

## Running the tests

```sh
python3 tools/wasm-lane/fetch_vendor.py --group lane,fixtures,bench
python3 tools/wasm-lane/tests/run_tests.py --browser chromium
python3 tools/wasm-lane/tests/bench.py --browser chromium
cc -std=c11 -Iapp app/GuestJitCore.c tools/wasm-lane/tests/native/core_test.c -o core_test
./core_test unit && python3 tools/wasm-lane/tests/manifest_equal.py ./core_test
```

The tests use `tools/wasm-lane` as `TERMIOS_JIT_HOME`, so the fetched
`vendor/` stands in for what `termios jit setup` installs in the guest.
`--browser safari` needs `safaridriver --enable` on a Mac once. Without a
keyring, Chromium is started with `--password-store=basic`; set
`LANE_CHROMIUM` to choose the binary and `LANE_CHROMIUM_NO_SANDBOX=1` where the
sandbox cannot start.

## Trying the front end on a desktop

```sh
python3 tools/wasm-lane/host/lane_host.py serve --browser chromium &   # prints http://127.0.0.1:PORT
cd some/typescript/project
TERMIOS_JIT_HOME=/path/to/tools/wasm-lane TERMIOS_JIT_TRANSPORT=http://127.0.0.1:PORT TERMIOS_JIT_STATS=1 \
  /path/to/app/RootfsPatch.bundle/files/usr/local/bin/termios-jit tsc --noEmit -p .
```
