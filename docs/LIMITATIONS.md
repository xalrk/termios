# Limitations

`ios-linuxkit` provides Linux compatibility inside an application process. It does not isolate hostile code from the host application and does not implement a complete Linux kernel or AArch64 machine.

## Security boundary

The runtime assumes one user inside an outer iOS sandbox. Guest permissions, memory safety, and thread safety do not confine hostile code. A guest process can exercise a large C/assembly codebase and any host integration exposed by the app.

Do not use the runtime to confine hostile workloads. Read [SECURITY.md](../SECURITY.md) for vulnerability reporting and the security model.

Bind mounts and native offload widen the guest's access:

- a bind mount exposes a selected host-sandbox directory through fakefs;
- an in-process native handler receives guest-controlled arguments and runs as host code;
- a spawned native mapping runs a host executable outside instruction emulation.

Validate paths and arguments at the host boundary.

## Native offload and cancellation

[Cooperative offload](NATIVE_OFFLOAD.md) is startup-only and has no production
handler registration. It refuses sibling/exiting guest groups and unsupported
stdio. Only connected TCP streams have the validated per-call nonblocking,
byte/retry contract; Apple TTY/UI, PTY, file, and pipe stdio are not admitted.
Poll readiness does not guarantee that a write returns within a deadline.

Cooperative checkpoints are not a watchdog. Local VFS operations can block,
workers cannot be abandoned, and a handler must close its owned descriptors and
join its workers before returning. The test-only local-copy example bounds bytes
and calls, retains partial output on failure/cancellation, and never removes a
potentially replaced output path. It provides no stable source snapshot, atomic
publication, or durable-storage guarantee. Legacy handlers retain host chdir,
path translation, scans, and blocking forwarders; their cancellation is not made
bounded by the cooperative API.

## Guest architecture

Only an AArch64 guest is supported. `meson_options.txt` accepts only `arm64`, and `meson.build` rejects another guest architecture. The Linux command-line build also requires an AArch64 host for the precompiled AArch64 gadgets.

Instruction support is incomplete. Unsupported or unrecognised encodings raise the guest undefined-instruction path. The guest is offered the base FP and AdvSIMD instruction sets only (`AT_HWCAP` reports `fp` and `asimd`, `AT_HWCAP2` is zero). `tests/arm64/simd-gaps/run-sweep.sh` runs every SIMD and FP data-processing encoding, with one fixed choice of registers and two input states, on the host CPU and in the guest. On a Cortex-A76 host every base encoding gives the host's result, and the FP16, RDM, and dot product encodings raise SIGILL. Several older gadgets do not set the FPSR exception flags and run under the host FPCR. `tests/arm64/int-ops/run-sweep.sh` does the same for integer data-processing instructions; loads, stores, and branches have no such sweep.

## Linux facilities

The runtime implements Linux interfaces in user space. The following classes are absent or incomplete:

- kernel modules and direct kernel control;
- Linux namespaces, cgroups, and the mount behaviour needed by Docker containers;
- hardware passthrough such as GPUs and arbitrary USB devices;
- a general BPF, perf, or fanotify implementation;
- complete AIO and `io_uring` semantics;
- every modern syscall, socket option, `procfs` field, and filesystem edge case;
- GUI stacks such as X11 or Wayland in the supplied app.

Some calls that exist answer less than Linux does:

