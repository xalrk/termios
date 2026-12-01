# Build iOS apps inside the guest

`tools/ios-app-build` builds small iOS apps from Objective-C, C and C++ sources
with Alpine's `clang` and LLVM's Mach-O linker (`ld64.lld`). It runs inside the
TermiOS Alpine guest or on any AArch64 or x86-64 Linux system. No Mac, Xcode or
Apple SDK takes part in the build. The platform headers and linker stubs come
from a small mini-SDK written for this project.

The output is an `.ipa` file. Its executable carries only the linker's ad-hoc
signature, so installing it on a device needs a separate installer app that
signs it.

## Requirements

Install the toolchain in the guest from Alpine's own repositories:

```sh
apk add clang lld python3
```

`coreutils` is optional. With it, the step times printed by the build have
sub-second resolution; BusyBox `date` reports whole seconds.

## Build an app

A project is a directory with an `app.conf` file and a `src` directory:

```text
MyApp/
  app.conf
  src/main.m
  src/...          more .m, .mm, .c and .cpp files and headers
  resources/...    optional; copied into the app bundle unchanged
```

`app.conf` holds `KEY=value` lines:

| Key | Default | Meaning |
|---|---|---|
| `NAME` | required | Executable and bundle name: letters, digits, `_` and `-`. |
| `BUNDLE_ID` | required | Bundle identifier, for example `dev.example.myapp`. |
| `VERSION` | `1.0` | `CFBundleShortVersionString`. |
| `BUILD` | `1` | `CFBundleVersion`. |
| `MIN_IOS` | `15.0` | Minimum iOS version, written to `LC_BUILD_VERSION` and `Info.plist`; 14.0 or later. |
| `SDK_VERSION` | `18.0` | SDK version recorded in `LC_BUILD_VERSION`. |
| `FRAMEWORKS` | `CoreFoundation Foundation UIKit` | Frameworks to link. |
| `LIBS` | empty | Extra libraries, for example `c++`. |
| `CFLAGS` | empty | Extra compiler flags for every source file. |

Build for a device, or with `-s` for the arm64 iOS simulator:

```sh
tools/ios-app-build/ios-app-build path/to/MyApp
tools/ios-app-build/ios-app-build -s path/to/MyApp
```

The device build writes `path/to/MyApp/build/MyApp.ipa`; the simulator build
writes `MyApp-simulator.ipa`. The unpacked bundle, the object files and
`times.txt` are under `build/device` or `build/simulator`.

The script runs these steps:

1. Compile each source file for `arm64-apple-ios15.0` (or the simulator
   triple) with `-nostdlibinc`. Clang keeps its own `stddef.h`, `stdint.h`
   and `stdarg.h`; the mini-SDK headers are the only platform headers in the
   search path. Objective-C files use ARC.
2. Link with `ld64.lld` against the `.tbd` stubs in the mini-SDK, with
   `-dead_strip`, `-headerpad_max_install_names` and a linker ad-hoc signature.
3. Write `Info.plist` and `PkgInfo`, copy `resources/`, check the executable
   with `lib/macho_check.py` and zip `Payload/` into the `.ipa`.

`Info.plist` declares an empty `UILaunchScreen`, so the app starts full-screen
without a launch storyboard.

## Samples

| Sample | Sources | Shows |
|---|---|---|
| `samples/Hello` | 1 | A window, a view controller and a label. |
| `samples/Lists` | 6 | A navigation controller, a table view, a bar button, a button action, an image drawn with `UIGraphicsImageRenderer` and a block, `NSUserDefaults` persistence, an array literal and a C file. |
| `samples/Shapes` | 2 | C++ classes with virtual functions, a template, a lambda, `new` and `delete`, an exception and a static constructor, called from a UIKit front end. |

Each sample writes `Documents/launch.txt` in its data container at launch. The
CI workflow reads that file back from the simulator.

## The mini-SDK

Everything under `tools/ios-app-build/sdk` was written for this project from
public API names and documented constant values. It contains no file or text
from Apple's SDK and declares only what the samples use.

