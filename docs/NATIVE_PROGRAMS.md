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
| `LKNativeGuestEnvironment` | array of strings | Optional names of variables the program reads from the guest environment the command was run with, instead of the app's. A value starting with `/` is a guest path: the program gets its host path, or no variable when it has none. |
| `LKNativeGitExcludes` | Boolean | Optional. When true, the program gets no `XDG_CONFIG_HOME` and, as `HOME`, a directory the app makes whose only content is `.config/git/ignore`, a link to the global git excludes file the guest's own program would read. See [Git configuration](#git-configuration). |
| `LKNativeVerbose` | Boolean | Optional. When true, each run first prints, on the command's stderr, how many pointer slots were rewritten and how many imports exist for each rebound symbol. |
| `LKNativeRepeatable` | Boolean | Optional. When true, the program may run again in the same app session. |
| `LKNativeFreshData` | Boolean | Optional, with `LKNativeRepeatable`. When true, each run after the first starts with the program image's writable data as it was after loading. See [Fresh data](#fresh-data). |
| `LKNativePathArguments` | dictionary | Optional. Which arguments are paths: `Options`, an array of option names whose value is a path (the next argument, or for a name starting with `--` also the text after `=`), and `Positions`, an array of argument indexes from 1, where a negative index counts from the end (`-1` is the last argument). With `Operands`, the program's option grammar instead of `Positions`. See [Arguments](#arguments) and [Option grammar](#option-grammar). |

Command names may contain letters, digits, `.`, `_`, `+`, and `-`, up to 64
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
program does not take, or a program that cannot start). It runs the guest's
own program of the same name in `/usr/bin` or `/bin` when one is installed,
and otherwise prints an error and exits with status 127. The script starts with
`#!/bin/sh`, except for the names `ffmpeg` and `ffprobe`, whose placeholder
has no `#!` line because exec does not offload a shebang script with those
names. An existing file is left unchanged.

Only an exec of exactly `/usr/local/bin/NAME`
runs the native program, so a guest program of the same name elsewhere is not
shadowed, and `NO_OFFLOAD=1` in the guest environment turns the native program
off. A name that is already registered, for example by a built-in guest
command, is ignored and logged.

## Running a program

