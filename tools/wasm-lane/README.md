# JIT lane

Runs selected JavaScript and WebAssembly tools in a web page, where the
engine's JIT is available, instead of in the guest's interpreted, JIT-less
Node. [docs/JIT_LANE.md](../../docs/JIT_LANE.md) describes the design, the
measurements, the protocol and the contract for the app.

| Path | Contents |
|---|---|
| `runner.html`, `lane/` | The runner page: message protocol, content cache, tool workers, in-memory filesystem, TLP1 container, SHA-256. |
| `adapters/tsc.js` | TypeScript's own command-line driver over the in-memory filesystem. |
| `adapters/esbuild.js` | The esbuild WebAssembly build run as the `esbuild` command. |
| `termios jit`, `termios_jit.py` | The guest-side front end. |
| `host/` | Test host: serves the page, drives Chromium (DevTools) or Safari and Chrome (WebDriver), and offers the front end's test transport. |
| `vendor.lock.json`, `fetch_vendor.py` | Pinned npm tarballs with their registry integrity values, and the fetcher that checks them. |
| `tests/` | Fixtures, equivalence and protocol tests, timing scripts. |

## Running the tests

```sh
python3 tools/wasm-lane/fetch_vendor.py --group lane,fixtures,bench
python3 tools/wasm-lane/tests/run_tests.py --browser chromium
python3 tools/wasm-lane/tests/bench.py --browser chromium
```

`--browser safari` needs `safaridriver --enable` on a Mac once. Without a
keyring, Chromium is started with `--password-store=basic`; set
`LANE_CHROMIUM` to choose the binary and `LANE_CHROMIUM_NO_SANDBOX=1` where the
sandbox cannot start.

## Trying the front end

```sh
python3 tools/wasm-lane/host/lane_host.py serve --browser chromium &   # prints http://127.0.0.1:PORT
cd some/typescript/project
TERMIOS_JIT_TRANSPORT=http://127.0.0.1:PORT TERMIOS_JIT_STATS=1 \
  /path/to/tools/wasm-lane/termios-jit tsc --noEmit -p .
```
