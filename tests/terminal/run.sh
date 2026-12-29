#!/bin/sh
# Terminal tests that need no device: key sequences (C), bridge helpers
# (node), the bridge and the termios diff page in headless Chromium (skipped
# without a browser).
set -eu
cd "$(dirname "$0")/../.."

out="$(mktemp)"
trap 'rm -f "$out"' EXIT
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/keys_test.c
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/geometry_test.c -lm
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/keyspec_test.c
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/paste_test.c
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/session_start_test.c
"$out"
${CC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/output_test.c
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/layout_test.c -lm
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/arrow_pad_test.c -lm
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/colors_test.c -lm
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/args_test.c
"$out"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Iapp -o "$out" tests/terminal/web_access_test.c
"$out"

node tools/xterm-classic/build.js --check
sh tests/terminal/clipboard_test.sh
sh tests/terminal/profile_test.sh
node --test tests/terminal/bridge.test.js tests/terminal/diff_view.test.js
node tests/terminal/diff_view_browser.js "$@"

if node -e 'process.exit(typeof WebSocket === "function" ? 0 : 1)'; then
    node tests/terminal/browser-test.js "$@"
    node tests/terminal/word-wrap-test.js "$@"
else
    node --experimental-websocket tests/terminal/browser-test.js "$@"
    node --experimental-websocket tests/terminal/word-wrap-test.js "$@"
fi