- `O_TMPFILE` makes a file on tmpfs only. On the root file system it fails with `EOPNOTSUPP`, for which programs have a fallback;
- file leases (`F_SETLEASE`) and file handles (`name_to_handle_at`, `open_by_handle_at`) work on the root file system and on tmpfs. Another app that opens a file in a mounted folder does not break a lease, and the handle of a deleted file that is still open fails with `ESTALE`;
- a deleted file on the root file system cannot be opened again through `/proc/PID/fd` (`ENOENT`). On tmpfs it can;
- the attributes of `chattr`, such as immutable and append-only, are refused (`ENOTTY`);
- names on the root file system must be UTF-8 on iOS, and the Unicode normal forms of one name cannot name two files there: making or renaming a file to the second one fails with `EEXIST`;
- a pipe that was not full sends no `SIGIO` to its writer when something is read from it, and `F_NOTIFY` reports only changes made by programs in the guest;
- `splice` moves data from a named FIFO only into a pipe, `tee` does not work with a named FIFO (both fail with `EINVAL`), and the size of a named FIFO cannot be changed on iOS;
- all pipes together hold at most 128 MiB, and once they have 64 MiB (`fs.pipe-user-pages-soft`) a new pipe gets two pages, for root too;
- `ptrace` follows a child that asked to be traced, without system call stops, and attaching to a running process fails with `EPERM`;
- extended attributes work on the root file system, on `tmpfs`, and on FUSE mounts whose daemon knows them. Setting `security.capability` fails with `ENOTSUP`, as a file gives no capabilities here, and so do access control lists (`system.posix_acl_access` and `system.posix_acl_default`). On a folder mounted from the Files app, attributes are kept beside the mode and the owner, in the app: other apps never see them, and they go when the folder is unmounted. When an update of the app has no space left to add them to its database, setting one fails with `ENOSPC` until a later start of the app finds the space. The folder's own attributes, such as Finder's, are never shown. A folder mounted with `mount -t real` has none (`ENOTSUP`);
- no core file is written, and the status of a crashed process never has the core dump bit;
- `vm.max_map_count` counts only mappings that do not touch each other, so a few more fit than on Linux;
- `/proc/PID/pagemap` shows which pages are in memory, never where, for root too;
- `MADV_REMOVE` writes zeros into a file, whose storage stays;
- `vm.overcommit_memory` and `vm.overcommit_ratio` keep what root writes and change nothing: memory is never promised beyond what the app may use. `fs.nr_open` takes at most 1048576;
- a priority-inheritance lock (`FUTEX_LOCK_PI`) goes to the thread that waited longest, and lends its owner no priority. `FUTEX_WAIT_REQUEUE_PI` and `FUTEX_CMP_REQUEUE_PI` fail with `ENOSYS`;
- `seccomp` filters work, but a filter cannot hand a call to another process (`SECCOMP_FILTER_FLAG_NEW_LISTENER` fails with `EINVAL`), and `SECCOMP_RET_TRACE` always fails the call with `ENOSYS`. A program with a filter never runs as a built-in command of the app;
- capabilities, ambient ones too, are reported and give nothing: what root may do depends on the user id;
- a process has at most 128 POSIX timers (`timer_create` then fails with `EAGAIN`);
- `getrusage` and `wait4` report CPU times and peak memory, and no page faults or context switches. The peak is the most memory seen when a process asked or ended: memory it gave back before that is not counted;
- a program file that is open for writing is refused with `ETXTBSY` on the root file system and on tmpfs only: elsewhere, such as on FUSE, it still starts;
- a program its user cannot read does not start under a tracer that is not root's (`EACCES`), where Linux starts it and closes its memory to the tracer;
- a private mapping made past the end of a file shows zeros where the file grows later, on an Apple host. A new mapping shows its contents, and shared mappings follow the file;
- `EPOLLEXCLUSIVE` may wake more than one waiter;
- Ctrl-S and Ctrl-Q do not stop and start a terminal's output (`IXON` is kept and read back, no more), and the master of a terminal in packet mode (`TIOCPKT`) is told of no changes, only given the data;
- hints about how TCP sends and waits, such as `TCP_USER_TIMEOUT`, `TCP_QUICKACK`, `TCP_FASTOPEN`, `TCP_SYNCNT`, and `SO_PRIORITY`, and `IP_MTU_DISCOVER` and `IP_FREEBIND`, are kept and read back but change nothing on the network;
- control messages of IP sockets, such as `IP_PKTINFO` and `IP_RECVTTL`, are neither sent nor received.

`mount` makes, remounts, binds (`MS_BIND`, with `MS_REC`), and moves mounts, with these differences from Linux:

- there is one mount namespace, and every mount is private: `MS_SHARED` and `MS_UNBINDABLE` fail with `EINVAL`, and so does unmounting with `MNT_EXPIRE`;
- nothing can be mounted on `/`, and a folder that the app mounted as a file system of its own cannot be moved (`EPERM`);
- a bind mount finds what it shows by name. It follows a rename. Removing the source, or renaming another file over it, fails with `EBUSY`, where Linux allows both and the mount keeps the original;
- a file open through a bind mount also keeps the file system it belongs to busy;
- `noatime`, `nodiratime`, and `relatime` have an effect on tmpfs only, and `sync` has none. A remount changes the size limits of a tmpfs; other file systems ignore new options;
- the flags the app mounted a file system with, and `nosuid` and `nodev` of a FUSE mount that is not root's, stay through every remount and bind.

Optional probes may receive `ENOSYS` and fall back. Fallback paths can let a program continue without that facility.