| File | Contents |
|---|---|
| `include/minisdk/types.h` | `BOOL`, `NSInteger`, `CGFloat`, `CGPoint`, `CGSize`, `CGRect` and their make functions. |
| `include/Foundation/Foundation.h` | `NSObject` and a few Foundation classes and functions. |
| `include/UIKit/UIKit.h` | The UIKit classes, methods and constants used by the samples. |
| `include/stdio.h`, `stdlib.h`, `string.h` | A few C library functions. |
| `usr/lib/libSystem.tbd` | C library, stack protector, block and unwinder symbols. |
| `usr/lib/libobjc.tbd` | Objective-C runtime entry points and `NSObject`. |
| `usr/lib/libc++.tbd` | `operator new` and `delete`, and the C++ ABI entry points for exceptions and type information. |
| `System/Library/Frameworks/*.framework/*.tbd` | CoreFoundation, Foundation and UIKit classes and functions. |

The `.tbd` files are text-based dylib stubs (TAPI version 4). Each names the
install path of the real library on iOS and lists the symbols the samples
import from it. The linker records the install path and binds each import to
that library; dyld resolves the symbols on the device.

### Add an API

1. Declare it in the matching header. For a method, add it to the class
   interface with the documented parameter and return types. For a constant,
   use the documented numeric value. For a new class, declare its superclass
   as documented, because a subclass in the app inherits from it at run time.
2. Build. When the linker reports an undefined symbol, add it to the stub of
   the library that exports it on iOS. C functions take a leading underscore
   (`_fopen`); a class referenced by name (`[UILabel alloc]`, a subclass, a
   class method) goes under `objc-classes` without the `_OBJC_CLASS_$_` prefix.
3. For a new framework, add `System/Library/Frameworks/Name.framework/Name.tbd`
   with its install name and list it in `FRAMEWORKS`.

A symbol listed in a stub links even when the minimum iOS version lacks it;
the app then fails at launch on that version. Check availability against
`MIN_IOS` before adding a symbol. Methods need no stub entry: they are sent
through `objc_msgSend` and resolved at run time, so a misspelt selector
compiles and fails only when called.

### Growth

The linker reported these symbols missing for the first build; each was added
to the stub of the library that exports it on iOS:

| Sample | Added symbols |
|---|---|
| Hello | `___stack_chk_fail`, `___stack_chk_guard` (stack protector, on by default) |
| Lists | `__NSConcreteStackBlock` (a block that captures variables), `_fputc` (clang rewrote `fputs("\n")`) |
| Shapes | `___cxa_atexit`, `__Unwind_Resume` in libSystem; `___cxa_allocate_exception`, `___cxa_throw`, `___cxa_begin_catch`, `___cxa_end_catch`, `___gxx_personality_v0`, the two type-information vtables and sized `operator delete` in libc++ |

The Objective-C runtime entry points came from the first stub without
additions. Alpine's clang 22 emits `objc_alloc`, `objc_alloc_init`,
`objc_msgSend`, `objc_msgSendSuper2`, `objc_retain`, `objc_release`,
`objc_retainAutoreleasedReturnValue`, `objc_autoreleaseReturnValue`,
`objc_storeStrong` and the autorelease pool calls for an iOS 15 target, and
`ld64.lld` generates the `objc_msgSend` selector stubs. Entries that no sample
imported were then removed, so each stub entry is used by a sample.

The executables import 28 symbols (Hello), 48 (Lists) and 44 (Shapes, 11 of
them from libc++). The mini-SDK holds 28 class interfaces with 78 methods and
61 stub entries, about 450 lines in all. Growth follows the API surface an
app touches: each new class referenced by name adds one stub entry, each
method one header line, and C++ exceptions and type information add a fixed
set of about a dozen runtime symbols.

## Measurements

The `iOS app build` workflow (`.github/workflows/ios-app-build.yml`) runs the
samples on GitHub's `ubuntu-24.04-arm` runners and a `macos-26` runner. Its
guest job builds the TermiOS command-line runtime, creates the Alpine 3.24.2
guest pinned in `app/GuestARM64.xcconfig`, installs `clang`, `lld`, `llvm`,
`python3` and `coreutils` with `apk` inside the guest, and runs
`ios-app-build` there for each sample and variant. The same runner also
builds the samples natively in the official `alpine:3.24.2` container. Both
used Alpine clang 22.1.3 and LLD 22.1.3.

