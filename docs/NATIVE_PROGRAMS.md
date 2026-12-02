# Native programs

The `iSH-ARM64` and `iSH-ARM64-ffmpeg` apps can run a native iOS Mach-O
program that ships inside the app bundle as a framework. When the guest
executes one of the program's command names, the app loads the framework into
its own process and calls the program's `main`. The AOT bootstrap app and
Linux builds do not include this feature.

The loader is in `app/NativeProgram.m`; `app/NativeRebind.c` rebinds the
program's imports. Both build on the legacy in-process contract described in
[NATIVE_OFFLOAD.md](NATIVE_OFFLOAD.md).

## Bundle convention

Place the program in the app's `Frameworks` directory as `NAME.framework`,
signed like any other embedded framework. Its `Info.plist` declares:

| Key | Type | Meaning |
|---|---|---|
| `CFBundleExecutable` | string | The program's Mach-O file inside the framework. |
| `LKNativeCommands` | array of strings | Guest command names that run the program. |
| `LKNativeEnvironment` | dictionary of strings | Optional variables set with `setenv` in the app's environment at startup. When two frameworks set the same variable, the later one in name order wins. |
| `LKNativeVerbose` | Boolean | Optional. When true, each run first prints, on the command's stderr, how many pointer slots were rewritten and how many imports exist for each rebound symbol. |
| `LKNativeRepeatable` | Boolean | Optional. When true, the program may run again in the same app session. |
| `LKNativeFreshData` | Boolean | Optional, with `LKNativeRepeatable`. When true, each run after the first starts with the program image's writable data as it was after loading. See [Fresh data](#fresh-data). |
| `LKNativePathArguments` | dictionary | Optional. Which arguments are paths: `Options`, an array of option names whose value is a path (the next argument, or for a name starting with `--` also the text after `=`), and `Positions`, an array of argument indexes from 1, where a negative index counts from the end (`-1` is the last argument). See [Arguments](#arguments). |

Command names may contain letters, digits, `.`, `_`, `+` and `-`, up to 64
characters, and must not start with `.`. A name already claimed by another
framework is ignored. The registry holds 32 offload entries in total.

The executable must be an arm64 dylib for iOS. It either exports `main` or has
an `LC_MAIN` load command; the loader prefers `LC_MAIN`. The entry point is
called as `int main(int argc, char **argv, char **envp, char **apple)`.

Frameworks without `LKNativeCommands` are ignored. When no framework declares
commands, startup and exec behave as before.

## Startup

At boot, after the root filesystem is mounted and before the first guest thread
starts, the app scans `Frameworks/*.framework` and registers each command name
with `native_offload_add_handler`. Registration closes when the first guest
thread starts, so frameworks are only discovered at app launch.

The guest shell finds a command through `PATH`, so a file must exist under that
name. For each registered name the app creates `/usr/local/bin/NAME` in the
booted root when no file exists there. The placeholder is a shell script that
runs when the app does not run the command (`NO_OFFLOAD=1`, arguments the
program does not take, or a program that cannot start): it runs the guest's
own program of the same name in `/usr/bin` or `/bin` when one is installed,
and otherwise prints an error and exits with status 127. It starts with
`#!/bin/sh`, except for the names `ffmpeg` and `ffprobe`, whose placeholder
has no `#!` line because exec does not offload a shebang script with those
names. An
existing file is left unchanged. Only an exec of exactly `/usr/local/bin/NAME`
runs the native program, so a guest program of the same name elsewhere is not
shadowed, and `NO_OFFLOAD=1` in the guest environment turns the native program
off. A name that is already registered, for example by a built-in guest
command, is ignored and logged.

## Running a program

The handler is registered with the program as its context, so `argv[0]` may
be anything. It receives the legacy handler arguments: argv with guest paths translated to host
paths (see [Arguments](#arguments)), the host directory of the guest working
directory as the working directory of the program's threads, and pipe-backed
stdout and stderr. The guest environment is not passed. The program's
environment is the app's environment plus `LKNativeEnvironment`.

For each run the handler:

1. refuses with status 125 if another native program is running, or if this
   program already ran since the app launched and is not marked
   `LKNativeRepeatable`, because many runtimes cannot be initialised twice. A
   repeated run reuses the loaded image, so the program's static state carries
   over from the previous run;
2. loads the executable with `dlopen(RTLD_NOW | RTLD_LOCAL)`, returning 126
   with the `dlerror()` text on failure;
3. rebinds selected imports in the program's image only;
4. points descriptors 0, 1 and 2 at the guest stdin (or `/dev/null` when it has
   no host descriptor), stdout and stderr pipes;
5. calls the entry point on a new thread with a 32 MiB stack and waits until it
   returns or the program calls `exit`;
6. flushes `stdout` and `stderr`, restores descriptors 0 to 2 and returns the
   status modulo 256 as the guest exit status.

Output reaches the guest byte for byte: carriage returns are not translated, and
interrupted or short writes are retried.

## Fresh data

A repeated run reuses the loaded image, so static variables keep the values
the previous run left. Programs that set process-wide state once, such as a
Rust program's logger or an error flag, then fail or misreport on the second
run. With `LKNativeFreshData`, the loader saves the image's writable segments
(everything writable except `__DATA_CONST`) at the first run, after loading
and static initialisers and before the imports are rebound, and copies them
back before each later run. Memory that earlier runs allocated and kept in
those variables is leaked, and threads left running by an earlier run would
see their variables reset, so the key suits programs whose threads have all
ended when `main` returns. Only the program's own image is restored, not its
dependent dylibs.

## Working directory

The program's entry thread works in the host directory of the guest's working
directory: a name the program opens as it is, such as an output file
`out.mp4`, resolves there. This is the thread's own working directory
(`pthread_fchdir_np`); the app's working directory never moves, so other
threads of the app are not affected. When the guest's working directory has no
host directory (tmpfs, `/proc`), the program is not run.

Threads the program creates with `pthread_create` start in the working
directory of the thread that created them; so do threads that the libraries
the framework brings with it create (its dependent dylibs outside `/usr/lib`
and `/System`, whose imports are rebound the same way). `chdir` and `fchdir`
called by the program or those libraries move only the calling thread, and
are refused with `EACCES` on a thread the program did not create (a dispatch
worker would keep the directory when the app reuses it). Threads that system
libraries create for the program, such as dispatch queue workers, work in the
app's working directory, so a program that opens relative names from a
dispatch queue does not find them. A bare name, or the first component of a
relative path in text, that exists in the app's working directory refuses the
run, so such a thread cannot open anything of the app's by it.

## Arguments

Every argument that could name a file is resolved through the guest's file
system, and the program gets the host path of what it names: an absolute or
relative path, the value of `--name=VALUE` or of a short option with a value
glued to it (`-o/x`), and a `file:` URL. A path must resolve inside the
guest's tree or a mounted folder without crossing a host link, or the run is
refused. A single name without `/` that names nothing in the working directory
is passed as it is: an option value such as `4`, or a file the program is to
create, which then appears in the working directory. Such a name is refused
when it is a host link in the working directory. Other URLs are passed as they
are.

Without `LKNativePathArguments`, any other argument with a `/` in it refuses
the run, so values such as `-r 30000/1001` or `-vf scale=iw/2:ih/2` cannot be
given. With it, only the declared arguments are paths and the others are text,
passed as they are, unless the text holds an absolute path (at its start, after
a short option, or after one of `= : , ; ' " [ ] ( ) | < >`, a space or a
backslash), a `file:` URL or a `..` component, which refuses the run. A text
argument with a relative path inside it, such as `movie=clip.mp4`, reaches the
program as it is and is opened in the working directory. Each piece of such
text between separators (also `@`, as in a response file `@list`) is walked
from the working directory without following anything: a piece that would
cross a host link (`movie=L/x` where `L` is a link in a mounted folder), or a
glob pattern that matches one, refuses the run. For ffmpeg, for example:

```xml
<key>LKNativePathArguments</key>
<dict>
    <key>Options</key>
    <array><string>-i</string></array>
    <key>Positions</key>
    <array><integer>-1</integer></array>
</dict>
```

## Network

The program opens its own sockets with the app's rights: they do not go
through the guest socket layer and its device-service policy
([GUEST_POLICY.md](GUEST_POLICY.md)). Until the app allows device services,
an argument holding a URL whose host is the phone itself (loopback, the
unspecified address, `localhost`, or one of the phone's interface addresses,
such as its Wi-Fi address), a link-local address or an address in
10.7.0.0/24, or whose port is 62078, refuses the run. The port is read as
programs read it: after spaces and a sign, up to the first non-digit, and
only its low 16 bits count (`+62078`, `127614` and `-3458` are all 62078). A
host name that resolves to the phone, or an address the program builds
itself, is not caught.

## Rebound imports

The loader rewrites the program image's non-lazy (`__got`) and lazy symbol
pointers, using the indirect symbol table. Other images, including the app and
libraries the program loads, keep their bindings.

| Imports | Behaviour in the program |
|---|---|
| `exit`, `_exit`, `_Exit` | Record the status and finish the run. `exit` flushes `stdout` and `stderr`; `_exit` and `_Exit` discard their buffered output. The entry thread ends with `pthread_exit`; another calling thread is parked. |
| `err`, `verr`, `errc`, `verrc`, `errx`, `verrx` | Print the message as the system functions do, with the program's name, then end the run like `exit`. |
| `signal`, `sigaction` | Setting `SIGPIPE` to `SIG_IGN` passes through, since the app already ignores it; any other disposition for `SIGPIPE`, and installing a handler for `SIGUSR1`, `SIGSEGV` or `SIGBUS`, fails with `EINVAL`, because the emulator uses `SIGUSR1` and the app's fault handler takes `SIGSEGV` and `SIGBUS`. Other signals pass through to the system. |
| `abort` | Ends the run with status 134, discarding buffered output as `_exit` does, instead of ending the app. |
| `fclose` | Closing `stdin`, `stdout` or `stderr` only flushes the stream, since the streams and their descriptors belong to the app. Other streams close normally. |
| `_NSGetMachExecuteHeader`, `_NSGetExecutablePath`, `_NSGetArgc`, `_NSGetArgv`, `_NSGetEnviron`, `_NSGetProgname` | Answer for the program: its image, its executable path, its argv and environment. |
| `getsectiondata`, `getsegmentdata` | Use the program's header when given the app's `_mh_execute_header`. |
| `getsectbyname`, `getsegbyname`, `getsectdata` | Search the program's image. `getsectdata` returns the unslid address, as the system function does. |
| `_dyld_get_image_header`, `_dyld_get_image_name`, `_dyld_get_image_vmaddr_slide` | Index 0 describes the program's image. |
| `pthread_create` | The new thread starts in the working directory of the thread that creates it. Fails with `EAGAIN` when that directory cannot be opened. Also rebound in the framework's dependent dylibs. |
| `chdir`, `fchdir` | Change the working directory of the calling thread only; refused with `EACCES` on a thread the program did not create. Also rebound in the framework's dependent dylibs. |
| `exit`, `_exit`, `_Exit` in dependent dylibs | End the run, as in the program's own image. |

The app logs the number of pointer slots matched for each symbol, and prints
it on stderr when the framework sets `LKNativeVerbose`. If the image imports
`exit`, `_exit` or `_Exit` but none of its pointer slots for that symbol could
be rewritten, the run is refused with status 126, because the call would end
the whole app. A reference that does not go through a symbol pointer, such as
a function pointer stored in initialised data, is not rewritten.

## Limits

- The program runs in the app's process with the app's privileges, address
  space, heap, signal handlers and sandbox. A crash or `abort()` ends the app.
- Files the program creates exist on the host but the guest sees only those
  recorded in the fakefs database. After a run, the app records new regular
  files directly in the guest working directory and in the directories of
  absolute (or `./`) path arguments. Files in new subdirectories, the new
  directories themselves and files at other paths stay invisible to the guest,
  which reports them as missing; for example a program that creates `build/x.o`
  or `out/` in an empty tree. Write output to the working directory or name it
  by an absolute path argument.
- Guest file ownership and permissions do not apply: the program opens host
  files directly with the app's access, including paths outside the guest
  root.
- Static initialisers run during `dlopen`, before the imports are rebound.
- The program image's imports are rebound, and in the dylibs the framework
  brings with it only `pthread_create`, `chdir`, `fchdir` and the `exit`
  family. A system library, or a library the program loads later with
  `dlopen`, that calls `exit` itself ends the whole app. Swift's `CommandLine`
  and `ProcessInfo`, and Foundation in general, read the process's own
  arguments and name, so they see the app's, not the program's.
- Threads the program leaves running, and threads parked by `exit`, are leaked
  until the app exits. The image is never unloaded.
- Programs that run code on the main queue, call `dispatch_main()` or use an
  asynchronous Swift `main` are unsupported. If such a program calls `exit` on
  the main thread, the run ends with its status but the main thread never
  returns to the queue: the app stays responsive to touch while work queued
  for the main thread stops, and Termios has to be restarted.
- `atexit` handlers and static destructors do not run on `exit`.
- Descriptors 0 to 2 are redirected for the whole process while the program
  runs. Output written after the run by leaked threads goes to the app's own
  descriptors.
- Ctrl-C, `SIGTERM`, `SIGHUP` (for example from closing the terminal),
  `SIGQUIT` or `SIGKILL` sent to the guest task abandons the run: the command
  returns 128 plus the signal number at once, descriptors 0 to 2 are restored,
  and the program's threads keep running, since they cannot be stopped safely.
  The program is then refused until Termios restarts. Signals do not reach
  the program itself.
- Once the program has finished, output it still writes, for example from a
  thread holding a duplicate of the output pipe, is forwarded for at most two
  more seconds; then the guest command completes.
- The program reads the guest's stdin only when it is a pipe, a regular file
  or a socket backed by a host descriptor. A terminal, device or in-memory file
  as stdin gives the program `/dev/null`.
- `LKNativeEnvironment` values are set in the app's environment for the whole
  session.
- The C `stdin`, `stdout` and `stderr` streams are the app's. Each run starts
  with the buffered input of `stdin` discarded and the error and end-of-file
  state of all three cleared, unless a thread left behind by an earlier run
  holds a stream's lock.
- Only arm64 images are supported; pointers are written without arm64e
  authentication.

## Probe

`tools/native-probe/probe.c` is a test program that reports, one line per
check, what an in-process program can do on a device: arguments and
environment, terminal and PTY access, process creation, pipes and sockets, JIT
and address-space reservations, memory and descriptor limits, the rebound image
queries, file access, threads, the app-group container and whether the app's
signature carries the increased-memory-limit and extended-virtual-addressing
entitlements. It also reports what arrives on stdin, whether a debugger is
attached (`P_TRACED`), the page size and whether a file mapping at a 4 KiB
offset works (iOS pages are 16 KiB), how many descriptors and threads the
process can actually add, whether `kqueue` accepts process and user events,
the longest Unix-socket path that binds in `TMPDIR` and whether the
`BGContinuedProcessingTask` API exists (a trial needs an identifier the app
registers at launch, so the probe only reports availability). The descriptor
and thread checks briefly use up those resources in the app process, so run the
probe while nothing else is busy. The workflow
`.github/workflows/unsigned-ipa.yml` builds it as `NativeProbe.framework` with
the command name `native-probe`, marks it `LKNativeRepeatable` and
`LKNativeVerbose` (each run starts with the rebinding counts on stderr), and
packages a second IPA containing it.

| Command | Effect |
|---|---|
| `native-probe` | Runs every check, then calls `exit(7)` from a secondary thread. |
| `native-probe --return` | Runs every check and returns 3 from `main`. |
| `native-probe --exit` | Runs every check and calls `exit(5)` from `main`. |
| `native-probe --sleep SECONDS` | Prints a line every second, for testing Ctrl-C and closing the terminal. |
| `native-probe --symbols NAME...` | Reports whether `dlsym` finds each name, with or without a leading underscore. |
| `native-probe --heartbeat SECONDS FILE` | Appends a timestamp to `FILE` every second for `SECONDS`, then prints the largest gap between lines. |
| `native-probe --alloc MIB` | Allocates and touches memory in 64 MiB steps up to `MIB`, printing the available memory after each step. It stops early when less than 96 MiB would remain. |
| `native-probe --alloc-file MIB` | The same through one `MAP_SHARED` mapping of an unlinked file in `TMPDIR`, to compare the ceiling of file-backed memory, whose dirty pages the system can write back, with anonymous memory. |
| `native-probe --locked-io SECONDS FILE` | Appends a line to `FILE` and calls `fsync` every second, reporting the file's data-protection class and each failed write: lock the phone meanwhile to see whether files stay writable while it is locked. |
| `native-probe --bench SECONDS` | A fixed integer workload, reported per second with the thermal state (0 nominal to 3 critical) and low-power mode. |

`--json` before any of these prints each line as a JSON object,
`{"check":"NAME","result":"TEXT"}`, which `termios selftest` collects into
its report.