The handler is registered with the program as its context, so `argv[0]` may
be anything. It receives the legacy handler arguments: argv with guest paths translated to host
paths (see [Arguments](#arguments)), the host directory of the guest working
directory as the working directory of the program's threads, and pipe-backed
stdout and stderr. The program's environment is the app's environment plus
`LKNativeEnvironment`, with the guest's values of the variables named in
`LKNativeGuestEnvironment`; the rest of the guest environment is not passed.

For each run the handler:

1. waits while another native program runs (see [One at a time](#one-at-a-time)),
   and refuses with status 125 if this program already ran since the app
   launched and is not marked `LKNativeRepeatable`, because many runtimes
   cannot be initialised twice. A repeated run reuses the loaded image, so the
   program's static state carries over from the previous run unless the
   framework sets `LKNativeFreshData`;
2. loads the executable with `dlopen(RTLD_NOW | RTLD_LOCAL)`, returning 126
   with the `dlerror()` text on failure;
3. rebinds selected imports in the program's image only;
4. points descriptors 0, 1, and 2 at the guest stdin (or `/dev/null` when it has
   no host descriptor), stdout, and stderr pipes;
5. calls the entry point on a new thread with a 32 MiB stack and waits until it
   returns or the program calls `exit`;
6. flushes `stdout` and `stderr`, restores descriptors 0 to 2, and returns the
   status modulo 256 as the guest exit status.

Output reaches the guest byte for byte: carriage returns are not translated, and
interrupted or short writes are retried. With `ShowTypedPaths` (see
[Option grammar](#option-grammar)), host paths in the output are shown as typed.

## One at a time

Descriptors 0 to 2 belong to the whole app, so one native program runs at a
time. A command started while another runs waits for it; Ctrl-C, `SIGTERM`,
`SIGHUP`, or `SIGQUIT` ends the wait with status 128 plus the signal number.

When the guest has its own program of the same name in `/usr/bin` or `/bin`,
the command runs that program instead (through the placeholder) when waiting
looks like a deadlock, which is when any of these is true:

- the running program's output has waited 300 ms for its reader;
- the running program has waited 300 ms for its standard input (the two
  commands may be joined by a pipe, as in `rg a | rg b`);
- the running program was interrupted 300 ms ago and has not ended (see
  [Interrupting a program](#interrupting-a-program));
- the wait has lasted 60 seconds.

When the guest has no such program, the command waits for an interrupted
program to end, and otherwise ends at the same point, with status 125 and a
message that another native program is running.

A command the app accepts keeps the turn from then until its program starts
(at most 2 seconds), so the two commands of a pipeline such as `rg a | rg b`
cannot both be accepted and then wait for each other.

## Interrupting a program

Ctrl-C, `SIGTERM`, `SIGHUP` (for example from closing the terminal),
`SIGQUIT`, or `SIGKILL` sent to the guest task ends the command at once with
status 128 plus the signal number. Signals do not reach the program itself, and
its threads cannot be stopped safely, so they keep running. From then on their
standard output and error are a pipe that nobody reads, and their standard input
is at its end.

A program that ends on a failed write, as ripgrep does, ends at its next
write. One that writes nothing (a search that finds nothing) is
stopped through its file calls instead: from the interrupt on, its `read`,
`open`, `openat`, `stat`, `opendir`, and the other path calls fail with
`ECANCELED`, its directory reads end, and it maps no more files, so a
directory walk ends within a few files. A file the program mapped into
memory before the interrupt is searched to its end without any call that
could fail, so such a run goes on until that file is done (ripgrep maps the
files named on its command line when there are at most ten).

Until the run has ended, the app's descriptors 0 to 2 stay redirected and the
next native program waits for it, so the program can run again in the same
session, without restarting Termios. When the run has not ended 300 ms after the
interrupt, the next command runs the guest's own program instead; a command
without one waits for the run to end, for at most 60 seconds, as described under
[One at a time](#one-at-a-time).

The turn passes as soon as the run ends. The next run puts the image's writable
data back, so it starts only after the program's main thread has left the image
(its thread-local destructors included), or 2 seconds after the run ended when
that thread does not end (a program that called `exit` on another thread while
its main thread waits for good).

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
`out.mp4`, resolves there. Only the thread's own working directory is set
(`pthread_fchdir_np`); the app's working directory never moves, so other
threads of the app are not affected. When the guest's working directory has no
host directory (tmpfs, `/proc`), the program is not run.

Threads the program creates with `pthread_create` start in the working
directory of the thread that created them. The same holds for threads created by
the libraries the framework brings with it (its dependent dylibs outside
`/usr/lib` and `/System`, whose imports are rebound the same way). `chdir` and `fchdir`
called by the program or those libraries move only the calling thread, and
are refused with `EACCES` on a thread the program did not create (a dispatch
worker would keep the directory when the app reuses it). Threads that system
libraries create for the program, such as dispatch queue workers, work in the
app's working directory, so a program that opens relative names from a
dispatch queue does not find them. A bare name, or the first component of a
relative path in text, that exists in the app's working directory refuses the
run, so such a thread cannot open anything of the app's by that name.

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

The mounts that the arguments and the working directory are on must be
writable, because the program changes host files, which know nothing of the
guest's mounts. When root made one of them read-only in the guest
(`mount -o remount,ro` or `remount,bind,ro`), the run is refused, also when the
program would only read there, and the guest's own program of the same name runs
instead. While a native program runs, these mounts cannot be made read-only or
unmounted (`EBUSY`). A folder that the app mounted read-only is different: the
program reads it, and what would change it fails (see
[Files outside the guest](#files-outside-the-guest)).

Without `LKNativePathArguments`, any other argument with a `/` in it refuses
the run, so values such as `-r 30000/1001` or `-vf scale=iw/2:ih/2` cannot be
given. With the key, only the declared arguments are paths and the others are
text, passed as they are. Text refuses the run when it holds an absolute path (at
its start, after a short option, or after one of `= : , ; ' " [ ] ( ) | < >`, a
space, or a backslash), a `file:` URL, or a `..` component. A text
argument with a relative path inside it, such as `movie=clip.mp4`, reaches the
program as it is and is opened in the working directory. Each piece of such
text between separators (also `@`, as in a response file `@list`) is walked
from the working directory without following anything: a piece that would
cross a host link (`movie=L/x` where `L` is a link in a mounted folder), or a
glob pattern that matches one, refuses the run. An example for ffmpeg:

```xml
<key>LKNativePathArguments</key>
<dict>
    <key>Options</key>
    <array><string>-i</string></array>
    <key>Positions</key>
    <array><integer>-1</integer></array>
</dict>
```

## Option grammar

With `Operands` in `LKNativePathArguments`, the app reads the arguments as a
getopt-style parser does (Rust's `lexopt`, for example): `--name=value` and
`--name value`, short options bundled with the value of the first one that
takes a value glued (`-iA3`, `-A=3`) or in the next argument (`-iA 3`), `--`
ending the options, and `-` alone an operand. These are the keys:

| Key | Type | Meaning |
|---|---|---|
| `Options` | array of strings | Options whose value is a path. |
| `Values` | array of strings | The other options that take a value. Every option not listed takes none. |
| `Operands` | string | `paths`: every operand is a path. `after-pattern`: the first operand is text (a pattern) unless one of `PatternOptions` was given; the others are paths. |
| `PatternOptions` | array of strings | Options after which every operand is a path (an option that gives the pattern, or a mode without one). |
| `Decline` | array of strings | Options the program is not run with: the command runs the guest's own program of the same name, through the placeholder. |
| `DeclineEnvironment` | array of strings | Variables that do the same when the guest environment sets them. |
| `TextUnchecked` | Boolean | Arguments that are not paths are text the program never opens (patterns, globs, numbers), passed as they are without the checks of [Arguments](#arguments). |
| `ShowTypedPaths` | Boolean | The program's stdout and stderr show each path it was given as typed, and any other host path inside the guest root as its guest path. A path argument with a quote, backslash, or control character, which a JSON string would escape, makes the command run the guest's own program instead. |

Paths are resolved as in [Arguments](#arguments). A path typed with a
trailing `/` keeps it, so that the program joins names to it as typed. The
output is rewritten as it passes: the longest host path that matches wins,
and text that may be the start of one is held back until more output, or
its end, decides.

## Directory walks

What the host stores differs from what the guest sees: links, FIFOs, sockets, and
devices made in the guest are small regular files on the host, the mount point of
a shared folder is a host link, and the host may hold files the guest does not
have (files a native program created in a new subdirectory, for example). A
program that lists directories with
`opendir` and `readdir` gets each entry's `d_type` as the guest sees it, from
the root file system's database, and no entry the guest does not have. In a
mounted folder, an entry that the database does not know yet keeps the
host's type, so a host link there stays a link. A walk that trusts `d_type`,
as Rust's directory walkers do, therefore skips guest links (unless the
program follows links) and enters shared folders. `stat` and `lstat` are not
rewritten: they still answer with the host's types.

## Files outside the guest

The program sees only the guest's root file system and its mounted folders.
Every import that takes a path (`open`, `openat`, `stat`, `lstat`,
`fstatat`, `opendir`, `realpath`, `readlink`, `readlinkat`, `access`,
`faccessat`, `unlink`, `unlinkat`, `chdir`, and `fdopendir` and `fchdir`
for descriptors) answers as if a file elsewhere did not exist: the call
fails with `ENOENT`, whether the file exists or not.

The check is made on the file actually reached: the file is opened without
waiting and never as a controlling terminal, and the path of the open descriptor
must lie inside those trees. Absolute paths, relative paths with any number of
`..`, host links (a shared folder can hold them), and names in a directory
descriptor are all judged this way. A name that cannot be opened is judged by its
directory, and a last component that is a host link is reported as missing.
Writes are opened in the checked directory without following a final link.
`access` and `faccessat` answer only for names the program could `stat`.

In a folder mounted read-only (`termios files --ro`), opening for writing,
creating, truncating, and removing fail with `EROFS`, and so does `access` with
`W_OK`. The same is true of the calls that change a file through a descriptor
(`fchmod`, `fchown`, `fchflags`, `futimes`, `futimens`, `fsetattrlist`,
`fsetxattr`, `fremovexattr`, and `fcopyfile` to it). A folder that is mounted
twice, or that lies in another mounted folder, is read-only for a native program
as soon as one of the mounts is.

Errors that say nothing about where a name leads (`EMFILE`, `ENFILE`,
`ENOMEM`, `EAGAIN`, `EINTR`, `ENOBUFS`, and `EIO` from the file or its
directory) are reported as themselves, so a program short of descriptors
does not take its ignore files for missing ones. The app raises its
open-file soft limit to 10240 (Darwin's `OPEN_MAX`) at launch.

Other functions that take a path, or that walk or open paths inside the
system library where the rebinding does not reach (`fopen`, `scandir`,
`glob`, `fts_open`, `creat`, `remove`, `mkdir`, `rename`, `symlink`, `chmod`,
`statfs`, `getattrlist`, `bind` of a Unix socket, the `exec` family, `posix_spawn`, and others), fail with
`EACCES` (`posix_spawn` and `posix_spawnp` return `EPERM`). `dlsym` returns
these replacements for their names. A program image that imports one of
these functions without the loader reaching all its pointer slots does not
run (status 126).

## Git configuration

ripgrep reads git's global configuration: `core.excludesFile` from
`$HOME/.gitconfig`, then from `${XDG_CONFIG_HOME:-$HOME/.config}/git/config`,
and otherwise `${XDG_CONFIG_HOME:-$HOME/.config}/git/ignore`, with `~` in the
value replaced by `$HOME`. With `LKNativeGitExcludes`, the app reads those
files from the guest with the guest's `HOME` and `XDG_CONFIG_HOME`, works out
the excludes file as a guest path (guest links and `..` resolve inside the
guest, so `~/../../..` stops at `/`) and links its host path from the
program's own `HOME`. The program reads no text the guest wrote as a host
path. An excludes file that has no host path (on a tmpfs, for example) is
not applied by the native program.

## Network

The program opens its own sockets with the app's rights: they do not go
through the guest socket layer and its device-service policy
([GUEST_POLICY.md](GUEST_POLICY.md)). Until the app allows device services,
an argument holding a URL whose host is the phone itself (loopback, the
unspecified address, `localhost`, or one of the phone's interface addresses,
such as its Wi-Fi address), a link-local address, or an address in
10.7.0.0/24, or whose port is 62078, refuses the run. The port is read as
programs read it: after spaces and a sign, up to the first non-digit, and
only its low 16 bits count (`+62078`, `127614`, and `-3458` are all 62078). A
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
| `signal`, `sigaction` | Setting `SIGPIPE` to `SIG_IGN` passes through, since the app already ignores it; any other disposition for `SIGPIPE`, and installing a handler for `SIGUSR1`, `SIGSEGV`, or `SIGBUS`, fails with `EINVAL`, because the emulator uses `SIGUSR1` and the app's fault handler takes `SIGSEGV` and `SIGBUS`. Other signals pass through to the system. |
| `abort` | Ends the run with status 134, discarding buffered output as `_exit` does, instead of ending the app. |
| `fclose` | Closing `stdin`, `stdout`, or `stderr` only flushes the stream, since the streams and their descriptors belong to the app. Other streams close normally. |
| `_NSGetMachExecuteHeader`, `_NSGetExecutablePath`, `_NSGetArgc`, `_NSGetArgv`, `_NSGetEnviron`, `_NSGetProgname` | Answer for the program: its image, its executable path, its argv, and its environment. |
| `getsectiondata`, `getsegmentdata` | Use the program's header when given the app's `_mh_execute_header`. |
| `getsectbyname`, `getsegbyname`, `getsectdata` | Search the program's image. `getsectdata` returns the unslid address, as the system function does. |
| `_dyld_get_image_header`, `_dyld_get_image_name`, `_dyld_get_image_vmaddr_slide` | Index 0 describes the program's image. |
| `pthread_create` | The new thread starts in the working directory of the thread that creates it. Fails with `EAGAIN` when that directory cannot be opened. Also rebound in the framework's dependent dylibs. |
| `chdir`, `fchdir` | Change the working directory of the calling thread only; refused with `EACCES` on a thread the program did not create, and with `ENOENT` for a directory outside the guest's files. Also rebound in the framework's dependent dylibs. |
| `isatty` | For descriptors 0 to 2, whether the guest's descriptor is a terminal (the program's own are pipes). |
| `getenv` | Answers from the program's environment, which holds the guest's values of `LKNativeGuestEnvironment`. |
| `read` | Notes when the program waits for its standard input (see [One at a time](#one-at-a-time)). |
| `opendir`, `fdopendir`, `readdir`, `closedir` | Entries and their types as the guest sees them (see [Directory walks](#directory-walks)). |
| `open`, `openat`, `stat`, `lstat`, `fstatat`, `realpath`, `readlink`, `readlinkat`, `access`, `faccessat`, `unlink`, `unlinkat`, `dlsym`, `fchmod`, and other functions that take a path or change a file | Only the guest's files (see [Files outside the guest](#files-outside-the-guest)). Also rebound in the framework's dependent dylibs. |
| `exit`, `_exit`, `_Exit` in dependent dylibs | End the run, as in the program's own image. |

The app logs the number of pointer slots matched for each symbol, and prints
it on stderr when the framework sets `LKNativeVerbose`. If the image imports
`exit`, `_exit`, or `_Exit` but none of its pointer slots for that symbol could
be rewritten, the run is refused with status 126, because the call would end
the whole app. A reference that does not go through a symbol pointer, such as
a function pointer stored in initialised data, is not rewritten.

## Limits

- The program runs in the app's process with the app's privileges, address
  space, heap, signal handlers, and sandbox. A crash or `abort()` ends the app.
- Files the program creates exist on the host, but the guest sees only those
  recorded in the fakefs database. Under a bind mount that root made in the
  guest, a file is recorded where the mount's source has it. After a run, the app records new regular
  files directly in the guest working directory and in the directories of
  arguments with a `/` in them, also after `--name=` or `-o`. New subdirectories, the files in them, and
  files at other paths stay invisible to the guest, which reports them as
  missing; an example is a program that creates `build/x.o` or `out/` in an empty
  tree. Write output to the working directory or name it by an absolute path
  argument.
- Guest file ownership and permissions do not apply: the program opens host
  files in the guest's tree directly with the app's access (see
  [Files outside the guest](#files-outside-the-guest) for the rest). For that
  reason, a native program runs only for a process whose effective user is `root`;
  for any other user the guest's own program of the same name runs instead
  (for `rg`, Alpine's `ripgrep` once installed), and without one the
  placeholder says the command is unavailable.
- Static initialisers run during `dlopen`, before the imports are rebound.
- The program image's imports are rebound, and in the dylibs the framework
  brings with it only `pthread_create`, `chdir`, `fchdir`, and the `exit`
  family. A system library, or a library the program loads later with
  `dlopen`, that calls `exit` itself ends the whole app. Swift's `CommandLine`
  and `ProcessInfo`, and Foundation in general, read the process's own
  arguments and name, so they see the app's, not the program's.
- Threads the program leaves running, and threads parked by `exit`, are leaked
  until the app exits. The image is never unloaded.
- Programs that run code on the main queue, call `dispatch_main()`, or use an
  asynchronous Swift `main` are unsupported. If such a program calls `exit` on
  the main thread, the run ends with its status but the main thread never
  returns to the queue: the app stays responsive to touch while work queued
  for the main thread stops, and Termios has to be restarted.
- `atexit` handlers and static destructors do not run on `exit`.
- Descriptors 0 to 2 are redirected for the whole process while the program
  runs. Meanwhile `NSLog` writes to the system log and the app's own stderr
  only (through Foundation's log function hook), so no line the app logs that
  way, nor any line of a multi-line message, reaches the guest; lines that
  still start with the date, the time, and `Termios[PID:` are also taken out
  of the program's output. Other writes of the app to those descriptors
  (`printf` from another thread) reach the guest.
  Output written after the run by leaked threads goes to the app's own
  descriptors.
- An interrupted program keeps running until it ends by itself (see
  [Interrupting a program](#interrupting-a-program)); one that never ends
  keeps the next native program waiting until Termios restarts.
- Once the program has finished, output it still writes, for example from a
  thread holding a duplicate of the output pipe, is forwarded for at most two
  more seconds; then the guest command completes.
- The program reads the guest's stdin only when it is a pipe, a regular file,
  or a socket backed by a host descriptor. A terminal, device, or in-memory file
  as stdin gives the program `/dev/null`.
- `LKNativeEnvironment` values are set in the app's environment for the whole
  session.
- The C `stdin`, `stdout`, and `stderr` streams are the app's. Each run starts
  with the buffered input of `stdin` discarded and the error and end-of-file
  state of all three cleared, unless a thread left behind by an earlier run
  holds a stream's lock.
- Only arm64 images are supported; pointers are written without arm64e
  authentication.

## Native rg

Builds with `Rg.framework` (`tools/native/rg`, the unmodified ripgrep 15.1.0
release) run `rg` natively: a search runs at the device's full speed instead
of through the interpreter, and Claude Code's searches, which call `rg`, are
faster too. The output is the same as that of Alpine's `ripgrep` package
(colour, headings, and line numbers on a terminal, paths as typed).

The guest's own `rg` (`apk add ripgrep`) runs instead, more slowly, in these
cases:

- the command uses an option the native build does not have or that depends on
  the host: `-L`/`--follow`, `-z`/`--search-zip`, `--pre`, `--hostname-bin`,
  `--path-separator`, `--hyperlink-format`, `-P`/`--pcre2`, `--engine`,
  `--auto-hybrid-regex`, or `--pcre2-version`;
- `RIPGREP_CONFIG_PATH` is set;
- a path argument would leave the guest's files or holds a quote, backslash, or
  control character;
- the command would wait for another native `rg` that may be waiting for it (see
  [One at a time](#one-at-a-time)).

Without the package installed, those commands print an error and exit with
status 127.

To run the guest's own `rg` for one command or a whole session, set
`NO_OFFLOAD=1`:

```sh
NO_OFFLOAD=1 rg needle
export NO_OFFLOAD=1
```

`rg --version` tells which one runs: the native build reports
`features:-pcre2`.

## Probe

`tools/native-probe/probe.c` is a test program that reports, one line per
check, what an in-process program can do on a device: arguments and
environment, terminal and PTY access, process creation, pipes and sockets, JIT
and address-space reservations, memory and descriptor limits, the rebound image
queries, file access, threads, the app-group container, and whether the app's
signature carries the increased-memory-limit and extended-virtual-addressing
entitlements. It also reports what arrives on stdin, whether a debugger is
attached (`P_TRACED`), the page size and whether a file mapping at a 4 KiB
offset works (iOS pages are 16 KiB), how many descriptors and threads the
process can actually add, whether `kqueue` accepts process and user events,
the longest Unix-socket path that binds in `TMPDIR`, and whether the
`BGContinuedProcessingTask` API exists (a trial needs an identifier the app
registers at launch, so the probe only reports availability). The descriptor
and thread checks briefly use up those resources in the app process, so run the
probe while nothing else is busy.

The workflow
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

The probe's checks of files outside the guest (the app-group container, `TMPDIR`)
find them missing or refused, as any native program does (see
[Files outside the guest](#files-outside-the-guest)).

`--json` before any of these prints each line as a JSON object,
`{"check":"NAME","result":"TEXT"}`, which `termios selftest` collects into
its report.