Times in seconds for the device variant on a 4-core Neoverse-N2 runner. The
simulator variant took about the same time. Guest times varied by less than
5 percent between runs; native times under a second varied by up to 40 percent,
so the ratios range from about 15 to 28:

| Step | Native | Guest | Guest / native |
|---|---:|---:|---:|
| `apk add` of the toolchain (474 MiB, 66 packages in all) | 4.7 | 65.6 | 14 |
| Hello: compile 1 file | 0.06 | 1.16 | 19 |
| Lists: compile 6 files | 0.40 | 6.75 | 17 |
| Shapes: compile 1 Objective-C and 1 C++ file | 0.15 | 3.59 | 24 |
| Link, any sample | 0.02 | 0.29 to 0.31 | about 15 |
| Package: three Python helper runs | 0.14 | 4.0 to 4.3 | about 30 |
| Whole `ios-app-build` run, Hello | 0.28 | 6.4 | 23 |
| Whole `ios-app-build` run, Lists | 0.51 | 12.2 | 24 |

The peak resident set size of the host `ish` process was 161 MiB for Hello,
165 MiB for Lists and 173 MiB for Shapes, and 111 MiB during `apk add`. Every
guest process runs inside that one host process.

Every object file, executable, `Info.plist` and `PkgInfo` built in the guest
was byte-identical to the native build (36 files). Clang and lld ran under the
interpreter without a crash, hang or unimplemented system call.

On the macOS runner, all six simulator builds from the guest and from the
native container installed and launched on an iPhone simulator running
iOS 26. Each process was still running after 12 seconds, each screenshot showed
the expected screen, and each launch file held the expected text: the label
text, two launches recorded through `NSUserDefaults`, the detail screen with
the drawn 160 by 160 point badge and two button actions, and the C++ report
including the caught exception. The Hello app also ran with only the linker's
ad-hoc signature, before `codesign` signed the bundle.

### Comparison with Xcode's linker

The macOS job links the same object files with Xcode 26.6's `ld` against the
iOS 26.5 SDK on the runner and compares the two executables:

- Every imported symbol binds to the same library in both, after two stub
  corrections: `NSUserDefaults` moved from Foundation to CoreFoundation, and
  C++ `operator new` and `delete` became weak symbols, which both linkers bind
  by weak lookup.
- `ld64.lld` writes no `LC_SOURCE_VERSION`. For device builds it adds
  `LC_CODE_SIGNATURE` (the requested linker signature) and places
  `LC_ENCRYPTION_INFO_64` earlier; both linkers write an unencrypted one.
- The SDK version in `LC_BUILD_VERSION` is the configured 18.0 instead of 26.5.
- Without `-fixup_chains`, `ld64.lld` used the older dyld opcodes for simulator
  builds with a minimum of iOS 15; the script passes the flag so both variants
  use chained fixups, as Xcode does.

## Limits

- Programmatic UI only. Storyboards, XIB files and asset catalogs need Apple's
  compilers (`ibtool`, `actool`); loose files in `resources/` are copied as
  they are.
- Objective-C, C and C++ only. Swift needs the Swift compiler and the Swift
  interfaces of the SDK.
- C++ code can use the language and its runtime support but not the C++
  standard library headers. Alpine's libc++ headers are built for musl and
  include C library headers that do not describe iOS.
- Every API must be declared in the mini-SDK first. The headers carry no
  availability, nullability or generic annotations, so the compiler does not
  warn about an API newer than `MIN_IOS`.
- arm64 only: iOS devices and the arm64 simulator on Apple Silicon Macs.
- The executable carries only the linker's ad-hoc signature, with no
  entitlements or provisioning profile. iOS does not run it as installed.
  Signing and installation are done on the device by a separate installer app,
  which re-signs the bundle with its own certificate.

## Apple's SDK

Apple's iOS SDK is not included in this repository and is not needed to build
the samples. The mini-SDK holds only declarations and stubs written for this
project. Use of Apple's SDK, Xcode and their files is governed by Apple's
licence terms. The CI comparison links the same object files against the SDK
installed on a GitHub macOS runner and keeps only the resulting list of load
commands and imported symbol names.
