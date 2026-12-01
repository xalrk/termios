# Vendored license notes

The xterm.js runtime files in this directory are vendored from the `@xterm/*` npm packages and are distributed under the MIT License.

Copyright (c) 2014-2024 The xterm.js authors. All rights reserved.

Upstream project: https://github.com/xtermjs/xterm.js

The vendored files retain their upstream licence comments where present. The surrounding `ios-linuxkit` source remains under the repository licences; this notice applies to the xterm.js files in this directory.

## Code from other projects inside the bundles

- `xterm.mjs` and several addons contain code from Visual Studio Code, Copyright (c) Microsoft Corporation, MIT License, and from term.js (Copyright (c) 2012-2013 Christopher Jeffrey, MIT License), which derives from Fabrice Bellard's jslinux vt100 (Copyright (c) 2011 Fabrice Bellard).
- `addon-ligatures.mjs` bundles the npm packages `font-ligatures` and `font-finder` (MIT License) and the font parser opentype.js (Copyright (c) 2020 Frederik De Bleser, MIT License), which the published addon depends on.

The MIT License text applies to each: permission is granted to use, copy, modify, merge, publish, distribute, sublicense and sell copies, provided the copyright notice and permission notice are included; the software is provided "as is", without warranty of any kind.
