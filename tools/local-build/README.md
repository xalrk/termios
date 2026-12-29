# Building the IPA without Xcode

`build.py` builds `Termios.ipa` and `Termios-widgets.ipa` for iOS devices
(arm64) on a Linux or macOS machine without Xcode. Both are unsigned. The
source lists, resources, and build settings come from `iSH.xcodeproj`; the
runtime is built by meson with the cross file `ios-arm64.ini`.

## What it needs

- A Swift toolchain from swift.org (6.4 or later), for `clang`, `swiftc`,
  `llvm-ar`, and the LLVM libraries.
- A Swift SDK bundle for Darwin made from Xcode, such as the one
  `xtool sdk install` creates (`darwin.artifactbundle`). It holds the
  iPhoneOS SDK, the Swift runtime libraries, and an `ld64.lld` that reads the
  SDK's `.tbd` files.
- meson (the release that `tools/ci/install-meson.sh` pins), ninja, Python 3.10 or
  later, git, curl, and `file`.
- `gh`, signed in, to download the Apple tool outputs (below).

## Apple tool outputs

Interface Builder, the asset catalog compiler, the App Intents metadata
processor, and MiG run only on macOS, and `Rg.framework` needs a Rust
toolchain. The `IPA build` workflow collects what these produce into the
`apple-outputs` artifact (`apple_outputs.py collect`), with the SHA-256 of
every file in the tree that the outputs are made from: the storyboards, the
asset catalog, the Swift sources, and `tools/native/rg`.

`build.py` downloads the artifact of the newest successful run on `master`, or
of the run given with `--run`, and uses it only when those hashes match the
tree. After a change to any of these files, run the workflow on the branch and
pass its run id. Checked outputs are kept under the cache directory, keyed by
the hashes, so later builds of the same inputs need no download.

## Running it

```sh
export TERMIOS_SWIFT_TOOLCHAIN=/path/to/swift-toolchain
export TERMIOS_DARWIN_SDK=/path/to/darwin.artifactbundle
export MESON=/path/to/meson        # when meson is not on PATH
tools/local-build/build-ipa.sh [BUILD_DIR] [--run RUN_ID] [--bundle-id ID]
```

The IPAs, `app.entitlements`, and `widgets.entitlements` are written to
`BUILD_DIR` (default: `build` in the cache directory). Rebuilds are
incremental. When the `deps/libarchive` and `deps/libapps` submodules are not
initialised, the script checks out their recorded commits in the cache
directory (`$XDG_CACHE_HOME/termios-local-build`, or `TERMIOS_CACHE`).

## Differences from the Xcode build

- The IPAs carry no signature; sign them with the entitlements files written
  next to them.
- The executables are linked against the SDK in the bundle, whose version
  can differ from the one the workflow uses (`DTSDKName` in `Info.plist`).
- `Info.plist` has no `DTXcode`, `DTXcodeBuild`, `DTCompiler`, or
  `BuildMachineOSBuild` keys.
