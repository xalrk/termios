# Build iOS apps inside the guest

`tools/ios-app-build` builds small iOS apps from Objective-C, C, and C++ sources,
and wraps static web apps. It runs inside the Termios Alpine guest or on any
AArch64 or x86-64 Linux system, with Alpine's `clang` and LLVM's `ld64.lld`, the
linker for Mach-O (the format of iOS executables). No Mac, Xcode, or Apple SDK
takes part in the build. The platform headers and linker stubs come from a small
mini-SDK written for this project.

The output is an `.ipa` file. Its executable carries only the linker's ad-hoc
signature (one made without a certificate), so installing the app on a device
needs a separate installer app that signs it.

## Requirements

Install the toolchain in the guest from Alpine's own repositories, then check
it:

```sh
apk add clang lld python3
tools/ios-app-build/ios-app-build doctor
```

`doctor` reports each tool, whether clang can compile for
`arm64-apple-ios15.0`, whether the mini-SDK stubs match its headers, and
whether the installer hand-off is available, and prints the `apk add` line for
anything missing. `coreutils` is optional: with it, the step times have
sub-second resolution, while BusyBox `date` reports whole seconds.

## Commands

```sh
ios-app-build new NAME [--template app|list|webapp|game] [--dir PARENT] [--bundle-id ID]
ios-app-build [build] [-s] [-j N] [--clean] [--json] PROJECT_DIR
ios-app-build run [-s] [--via share|livecontainer|sidestore] [--launch] PROJECT_DIR
ios-app-build webapp WEB_DIR [--name NAME] [--bundle-id ID] [--icon PNG]
              [--orientation portrait|landscape|all] [--allow-host HOST]...
              [--edge-to-edge] [--out PROJECT_DIR] [-s] [-j N] [--json]
ios-app-build doctor
```

- `new` copies a sample as a starting point: `app` (Hello), `list` (Lists),
  `game` (Game), or `webapp` (a one-page web app). The bundle identifier
  defaults to `dev.termios.local.NAME`.
- `build` (the default command) builds for a device, or with `-s` for the
  arm64 iOS simulator. `-j N` sets the number of parallel compile processes
  (default: the number of CPUs, at most 4). `--clean` discards cached objects.
  `--json` sends the log to stderr and prints one JSON object on stdout with
  `ipa`, `app`, `executable`, `bundle_id`, `variant`, the counts `compiled`,
  `cached`, and `linked`, and the step times.
- `run` builds for a device and hands the package to an installer app with
  `termios install-ipa` (see [Guest commands](GUEST_COMMANDS.md)). Outside
  Termios, where that command is missing, `run` prints what to do and exits 3.