## Runtime compatibility settings

The guest environment supplies conservative defaults for Go and JavaScriptCore:

```text
GODEBUG=asyncpreemptoff=1
GOMAXPROCS=2
JSC_numberOfGCMarkers=1
JSC_useConcurrentGC=0
```

These settings disable Go asynchronous pre-emption, limit Go scheduler parallelism, and serialise JavaScriptCore garbage collection. Programs run with less concurrency than on native Linux unless they override the variables, and overriding them can reintroduce known signal or GC failures.

Node starts with V8 JIT disabled and a 512 MiB old-space limit. The initial launcher also disables V8's exposed WebAssembly path; later `execve` launches load `/lib/wasm-polyfill.js` when the root filesystem has it. That file gives `fetch()` its parser of HTTP answers in JavaScript, because Node has the parser only as WebAssembly. It is stricter than Node's own: folded headers, a space before the colon of a header, and lines that end without a carriage return are refused. Any other WebAssembly module can be loaded, but its functions throw an error, and `new WebAssembly.Module()` throws for them at once.

## Memory and code protection

The guest has a 48-bit virtual address model with 4 KiB pages and lazy reservations. Host memory remains managed by the application process. Mapping, copy-on-write, translated-block invalidation, and host-fault recovery have concurrency-sensitive paths; tests cover known failures but do not prove all memory races absent.

