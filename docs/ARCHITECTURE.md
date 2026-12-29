# ARM64 runtime architecture

`ios-linuxkit` executes an AArch64 Linux guest with a userspace kernel and a threaded-code interpreter. The current Meson configuration accepts only `guest_arch=arm64` and `engine=asbestos`.

## Execution path

```text
AArch64 ELF program
        |
        v
userspace Linux kernel and syscall table
        |
        v
ARM64 decoder (`asbestos/guest-arm64/gen.c`)
        |
        v
gadget program: host function pointers plus inline operands
        |
        v
precompiled AArch64 gadgets (`gadgets-aarch64/*.S`)
        |
        v
Linux or Darwin host APIs
```

The decoder builds a `fiber_block` for each guest basic block. Its code array contains addresses of precompiled gadget functions and their operands. Each gadget performs part of a guest instruction and branches to the next gadget. In the default gadget engine, executable host instructions come from the built application. Translated programs are data arrays and need no executable allocation.

The optional native backend in `asbestos/guest-arm64/jit.c` compiles selected
gadget blocks into ARM64 instructions. A recording build uses separate Linux
RW/RX aliases. An AOT-only build links generated images and compiles out the
runtime emitter with `jit_emit=false`. Images match guest module bytes and the
recorded ABI; uncovered or rejected code uses gadgets. Native links participate
in block ownership and invalidation. Ordinary builds set `jit=false`.

Both engines use internal names such as `jit_saved_pc` and
`jit_crash_trampoline`. See [Linux AOT](NATIVE_AOT_BUILD_PLAN.md) for build modes
and [iOS AOT](NATIVE_AOT_IOS.md) for the unfinished app integration.

## Decoder and gadgets

| Path | Responsibility |
|---|---|
| `asbestos/guest-arm64/gen.c` | Decode AArch64 instructions and emit gadget words. |
| `asbestos/guest-arm64/gadgets-aarch64/entry.S` | Enter and leave gadget execution; crash trampoline. |
| `asbestos/guest-arm64/gadgets-aarch64/memory.S` | Loads, stores, TLB fast paths, and fault exits. |
| `asbestos/guest-arm64/gadgets-aarch64/control.S` | Branches and control flow. |
| `asbestos/guest-arm64/gadgets-aarch64/math.S` | Integer, floating-point, and AdvSIMD operations. |
| `asbestos/guest-arm64/gadgets-aarch64/crypto.S` | Implemented cryptographic instructions. |
| `asbestos/asbestos.c` | Block cache, chaining, invalidation, and executor diagnostics. |

Instruction coverage is incomplete. A decoder match and a native-looking gadget do not establish architectural correctness on their own, so each added instruction needs an executable guest fixture that includes the width, aliasing, alignment, flags, and exceptional cases that apply.

Floating-point conversion gadgets that depend on the guest control or status registers save the host thread's `FPCR` and `FPSR`, load `cpu_state`'s guest values, execute the native instruction, copy cumulative exceptions back to the guest `FPSR`, and then restore the host values. The current implementation applies this hand-off to `FCVTN`/`FCVTN2`, `FCVTL`/`FCVTL2`, and `FCVTXN`/`FCVTXN2`. [`tests/arm64/fp/`](../tests/arm64/fp/) checks rounding, exception flags, vector halves, source/destination aliasing, and decoder masks.

## Address space and memory

`kernel/memory.h` defines a four-level page table with 512 entries per level and 4 KiB pages, which gives a 48-bit guest address space. Default stacks and ordinary anonymous mappings stay below 4 GiB for shorter, hotter page-table paths; explicit high mappings and lazy `MAP_NORESERVE` reservations can use the wider range.

Large lazy reservations record ranges and permissions without allocating every page-table entry. Guest faults materialise pages when required.

An ordinary private anonymous mapping of 512 pages or more (2 MiB) gets its host memory at once and its page-table entries later: until a page is looked up, its run of pages is one record (`struct mem_deferred`). `mem_pt` turns the part of the run in one table into entries when a page there is first needed, so an 8 MiB thread stack or a 64 MiB `malloc` arena costs what is used of it. Unmapping, protecting, and forking such a run handle the record as a whole. Code that only looks for written pages or files uses `mem_pt_present`, which sees existing entries and leaves the rest alone.

The taken parts of the address space are also kept as sorted runs (`extents`), which the search for a free place reads instead of the page table.

The address space has one lock (`mem->lock`). Each thread holds it for reading while it runs guest code, up to 1,024 block transitions at a time, and a change that takes something away (`munmap`, `mprotect`, `MAP_FIXED`, a copy-on-write copy) holds it for writing, so it waits until every other thread is out of guest code. An `mmap` of private zeros in a free place takes nothing away: it holds the lock for reading, plus `map_lock`, and stops nobody. Waiting writers form a queue, of which only the first tries for the lock. A thread between two quanta lets as many writers pass as were waiting when it came, for at most about a millisecond.

Mapping changes increment a generation. A TLB remembers the generation its entries are right for, and a lookup with an older one goes to the slow path, which drops the entries of the pages that changed since. The last 32 changes are kept with their page ranges; a TLB further behind, or a change to more than 1,024 pages, drops all entries. New pages where nothing was mapped need no new generation, since no thread can have cached anything about them.

`emu/tlb.h` defines an 8,192-entry TLB and a 4,096-entry persistent block cache. Stores made through gadgets and the C memory helpers mark their page dirty, and the dispatcher drops that page's blocks after the block that wrote it. Stores made by natively translated code do not mark their page. Writes by the kernel on the guest's behalf, and an instruction-cache flush (`ic ivau`, as `__builtin___clear_cache` issues), invalidate the page at once. Page invalidation discards stale blocks before later execution, which is required for guest self-modifying code. Code that changes instructions without an instruction-cache flush, which arm64 hardware requires as well, is not supported: an indirect branch from natively translated code can still enter the old translation of a page written by gadgets.

Invalidation retires a block: it is unlinked from the lookup hash, every chained jump into or out of it is reset, and it is marked retired. Per-thread block and return caches are not wiped; each cached block is checked for retirement before it runs (in the C dispatcher, in the indirect-branch lookup inside the gadgets, and in native code).

Retired blocks stay allocated until a batch free. Once 2 MiB of them are waiting, each quantum end tries to take `jetsam_lock` for writing without waiting, which succeeds only at a moment when no thread of the address space runs guest code. Every thread then drops its pointers to the freed blocks on its next entry. The 2 MiB figure is when a free is tried, not a bound. Measured with the profile build on the Linux arm64 runners (`jetsam_peak_backlog_bytes`, `jetsam_peak_bytes`): the most bytes still waiting after a failed attempt were 4.8 MiB with four Bun worker threads, 3.3 MiB with four Node worker threads, and 2.4 MiB for Bun's JIT, and with the native backend in PIC mode 11.7 MiB; since pages are marked dirty only by writes, no attempt failed in these workloads. One invalidation can retire more at once, for example a munmap of a JIT region (up to 52 MiB of blocks in the Bun worker run); those blocks were live a moment before and are freed at the next quantum end.

A block-cache miss reads the lookup hash without the translation lock and takes the lock only to translate. Without the lock, a written page is checked against two hashed tables of block counts. When both counts are non-zero because of other pages, the thread takes the lock. If it finds no block of that page, it remembers the page until a block is inserted into the page's group, so a hot data page that shares both counts with code does not take the lock again on every write. The rules are in `asbestos/asbestos.h`.

## Fault recovery

A host `SIGSEGV` or `SIGBUS` can occur inside a memory gadget when a guest access needs copy-on-write, stack growth, or page materialisation. It can also occur when the page belongs to a shared file mapping with no host memory under it: a page past the file's end, or of a file truncated while mapped. Faultable operations save their guest instruction address in `fiber_frame::jit_saved_pc`. The shared core in `platform/native_fault.c` reads the OS context through `platform/host_context_aarch64.h` and redirects execution to `jit_crash_trampoline`, only for a PC inside the gadget section (`GADGET_TEXT`), where `x1` is the frame. That check uses the PC and comes before any thread-local is read. The dispatch loop resolves the guest fault and retries the saved instruction.

A page that still has no host memory gives the guest `SIGBUS` (`BUS_ADRERR`) at the faulting address, with the saved address as its PC, so a handler that extends the file and returns resumes at the faulting instruction. The command-line adapter in `main.c` and the app adapter in `platform/native_fault_app.c`, which the app installs at boot in every build, both recover these faults.

Three other kinds of fault are recovered first, at no cost on the fast path:

- kernel copies to and from guest memory (`user_read`, `user_write`, futex words), through a per-thread recovery point armed around each copy;
- the translator's instruction fetch and the kernel's probes (`ish_fetch_u32`), one load whose PC the handler recognises;
- the guest accesses of the C memory helpers that gadgets call: atomics, compare-and-swap, exclusive pairs, structure loads and stores, accesses across a page, and `DC ZVA`. These go through small assembly accessors (`emu/tlb_access.S`). Each instruction that touches guest memory is listed in a fix-up table, and a fault there makes the accessor return failure, which the helper reports as the guest fault. Atomics use the LSE instructions when the host has them and exclusive pairs otherwise; `ISH_HOST_ATOMICS=llsc` selects exclusive pairs for tests.

A store made of several accesses (across a page, a register pair, a vector structure) that faults on a later part leaves the earlier part written, as the architecture allows and as Linux on hardware shows. The exclusive monitor is cleared when the fault reaches the guest as a signal. The handlers take no lock and allocate nothing; with the native backend (`ISH_JIT`), `jit_crash_recover` still reads the thread's active frame for a PC outside gadget code.

The precise saved address prevents earlier instructions in the same block from executing twice. Normal-register unsigned-immediate `LDR X` saves that address inside `load64_imm_fast`, consuming `[operands][guest PC]` together instead of dispatching a separate PC-save gadget. The LDR+CBZ/CBNZ fusion of that load already saves the LDR PC internally; other memory forms retain their existing saves. Operand-stream producers and consumers must change together.

A separate broad synthetic read-fault fallback is compiled only with `ENABLE_ARM64_READ_FAULT_RECOVERY` and is disabled in ordinary builds. This does **not** disable all compatibility recovery: `kernel/calls.c` still demand-maps readable zeros for an unmapped read page with a mapped neighbour within 16 pages, and retains targeted V8 recovery paths. These can suppress guest faults that native Linux would deliver. See [limitations](LIMITATIONS.md#memory-and-code-protection) and the [load-PC evidence](legacy/reports/benchmarks/ARM_LINUX_LOAD_PC_2026-09-05.md).

Native memory operations record the exact host/guest PC, address, and direction
at each faultable access after canonicalising guest state. Recovery accepts a
matching active checkpoint, disarms it, and retries the guest instruction.
Unmatched native faults stop execution. The ABI hash includes checkpoint/frame
offsets, entry and pinning conventions, TLB/context layout, and table sizes;
incompatible images are rejected. Actual Linux restart tests and limits are in
the [host report](legacy/reports/audits/AOT_ALPINE_HOST_2026-09-29.md) and
[shared-recovery report](legacy/reports/audits/SHARED_NATIVE_RECOVERY_2026-10-02.md).

Native builds expose read-only `jit_layout_read` and `/proc/ish/jit-layout`.
Both report compiled layouts without initialising the backend or mapping code.
Convention fields are usable only with `ready=1`, after normal initialisation
has selected them. A bootstrap without an image can stay not ready. These
diagnostics neither relabel recordings nor establish an Apple target contract.

## Userspace kernel

The `kernel/` and `fs/` trees implement Linux-facing process, memory, signal, file, socket, and polling interfaces in user space. `kernel/arch/arm64/calls.c` maps AArch64 syscall numbers to those implementations. Unimplemented calls return the configured stub result, usually `ENOSYS`.

The principal filesystem choices are:

- **realfs**, which exposes a host directory directly;
- **fakefs**, which stores Linux metadata in SQLite while keeping file contents under a host directory;
- in-memory and synthetic filesystems for `/tmp`, `/proc`, devices, and pseudo-terminals.

This userspace compatibility layer reproduces enough Linux behaviour for the tested userland. Kernel modules, namespaces, cgroups, and device passthrough are unavailable.

## Host boundaries

`platform/platform.h` separates common code from Linux and Darwin implementations for host statistics, random data, paths, thread names, and memory-pressure hooks. `platform/host_context_aarch64.h` handles the incompatible Darwin and Linux AArch64 `ucontext_t` layouts used by fault recovery.

Some host differences remain at their call sites:

- native offload in `kernel/native_offload.c` has platform-specific execution paths;
- sockets and polling map Linux guest behaviour to different host facilities;
  opt-in [route-netlink snapshots](NETLINK_TAILSCALE.md) report host interfaces
  without supporting guest route changes or network-change notifications;
- synchronisation uses host-specific timed-wait and lock operations.

## Native offload

[Offload contracts](NATIVE_OFFLOAD.md) separate the existing legacy handler and
macOS spawn paths from the startup-only cooperative API. Cooperative execution
uses raw guest argv, retained VFS state, and a guest-thread-owned cancellation
context; it refuses sibling/exiting guest groups. Its stdio support covers only
connected TCP, with per-call nonblocking operations and work/retry limits.
No production cooperative handler is registered. The bounded local-copy example
is test-only; disk operations have no universal latency guarantee. Legacy host
CWD/path translation and blocking forwarders retain their existing behaviour.

## Guest compatibility settings

`kernel/exec.c` supplies defaults when the guest environment does not already define them:

```text
GODEBUG=asyncpreemptoff=1
GOMAXPROCS=2
JSC_numberOfGCMarkers=1
JSC_useConcurrentGC=0
```

The Go settings avoid asynchronous pre-emption paths whose interrupted guest PC cannot always be represented precisely. The JavaScriptCore settings avoid multi-marker suspension and concurrent-GC hangs. All four trade concurrency for reliable execution and are part of the current compatibility contract.

The initial process path in `xX_main_Xx.h` adds `--jitless`, `--no-lazy`, `--no-expose-wasm`, and a 512 MiB old-space limit when it launches Node directly. Later Node `execve` calls add `--jitless`, `--no-lazy`, and the same old-space limit in `kernel/exec.c`; optional rootfs polyfills handle selected WebAssembly-dependent packages.

## iOS application boundary

The `iSH-ARM64` target links the userspace kernel and emulator libraries into an iOS application. Its build downloads the AArch64 Alpine rootfs declared by `app/GuestARM64.xcconfig`. `app/download-root.sh` verifies the pinned SHA-256 and AArch64 BusyBox before atomically replacing the bundled archive.

Host integration includes fakefs bind mounts through `fakefs_bind_mount()` and optional legacy native command handlers through `native_offload_add_handler()`.
The cooperative API has a separate ownership/VFS contract and is not enabled by
the supplied schemes. These interfaces run inside the app's iOS sandbox and inherit its trust boundary.