- `webapp` wraps a directory of static files; see [Web apps](#web-apps).

The device build writes `PROJECT_DIR/build/NAME.ipa`; the simulator build
writes `NAME-simulator.ipa`. The unpacked bundle, the cached objects, and
`times.txt` are under `build/device` or `build/simulator`.

## Projects

A project is a directory with an `app.conf` file and a `src` directory:

```text
MyApp/
  app.conf
  src/main.m
  src/...          more .m, .mm, .c and .cpp files and headers, with distinct file names
  resources/...    optional; copied into the app bundle unchanged
  info.plist       optional; merged into the generated Info.plist
```

`app.conf` holds `KEY=value` lines:

| Key | Default | Meaning |
|---|---|---|
| `NAME` | required | Executable and bundle name: a letter, then letters, digits, `_`, and `-`. |
| `BUNDLE_ID` | required | Bundle identifier, for example `dev.example.myapp`. |
| `VERSION` | `1.0` | `CFBundleShortVersionString`. |
| `BUILD` | `1` | `CFBundleVersion`. |
| `MIN_IOS` | `15.0` | Minimum iOS version, 14.0 or later; see [Availability](#availability). |
| `SDK_VERSION` | `18.0` | SDK version recorded in `LC_BUILD_VERSION`. |
| `FRAMEWORKS` | `CoreFoundation Foundation UIKit` | Frameworks to link; add `QuartzCore` or `WebKit` when used. |
| `LIBS` | empty | Extra libraries, for example `c++`. |
| `CFLAGS` | empty | Extra compiler flags for every source file. |
| `ICON` | none | A PNG file, copied as the app icon (180 by 180 pixels or larger). |
| `ORIENTATION` | `all` | `portrait`, `landscape`, or `all`. |
| `TYPE`, `WEB_ROOT`, `ALLOW_HOSTS`, `EDGE_TO_EDGE` | | Written by `webapp`. |

`Info.plist` declares an empty `UILaunchScreen`, so the app starts full-screen
without a launch storyboard. The icon is copied as loose PNG files listed under
`CFBundleIcons`, which needs no asset catalog.

## How a build works

1. **Compile.** Each source is compiled for `arm64-apple-ios15.0` (or the
   simulator triple) with `-nostdlibinc`: clang keeps its own `stddef.h`,
   `stdint.h`, and `stdarg.h`, and the mini-SDK headers are the only platform
   headers in the search path. Objective-C uses ARC (automatic reference
   counting). `-Werror=unguarded-availability` refuses a declaration newer than
   `MIN_IOS` unless the code checks `@available` first.

   Sources that need compiling are divided into chunks, and each chunk goes to
   one clang process, so clang starts once per chunk rather than once per file.
   With `-j N` there are up to N chunks in parallel. C and Objective-C share
   chunks; C++ and Objective-C++ use others.
   `sdk/runtime/minisdk_availability.c` is compiled into every app.
2. **Cache.** Each object file is kept with a key: the SHA-256 of the compiler
   flags, the clang binary, and the contents of every file the source included
   (from clang's `-MD` dependency list). A source whose key is unchanged is not
   recompiled, and when nothing was recompiled and the stubs are unchanged, the
   link is skipped as well.
3. **Link** with `ld64.lld` against the `.tbd` stubs, with `-dead_strip`,
   `-headerpad_max_install_names`, chained fixups, and a linker ad-hoc signature.
4. **Package** in one Python process: write `Info.plist` and `PkgInfo`, copy
   resources, the web root, and the icon, check the executable with
   `lib/macho_check.py`, and zip `Payload/` into the `.ipa`.

When compiling or linking fails, `lib/minisdk.py hints` reads the error output
and names what to change:

- a selector no class declares: the header and `@interface` to extend;
- an API newer than `MIN_IOS`: raise `MIN_IOS` or guard the call;
- an undefined class or symbol: whether it is declared and which stub must list
  it, or that it needs a declaration, or that a compiler-emitted symbol belongs
  in `sdk/compiler-runtime.txt`.

## Web apps

```sh
ios-app-build webapp dist --name Notes --icon icon.png --allow-host api.example.com
```

`webapp` writes a project next to the web directory (`NAME-ios`, or
`--out DIR`) whose `app.conf` points at the web directory, and builds it.
Running the command again updates the project. The app is the wrapper in
`templates/webapp/src`: a full-screen `WKWebView` that loads the bundled files
from `app://localhost/`.

- **Loading.** A `WKURLSchemeHandler` serves the files from the app bundle under
  a custom scheme, so the page has a real origin: ES modules, `fetch()` of
  bundled files, `localStorage`, and `history.pushState` behave as they do on a
  web server. Pages loaded from `file://` URLs cannot import modules or fetch
  local files. A path without a file extension that matches no file is
  answered with `index.html`, so client-side routes survive a reload. MIME
  types are set from the file extension, including `wasm`.
- **No remote code by default.** Every response carries a
  `Content-Security-Policy` that allows scripts only from the bundle and
  network connections and images only from the bundle and the hosts given with
  `--allow-host` (HTTPS). Inline scripts and styles are allowed, because
  bundlers often emit them.
- **Navigation.** Navigation stays on `app://` and on allowed hosts. Other
  links, `window.open`, and `target="_blank"` open in the system browser when
  they are `http`, `https`, `mailto`, or `tel` links; other schemes are
  dropped. `alert()` and `confirm()` show native alerts.
- **Layout.** The web view fills the safe area. With `--edge-to-edge` it
  fills the screen and the page handles the insets with
  `env(safe-area-inset-*)` and `viewport-fit=cover`. The status bar follows the
  system light or dark appearance. `--orientation` and `--icon` set the
  supported orientations and the icon.
- **Bridge.** The page gets `window.Termios.haptic(style)` (`light`, `medium`,
  or `heavy`; an impact feedback) and `window.Termios.share({text, url})` (the
  system share sheet). The launch argument `-webapp-test` adds a test-only
  `window.webkit.messageHandlers.test` that appends lines to
  `Documents/launch.txt`; CI uses this handler, and it is absent in normal
  launches.

The approach follows the scheme-handler design that hybrid-app frameworks use
on iOS. A web app that needs a server, push notifications, or service workers
does not fit this wrapper.

## Samples

| Sample | Sources | Shows |
|---|---|---|
| `samples/Hello` | 1 | A window, a view controller, and a label. |
| `samples/Lists` | 6 | A navigation controller, a table view, a bar button, a button action, an image drawn with `UIGraphicsImageRenderer` and a block, `NSUserDefaults` persistence, an array literal, and a C file. |
| `samples/Shapes` | 2 | C++ classes with virtual functions, a template, a lambda, `new` and `delete`, an exception, and a static constructor, called from a UIKit front end. |
| `samples/Controls` | 5 | A tab bar controller; a form in a scroll view laid out with `UIStackView` and Auto Layout anchors: text field, text view, switch, slider, segmented control, stepper, picker, date picker, alert, and action sheet; keyboard and lifecycle notifications; a timer, an animation, selection haptics, Dynamic Type, dark mode, SF Symbols, and an `@available` check; a feed tab that loads JSON with `NSURLSession`, parses it with `NSJSONSerialization`, shows it in a collection view, and keeps a copy in `Documents`. |
| `samples/Game` | 2 | A `CADisplayLink` loop drawing in `drawRect:` with `UIBezierPath`, with pan and tap gesture recognizers. |
| `samples/TodoWeb` | web | A to-do list in plain ES modules with `localStorage`, `fetch()` of a bundled JSON file, and two client-side routes, wrapped with `webapp`. |

Each sample writes `Documents/launch.txt` in its data container. The CI
workflow reads that file back from the simulator.

## The mini-SDK

Everything under `tools/ios-app-build/sdk` was written for this project. It
contains no file or text from Apple's SDK.

| Path | Contents |
|---|---|
| `include/minisdk/types.h` | Scalar and geometry types, and the annotation macros. |
| `include/Foundation/Foundation.h` | `NSObject`, Foundation and Core Foundation classes, and `dispatch_async`. |
| `include/UIKit/UIKit.h` | UIKit classes, protocols, constants, and `UIApplicationMain`. |
| `include/QuartzCore/QuartzCore.h` | `CALayer`, `CADisplayLink`, and `CACurrentMediaTime`. |
| `include/WebKit/WebKit.h` | `WKWebView` and what the web-app wrapper needs. |
| `include/stdio.h`, `stdlib.h`, `string.h` | A few C library functions. |
| `compiler-runtime.txt` | Symbols the compiler and linker reference without a declaration. |
| `runtime/minisdk_availability.c` | The run-time check behind `@available`. |
| `usr/lib/*.tbd`, `System/Library/Frameworks/*/*.tbd` | Linker stubs, generated from the above. |

The mini-SDK declares 94 classes, 11 protocols, 23 functions, and 13 constants
with about 360 methods, and lists 52 compiler-emitted symbols, in about 1,150
lines of headers.

### Annotations and stubs

Each class, function, and constant carries the library that exports it on iOS
and the iOS version that introduced it:

```objc
MINISDK_CLASS(UIKit, 9.0)
@interface UIStackView : UIView
- (void)addArrangedSubview:(UIView *)view;
@end

MINISDK_FUNC(QuartzCore, 2.0) CFTimeInterval CACurrentMediaTime(void);
MINISDK_DATA(UIKit, 4.0) extern NSString *const UIApplicationDidEnterBackgroundNotification;
+ (UIImage *)systemImageNamed:(NSString *)name variableValue:(double)value
            withConfiguration:(UIImageConfiguration *)configuration MINISDK_IOS(16.0);
```

The `.tbd` stubs are text-based dylib stubs (TAPI version 4). Each names the
install path of the real library on iOS and lists symbols. The linker records
the install path and binds each import to that library, and dyld, iOS's dynamic
linker, resolves the symbols on the device.

`lib/minisdk.py write` generates every stub from the annotations and
`compiler-runtime.txt`, so each stub entry is either declared in a header or
listed with its reason, and each declared class, function, and constant has a
stub entry. `lib/minisdk.py check` fails when a stub differs from what the
headers give, when a stub has no declarations, when an `@interface` lacks
`MINISDK_CLASS`, or when a name is declared twice. CI runs this check, and
`doctor` reports its result.

### How declarations are derived and reviewed

- **Source.** A declaration is written from Apple's public API reference: the
  class name and superclass, the selector, the parameter and return types, and
  the documented values of constants. Header text is not copied; parameter
  names are chosen freely and only the parts a sample uses are declared.
- **ABI.** Types must match the arm64 iOS ABI exactly: `NSInteger` is `long`,
  `CGFloat` is `double`, `BOOL` is `bool`, enumerations use their documented
  numeric values, and structures (`CGRect`, `UIEdgeInsets`) keep their field
  order. A wrong type compiles and links but passes the wrong value at run time.
- **Library.** The library in `MINISDK_CLASS` is the one Xcode's linker binds
  the class to, which is not always the framework the class is documented
  under: on current iOS, `NSArray`, `NSDictionary`, `NSUserDefaults`, `NSTimer`,
  and `NSRunLoop` bind to Core Foundation, and `NSLayoutConstraint` and
  `NSNotificationCenter` to Foundation. A wrong library links but stops the
  app at launch with "Symbol not found" when the named library does not
  re-export the class. The CI comparison with Xcode's linker (below) checks
  every class and symbol the samples import, and a mismatch fails the job. That
  comparison found five misplaced classes when Controls, Game, and the web-app
  wrapper were added. Classes that no sample imports are unverified.
- **Selectors.** A method declaration must spell the selector exactly. A
  selector that does not exist compiles and links, then stops the app with
  "unrecognized selector" when called; the simulator job caught one
  (`systemImageNamed:variableValue:` exists only with `withConfiguration:`).
- **Availability.** The version is the first iOS release with the API, from the
  same reference. Methods newer than their class carry `MINISDK_IOS`.
- **Review.** A change to the mini-SDK is reviewed against the reference entry
  for each declaration, `lib/minisdk.py check` must pass, and a sample that
  uses the new API must run in the simulator job.

### Availability

With the annotations, clang refuses a call to an API newer than `MIN_IOS`:

```text
error: 'systemImageNamed:variableValue:withConfiguration:' is only available on iOS 16.0 or newer [-Werror,-Wunguarded-availability]
```

`if (@available(iOS 16.0, *)) { ... }` makes the call allowed. Clang turns the
check into a call to `__isPlatformVersionAtLeast`, which Xcode's toolchain
provides in compiler-rt; Alpine has no compiler-rt for Apple targets, so
`sdk/runtime/minisdk_availability.c` provides it through dyld's
`_availability_version_check` (iOS 13 and later). The annotations cover what
the mini-SDK declares; a wrong version in an annotation defeats the check.

### Add an API

1. Declare it in the header of its framework, as described above, with
   `MINISDK_CLASS`, `MINISDK_FUNC`, `MINISDK_DATA`, or `MINISDK_IOS`. A new
   framework gets a new header directory and is added to `FRAMEWORKS`.
2. Run `python3 -I tools/ios-app-build/lib/minisdk.py write` to regenerate the
   stubs, and `check`.
3. Build. If the linker reports a symbol that the compiler emitted (an ARC or
   block helper, for example), add it to `compiler-runtime.txt` with its
   library and the reason, and write the stubs again.

Methods need no stub entry: they are sent through `objc_msgSend` and resolved at
run time.

### Growth

The first three samples needed 61 stub entries. Adding Controls, Game, and the
web-app wrapper took the mini-SDK to 130 declarations and 52 compiler-emitted
symbols. These compiler-emitted symbols appeared along the way:

| Feature | Symbols |
|---|---|
| Stack protector (on by default) | `___stack_chk_fail`, `___stack_chk_guard` |
| Blocks that capture variables | `__NSConcreteStackBlock` |
| `fputs("\n")` rewritten by clang | `_fputc` |
| ARC result that is not used | `_objc_unsafeClaimAutoreleasedReturnValue` |
| Empty literals `@[]` and `@{}` | `___NSArray0__`, `___NSDictionary0__` (Core Foundation) |
| Objective-C code with cleanups (ARC, `__weak`) | `___objc_personality_v0` |
| C++ exceptions, type information, and static destructors | `___cxa_*`, `___gxx_personality_v0`, two `__cxxabiv1` vtables, `__Unwind_Resume` |

Apart from these, growth follows the API surface an app touches: each class
referenced by name adds one declaration and one stub entry, and each method
one header line.

## Installers that run apps in their own process

Some on-device installers run an app inside their own process instead of
installing it. LiveContainer's README ("How does it work?") describes the
steps: it patches `__PAGEZERO` to 0x4000 bytes at 0xFFFFC000, changes the
executable type from `MH_EXECUTE` to `MH_DYLIB`, injects a load command for
its `TweakLoader.dylib`, loads the executable with `dlopen`, and jumps to its
entry point. The README also lists what does not carry over: the app's
entitlements, separate permissions, sandboxed containers, app extensions, and
remote push notifications.

The build keeps what those steps rely on, and `lib/macho_check.py` checks it:
a position-independent executable with `LC_MAIN`, the standard layout
(`__PAGEZERO` from 0 to 4 GiB, `__TEXT` at 0x100000000), no encryption, and at
least 1,024 bytes free after the load commands; `-headerpad_max_install_names`
leaves about 13 KiB. The samples use no entitlements or extensions. Signing
for the device stays with the installer.

## Measurements

The `iOS app build` workflow (`.github/workflows/ios-app-build.yml`) runs on
GitHub's `ubuntu-24.04-arm` runners (4 Neoverse-N2 cores) and a `macos-26`
runner. Its guest job builds the Termios command-line runtime, creates the
Alpine 3.24.2 guest pinned in `app/GuestARM64.xcconfig`, installs `clang`,
`lld`, `llvm`, `python3`, and `coreutils` with `apk` inside the guest, and runs
`ios-app-build` there. The same runner also builds natively in the official
`alpine:3.24.2` container. Both used Alpine clang 22.1.3 and LLD 22.1.3.

### Interpreter slowdown for compile workloads

These were the project's first measurements of compiler workloads under the
interpreter, taken with the first version of the build script (one clang
process per file, three Python processes per build). Times are in seconds, for
the device variant:

| Step | Native | Guest | Guest / native |
|---|---:|---:|---:|
| `apk add` of the toolchain (474 MiB, 66 packages in all) | 3.1 to 4.7 | 65.6 to 65.8 | 14 to 21 |
| clang, one Objective-C file | 0.05 to 0.06 | 1.16 to 1.17 | 19 to 23 |
| clang, six Objective-C files, one process each | 0.28 to 0.40 | 6.75 to 6.83 | 17 to 24 |
| clang, one Objective-C and one C++ file | 0.13 to 0.15 | 3.59 to 3.69 | 24 to 28 |
| `ld64.lld`, any sample | 0.02 | 0.29 to 0.31 | about 15 |
| Python 3.14, three short runs | 0.14 | 4.0 to 4.3 | about 30 |
| clang `-fsyntax-only`, empty file | 0.03 | 0.42 | 14 |
| clang `-fsyntax-only`, all mini-SDK headers | 0.04 | 0.76 | 19 |

Guest times varied by less than 5 percent between runs; native times under a
second varied by up to 40 percent. Process start-up dominates under the
interpreter: clang takes about 0.4 seconds to start and Python about 1.3
seconds, while parsing the mini-SDK headers adds about 0.35 seconds per file.

### Build times

These are the build times in seconds with the current script (batched and cached
compiles, `-j 4`, one Python process), from one run; a second run differed by
less than 0.6 seconds:

| Sample | Files | Clean, native | Clean, guest | One file changed, guest | Guest peak RSS, clean, MiB |
|---|---:|---:|---:|---:|---:|
| Hello | 1 | 0.22 | 4.1 | 4.2 | 272 |
| Lists | 6 | 0.32 | 7.2 | 4.2 | 855 |
| Shapes | 2 | 0.31 | 6.6 | 4.1 | 271 |
| Controls | 5 | 0.37 | 8.8 | 5.4 | 682 |
| Game | 2 | 0.24 | 5.0 | 5.1 | 382 |
| TodoWeb | web | 0.33 | 7.9 | 2.8 (a web file) | 645 |

The file count excludes the availability runtime, which every build compiles
once. Before these changes to the script, a clean Hello build took 6.4 seconds
and Lists 12.2 seconds in the guest. A rebuild after a one-file change compiles
one file (about 1.6 seconds), links (0.35 seconds), and packages (1.9 seconds);
after a change to web files, only the packaging runs. Simulator builds took the same time or up to
3.5 seconds longer in the same run.

Parallel compiles trade memory for time: a clean Controls build took 17.4
seconds at 255 MiB with `-j 1` and 8.8 seconds at 682 MiB with `-j 4`, because
every clang process holds its own copy of the compiler. On a device with
little free memory, use `-j 1` or `-j 2`. A precompiled header would save at
most the 0.35 seconds of header parsing per file, less than the cost of
building and validating it after an SDK change, so the script does not use one.

Every object file, executable, and bundle file built in the guest was
byte-identical to the native build. Clang and lld ran under the interpreter
without a crash, hang, or unimplemented system call.

### In the simulator

The macOS job installs the simulator builds made in the guest on an iPhone
simulator running iOS 26.5, launches them, and reads back the launch file each
app writes. In the last run every check passed:

- Hello, Lists, and Shapes as before, and Hello also with only the linker's
  ad-hoc signature, before `codesign` signed the bundle.
- Controls: the text field, switch, slider, segmented control, stepper, picker,
  and date picker each reported their value through their target-action path.
  The timer fired, the animation completed, the `@available(iOS 16.0, *)`
  branch ran, Dynamic Type returned a font, the background notification
  arrived when another app was opened, and the alert appeared in dark mode.
  In the feed tab, the app loaded three items from a local HTTP server with
  `NSURLSession`, saved them to `Documents`, and loaded them from there when the
  server was stopped.
- Game: the display link ran 164 frames in 3 seconds.
- TodoWeb: the page loaded its ES modules, fetched the bundled JSON, was
  reloaded on `/about` and served `index.html` there, had its remote module
  import blocked, reached the haptic bridge, and kept its to-do items and
  launch count in `localStorage` across a relaunch.

### Comparison with Xcode's linker

The macOS job also links each sample's device object files with Xcode 26.6's
`ld` against the iOS 26.5 SDK on the runner and compares the two executables.
In the last run no imported symbol bound to a different library for any
sample. These differences remain:

- `ld64.lld` writes no `LC_SOURCE_VERSION`, adds `LC_CODE_SIGNATURE` (the
  requested linker signature), and places `LC_ENCRYPTION_INFO_64` earlier; both
  linkers write an unencrypted one.
- The SDK version in `LC_BUILD_VERSION` is the configured 18.0 instead of 26.5.
- C++ `operator new` and `delete` are bound by weak lookup in both, because the
  stub marks them as weak symbols.
- Without `-fixup_chains`, `ld64.lld` uses the older dyld opcodes for simulator
  builds with a minimum of iOS 15; the script passes the flag so both variants
  use chained fixups, as Xcode does.

## Limits

- Programmatic UI only. Storyboards, XIB files, and asset catalogs need Apple's
  compilers (`ibtool`, `actool`); loose files in `resources/` and a PNG icon
  are copied as they are.
- Objective-C, C, and C++ only. Swift needs the Swift compiler and the Swift
  interfaces of the SDK.
- C++ code can use the language and its runtime support but not the C++
  standard library headers. Alpine's libc++ headers are built for musl and
  include C library headers that do not describe iOS.
- Every API must be declared in the mini-SDK first, with a correct signature,
  library, and version. The headers carry no nullability or generic
  annotations.
- Local notifications are not covered: the permission prompt cannot be
  answered in the unattended simulator job.
- Source files in a project need distinct file names, and paths with spaces
  are not supported.
- arm64 only: iOS devices and the arm64 simulator on Apple Silicon Macs.
- The executable carries only the linker's ad-hoc signature, with no
  entitlements or provisioning profile. iOS does not run it as installed.
  Signing and installation are done on the device by a separate installer app,
  which re-signs the bundle with its own certificate.

## Apple's SDK

Apple's iOS SDK is not included in this repository and is not needed to build
the samples. The mini-SDK holds only declarations and stubs written for this
project. Use of Apple's SDK, Xcode, and their files is governed by Apple's
licence terms. The CI comparison links the same object files against the SDK
installed on a GitHub macOS runner and keeps only the resulting list of load
commands and imported symbol names.