Taking memory away from a program (`munmap`, `mprotect`, `MAP_FIXED`, the copy after a `fork`) stops all its threads for a moment, because each runs guest code with the address space locked for reading. Linux needs no such stop, so a program whose many threads unmap or protect memory all the time runs at a fraction of the speed that its computing alone would suggest. Mapping new memory does not stop the others. See [the address space](ARCHITECTURE.md#address-space-and-memory).

On a 16 KiB host page, guest pages past the end of a mapped file but inside the file's last host page read as zeros, where Linux with 4 KiB pages sends `SIGBUS`; pages wholly past that host page give `SIGBUS` as on Linux. A private mapping of a file keeps its contents on Darwin when the file is truncated, where Linux sends `SIGBUS` for a page past the new end. A `CASP`, and an atomic that the host cannot perform (misaligned beyond what the host allows, or across a page), are emulated under one process-wide lock. These emulated operations are atomic against each other, but not against other atomics on the same memory.

The code tracks guest read, write, and execute permissions. Some comments and paths still reflect iSH's historical compatibility-first model, so callers should not treat guest page permissions as a security control against the host process.

Self-modifying code is supported when the guest flushes the instruction cache for the address it executes, as the architecture requires. Without a flush, only stores made through gadgets and C helpers are seen (the last written page per block boundary); stores made by natively translated code are not tracked. Blocks are tracked by the address they run at: a program that maps the same code twice, writes it through the writable mapping, and flushes only that address keeps running the stale translation of the executable mapping.

In ordinary builds, `kernel/calls.c` may demand-map readable zeros after an unmapped read fault if a mapped neighbour exists within 16 pages (64 KiB). A single-page unmap can therefore fail to deliver the SIGSEGV that native Linux would deliver. This mapping is separate from the compile-time-disabled broad synthetic recovery mode. Targeted V8 recovery paths also remain. The September load-PC test uses an isolated two-page unmap to obtain a real fault; it does not validate second-page-only faults or general `PROT_NONE` enforcement. See the [dated investigation](legacy/reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md).

## Host differences

Linux and Darwin use different signal frames, polling facilities, socket behaviours, filesystem metadata, and synchronisation APIs. The platform layer covers named seams, but some conditional code remains in socket, polling, native-offload, and lock paths.

Darwin forgets a TCP urgent byte that is the next byte to be read when more data arrives behind it: `recv` with `MSG_OOB` then fails with `EINVAL`, though `SIGURG` and `EPOLLPRI` told of the byte when it came. Darwin also tells nobody when the receiver of a Unix datagram has room again: a blocking send looks again every millisecond, and `poll` calls a non-blocking sender writable although its next send may give `EAGAIN`.

A connection to a Unix socket whose queue of waiting clients is full is refused by Darwin, where Linux waits for room. The runtime makes the program wait as on Linux and tries again after 1 to 16 milliseconds, so clients are not always served in the order in which they came.

File names are kept by Darwin's file system. It takes only valid UTF-8, so making a file whose name has other bytes, such as a name in Latin-1 from an old archive, fails with `EILSEQ`. Two names that differ only in how an accented letter is written (one character, or a letter followed by its accent) are the same file, where Linux has two. Both hold for the root file system and mounted folders, not for `tmpfs`.

A test passing on the Linux host does not establish iOS behaviour for:

- app lifecycle and background suspension;
- memory pressure and jetsam (iOS ending apps to free memory);
- entitlements and sandbox paths;
- signing, installation, or App Store processing;
- physical-device terminal input and rendering.

## The Termios app

The app has these limits:

- **Interrupted native searches.** Ctrl-C ends a native program's command at
  once, but its threads cannot be stopped safely. A file the program had
  already mapped into memory, such as each of up to ten files named on an
  `rg` command line, is searched to its end. Until the run ends, the next
  native `rg` runs the guest's own copy or waits for it
  ([Interrupting a program](NATIVE_PROGRAMS.md#interrupting-a-program)).
- **Servers while network listening is off.** With **Allow servers on the
  local network** (`net.listen`) off, the default, a UDP server bound to a
  fixed port on the wildcard address stays on loopback and cannot send to
  other hosts, and a dual-stack server bound to `::` answers on 127.0.0.1
  only, not on `::1`. Joining a multicast group fails with `EACCES`; with the
  permission on, it fails with `EINVAL`, since joins are not passed to the
  host. A server already listening on the network when the permission goes off
  keeps listening until it is restarted, and native programs' own sockets are
  not covered ([Servers on the network](GUEST_POLICY.md#servers-on-the-network)).
- **The terminal page from the guest.** In developer mode, with **Terminal
  Page from the Guest** on, the page that draws the terminal comes from a
  folder any Linux program can change. That page sees all terminal output
  and can type into the shell ([Developer mode](DEVELOPER_MODE.md)).
- **Geolocation in web views.** WebKit offers apps no decision for
  `navigator.geolocation`. `termios web` and `termios preview` remove it with
  a script at document start in every frame unless location is allowed. A
  frame WebKit runs no script in can still reach it, and WebKit then asks
  with its own prompt ([termios web](guest-commands/web.md#termios-web)).

## Rootfs and package state

Most language and CLI results depend on the packaged distribution, repositories, and installed versions. Test scripts can install or update packages in place. A missing class, command, or shared library fails the workload. Check package contents before investigating the emulator.

Dated reports under `docs/legacy/reports/` record their original rootfs and tool versions where known. They should not be presented as the result of the current package set without rerunning the command.

## Performance evidence

Historical x86-versus-ARM64 measurements are retained under [`reports/benchmarks/historical/`](legacy/reports/benchmarks/historical/). They were collected on earlier source, host, and rootfs combinations. Use `make perf-bench` or `make test-arm64-node-bun-perf` for a current comparison and report the host, revision, rootfs, run count, and percentile method.

Executor statistics are diagnostic counters. They do not establish user-visible speed without elapsed-time and workload measurements. The [September load-dispatch pass](legacy/reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md) measured modest Linux compute gains against 2.1.2; shell startup remained noisy. Do not add percentages from separate optimisation passes or extrapolate them to iOS.

## AOT constraints

AOT (ahead-of-time translation) images require compatible emulator layouts and
matching guest modules. Package changes can reduce image use; old ABI images
are rejected. Images record `JIT_CODE_VERSION` and the ABI hash (`jit_abi()`);
version 16 added the retired-block check to native indirect-branch lookups. An image made by an
older ish is not loaded: start-up prints "AOT image of ... was made by an ish
with other conventions or layouts ... not used" and that code runs through
gadgets until the images are recorded again with the current build. Code without
a usable translation runs through gadgets. The image tables and native text
increase binary size and memory use. The [29 September prototype](legacy/reports/audits/AOT_ARTIFACT_KIT_2026-09-29.md)
measured about 12–13% improvement in shell/zlib workloads and a 15% Python
slowdown, with Python peak RSS rising from 18.3MiB to 54.1MiB.

Translations must match the app configuration and guest files on the target
device. A Linux or Mac build cannot supply configuration values for an iPhone
build. The separate AOT test app supports matching static translations, but
reference schemes retain the normal interpreter. Follow the
[Apple build instructions](NATIVE_AOT_IOS.md).

## Release tooling

Releases are built by the `Release` workflow and published from the `master` branch ([Releases](RELEASES.md)). The Fastlane lanes inherited from iSH were removed, and nothing uploads to TestFlight or the App Store.
