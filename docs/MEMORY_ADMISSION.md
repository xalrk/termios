# Portable memory admission and platform adapters

Memory admission is experimental and off by default. It is bounded admission for
selected guest anonymous allocation paths, **not** an RSS ceiling, OOM guarantee,
or iOS jetsam protection. Logical anonymous-page accounting remains enabled as
before; no-JIT defaults, AOT exact-image identity, fallback, and recovery are
unchanged.

## Shared contracts

- `anon_page_count` counts charged anonymous 4KiB guest pages (`P_CHARGED`
  page-table entries): private pages once written, shared ones once mapped
  (whatever their protection) or, in a lazy reservation, once committed. Untouched mappings and lazy address reservations do not count.
  Fork duplicates the charges of written pages; CoW replaces a charged
  mapping rather than charging it twice. See
  [when anonymous pages are charged](#when-anonymous-pages-are-charged).
- Host allocation cost is separately rounded to `real_page_size`. Anonymous
  maps, materialised lazy/stack pages, CoW/ptrace copies, and anonymous protection
  upgrades acquire a caller-owned ticket **before** allocation/protection.
- A ticket is single-owner, zero-initialised, and finished exactly once. Its logical
  charge and pending bytes survive until installation or failure cleanup.
  Successful cleanup of a failed allocation refunds both; success transfers host
  debt to the shared backing. If rollback `munmap` fails, logical pages are
  refunded but the surviving allocation's debt is quarantined for the process
  lifetime. Fresh samples and mode toggles cannot erase that orphan debt.
- A fresh sample cannot prove an untouched `mmap` is resident. Unlike the old
  prototype, there is **no automatic sample-based settlement**. Debt remains on
  `struct data` through partial unmaps and fork sharing, and is released only
  after successful final host `munmap`. Protection downgrade does not release
  backing or debt.
- The first protection upgrade reserves the entire host-rounded anonymous
  allocation maximum. An atomic backing claim serialises reservation,
  `mprotect`, commit, and failure rollback across address spaces; subsequent
  aliases do not duplicate this backing debt. Logical alias charges remain
  independent. This reservation is deliberately conservative: a small upgrade inside a
  large PROT_NONE allocation can be refused against the full backing maximum.
- Under the memory write lock, protection/reservation mutations publish once
  per operation, including completed prefixes before a later failure. No-op
  operations do not publish. TLB invalidation and partial-failure semantics
  remain mandatory; see the [optimisation evidence](legacy/reports/audits/AOT_RSS_OPTIM_2026-11-16.md).
- Existing resident backing may be counted both by headroom and retained debt.
  Admission knowingly refuses earlier as a result; optimising settlement requires residency or
  equivalent evidence, not merely a newer `memory.current` reading.
- Mode changes invalidate samples and refuse outstanding transactions; they do
  not erase debt attached to live backing. Disabled-mode tickets acquire no new
  pressure debt, but retain ordinary logical-cap behaviour. Disabled tickets
  avoid the global policy mutex and pin disabled mode using an atomic count;
  mode changes CAS the idle state, closing the acquisition/enable race.
- Each capture has an internal monotonic start timestamp and nonwrapping
  generation. Only the latest capture may publish, once, within two seconds.
  Invalid or absent samples refuse new positive-byte admission. An obsolete
  failed feed cannot invalidate a newer capture. Admission I/O never runs under
  a guest memory lock.
- Samples publish headroom, a matching limiting-source allowance, and critical
  pressure as one locked value. Available must not exceed allowance. Admission
  brakes below 10% and recovers at 15%; critical pressure forces braking. These
  are experimental policy values, not cross-platform safety guarantees.
- `pt_set_flags` admits host backing bytes when an anonymous page gains access
  (it charges no logical page), refunds failed host protection, and publishes each successful page before a later failure can return. It
  preserves current metadata, CoW, ptrace, stack, and signal revalidation.

The policy does not cover every host allocation: page-table nodes, executable
AOT/JIT mappings, the page cache of file-backed memory, runtime/host libraries,
and unrelated process allocations are outside its admission scope. Written
pages of private file mappings are covered (see below). Existing `pt_map` callers
and fork accounting retain their contracts. No reservation prevents siblings or
the host from consuming headroom after a sample.

## When anonymous pages are charged

`ANON_MMAP_LIMIT_PAGES` (4 GiB of 4 KiB pages) bounds the anonymous pages the
guest has written, across all processes. A private anonymous page is charged
on its first write, whatever mapped it: `mmap`, `brk`, `mremap`, a grown
stack, or a lazy `MAP_NORESERVE` reservation. Reading a page that was never
written returns zeros and charges nothing, as Linux maps its shared zero page
for such reads. Runtimes that reserve large address ranges and use little of
them (JavaScriptCore's gigacage and heaps, Go's arenas) therefore count only
what they write. `/proc/meminfo` reports the counter as `AnonPages`, and
`MemFree` is `MemTotal` minus it.

Private file mappings follow the same rule. The host maps the file
privately, so reading costs only page cache, but the first write to a page
makes the host copy it into anonymous memory. That write charges the page
(`P_PRIVATE_COPY` marks such pages), as does the first write to the
anonymous backing a file mapping gets past the end of the file. Libraries,
which the dynamic linker maps privately, are charged only for the pages the
linker relocates. A mapping of a large sparse file, written page by page,
therefore stops at the cap with `SIGBUS` like anonymous memory.

Admission debt for a written page of a private file mapping stays on the
mapping's backing until the whole backing is unmapped. The debt is counted per
guest page rounded up to a host page, so on a 16 KiB host it is conservative by
up to four times. Under memory braking such a first
write can therefore be refused: a program then gets `SIGBUS` at its first
store to a page of a library's `.data` or `.got`, or of its own, where it
used to run.

A `memfd_create` file is a tmpfs file. Each page is charged when it is first
written, by `write(2)` or through a shared mapping. The whole length of a mapping
is not charged, so a large sparse memfd mapping costs only what is written into
it. The pages stay charged until the file's last descriptor and mapping
go, also when the file is made shorter.

| Operation | Effect on the counter |
|---|---|
| `mmap` private anonymous, any protection, with or without `MAP_NORESERVE` | none |
| `mmap` `MAP_SHARED \| MAP_ANONYMOUS`, any protection | every page at once (Linux accounts shared memory when it is created; any alias, such as a forked child after an `mprotect`, may write it) |
| fault in a `MAP_SHARED \| MAP_NORESERVE` reservation | +1: that page alone is committed and charged |
| first write to an uncharged page (store, system call, `ptrace`, CoW copy) | +1 |
| `mprotect`, either direction | none: a written page keeps its contents and its charge |
| `munmap`, `MAP_FIXED` replacement, `brk` shrink, `mremap` shrink | -1 per charged page removed (a `MAP_FIXED` that fails leaves the old mapping) |
| `mremap` move | charges move with the contents |
| `madvise(MADV_DONTNEED)` | written private pages become zero and are uncharged; shared pages keep their contents and charge, as on Linux |
| `madvise(MADV_FREE)` | none (pages stay until reclaimed, as on Linux before memory pressure) |
| `mmap` of a file with `MAP_PRIVATE` (also by `exec` and the dynamic linker), any protection | none |
| first write to a page of a private file mapping, or to the anonymous backing past the end of a mapped file | +1, and the page's host bytes go through memory admission (the host makes a private copy of the page) |
| reading a page of a private file mapping | none |
| `fork` | +1 per charged page; reservations and unwritten pages are inherited without a charge |
| `exec`, exit | all charges of the old address space are released |

Two refusals keep the cap meaningful:

- **At map time**, a single private writable request larger than the whole
  cap fails with `ENOMEM` (`mmap` without `MAP_NORESERVE`, `brk`, growing
  `mremap`). Linux's default heuristic overcommit (`vm.overcommit_memory=0`)
  refuses exactly such requests, larger than RAM plus swap, and exempts
  `MAP_NORESERVE`. A shared anonymous mapping fails with `ENOMEM` when its
  pages do not fit.
- **At the first write**, a page that does not fit makes the write fault with
  `SIGBUS` (`si_code` `BUS_ADRERR`, `si_addr` the written address). Linux
  delivers `SIGBUS` when a fault cannot be backed (`VM_FAULT_SIGBUS`, as for
  shared memory or hugetlb pages); for private memory it runs the OOM killer
  instead, which ends a process with an uncatchable `SIGKILL`. `SIGBUS` keeps
  the outcome of Linux (a program that does not handle it ends, and its
  parent sees the signal) while a handler can still report the cause. If the
  program blocks or ignores `SIGBUS`, it is unblocked and reset to its default
  action first, as Linux's `force_sig_fault()` does, so the store cannot repeat
  for ever. A fault in a lazy reservation that gets no host backing at all is
  reported the same way. A system call that writes to such a page returns
  `EFAULT`. Two threads first-writing the same page with one page left both
  succeed: the one that loses the reservation sees the page already charged.

A `MAP_FIXED | MAP_SHARED | MAP_ANONYMOUS` mapping placed over charged pages
can fail with `ENOMEM` close to the cap, although it gives back as many pages
as it takes. Its pages are reserved before the old mapping is removed (so that
a failure leaves the old mapping in place), and until then the old pages stay
charged. The same request succeeds after a `munmap` of the range.

When the counter frees up again, later writes succeed. Opt-in pressure
admission still covers host backing: it admits the bytes of an accessible
anonymous mapping when it is mapped, and of a `PROT_NONE` one when it first
becomes accessible.

A fault inside a lazy reservation commits the faulting page together with its
unmapped neighbours in the same 64 KiB-aligned window (16 pages,
`LAZY_COMMIT_PAGES`), never past the end of the reservation, so never into a
neighbour with another protection. Linux maps the same window around a file
page fault (`fault_around_bytes`). The extra pages are zero, cost no host
memory until written, and are charged only by their own first write; the
commit publishes no TLB invalidation, because no thread can hold a
translation for a page that had none. A shared reservation commits only the
faulting page, since shared pages are charged when they get backing.

Host protection of anonymous backing never becomes narrower than any guest
page on it needs: when a guest page gains access, its whole host page becomes
read-write, and the guest page flags and TLB enforce the guest protection. A
16 KiB host page (iOS) backs four guest pages, so making one of them readable
must not take write access from a written neighbour.

A `PROT_NONE` mapping of 2 MiB or more is backed by host address space only if
the host has 32 MiB more to spare beside it (`RESERVATION_SPARE`). Otherwise it
becomes a lazy reservation, so that reservations alone never take the address
space that pages in use need.

When guest pages are unmapped but their backing survives (the rest of a
window or mapping is still mapped), the host pages that no guest page uses any
more are released (`MADV_DONTNEED`, `MADV_FREE_REUSABLE` on Darwin). A host
page counts as unused only when every guest page on it was a private,
non-CoW page removed by the same `munmap` (or `MAP_FIXED`, `brk`, `mremap`). On
a 16 KiB host, a page whose four guest pages go in different calls therefore
stays until the whole backing is unmapped. Pressure-admission debt of such a
backing is held until then too. `MADV_DONTNEED` zeroes written pages in place and does not
release host memory.

## tmpfs pages

A tmpfs (`mount -t tmpfs`) keeps file data and metadata in host memory, so
its pages count against the same cap as anonymous pages
(`ANON_MMAP_LIMIT_PAGES`), go through the same admission policy
(`ish_memory_reserve_ticket`, when it is on), and show in `/proc/meminfo` as
`Shmem` (and no longer as `AnonPages`); `MemFree` drops for both. All tmpfs
mounts together stay within one budget, half of the smaller of RAM and the
cap (2 GiB with the default cap).

| Operation | Effect |
|---|---|
| `write`/`pwrite` to a page that holds no data yet | +1 for that page, and +1 for each index node it needs (a node indexes 512 pages; a page far from every other needs about three) |
| growing a file (`ftruncate`, `truncate`, a write past a hole) | none: a hole reads as zeros and allocates nothing |
| shrinking a file | -1 per page past the new end, and per index node left with nothing to index |
| an inode, a name (also a hard link), a symbolic link's target, the remembered name of an unlinked open file | their bytes, charged in whole pages for the mount |
| the last name and the last descriptor or mapping of a file gone | all of its pages and metadata released |
| `umount` | everything released |
| first `mmap` of a file | the file moves to a host shared-memory file in the process's temporary directory (`TMPDIR`), removed at once. From then on every page of the host file is charged, holes included, since stores through a mapping go straight into it and are not seen: making it a mapped file charges its size, and a mapping, `ftruncate`, or `write` that makes the host file longer charges the growth first and fails with `ENOSPC` or `ENOMEM` when it does not fit. A map larger than the file (LMDB's map over a small file) therefore works as long as its length fits the mount and the budget |

A write that needs a page past the mount's `size` fails with `ENOSPC`, and
one that needs a page past the shared budget or the cap fails with `ENOMEM`,
as Linux's tmpfs answers when its own limit or the memory accounting
refuses. A write that got some bytes in returns that short count. Creating a
name past `nr_inodes` fails with `ENOSPC`; each hard link counts, as on Linux.

The host file of a mapped tmpfs file never gets shorter: a host access past
the end of a host file would raise `SIGBUS` in the emulator itself, also from
a system call that copies into a mapped buffer. When the file shrinks, its
bytes past the new end read as zeros through a mapping (Linux sends `SIGBUS`
for a page wholly past the end), the host gets their storage back, and if
the file grows again that range reads as zeros. A mapping that reaches past
the end of the file has host pages (zeros) under it for the same reason.

The default `size` is the shared budget, and `nr_inodes` half as many inodes
as it has 4 KiB pages. `size=0` and `nr_inodes=0`, unlimited on Linux, mean
these defaults here; larger values are lowered to them, since no mount could
use more; a percentage refers to the smaller of RAM and the cap.

## Linux adapter

`kernel/memory_pressure_linux.c` is a standalone synchronous sampler;
`memory_pressure_feed.c` bridges it to the shared policy. The sampler resolves
unified membership against cgroup2 mount roots, walks **every visible ancestor**,
and subtracts each ancestor's own `memory.current` from its own finite
`memory.max`/`memory.high`. `high` is a proactive reclaim boundary, not an OOM
limit. The tightest observed bound competes with host `MemAvailable`.

Two bounded observations recheck membership, mount text, cgroup identity, and
limits. Publication is coherent, not an atomic kernel snapshot; ABA changes,
hidden ancestors, and later consumption cannot be excluded. A safety reserve is
subtracted; relevant host/ancestor PSI can force braking. Missing, ambiguous,
malformed, or truncated controls, overflow, changed limits, traversal/symlinks,
and stale/backward timestamps fail closed. Root controller-file absence is accepted
only under the sampler's explicitly checked root exception. Synchronous kernel
reads cannot guarantee a hard I/O deadline.

Opt in from the CLI, on Linux only:

```sh
ISH_MEMORY_PRESSURE=1 ./build-arm64-linux/ish -f DISPOSABLE_ROOTFS /bin/true
```

Unset/`0` starts no sampler and enables no policy. Other values fail startup.
The opt-in worker samples every 250ms with a 64MiB reserve; defaults treat PSI
`some avg10 >= 1%` or `full avg10 >= 0.1%` as critical. Failures invalidate the
sample until a later successful refresh. A stale sample stops admission even if
sampling I/O stalls. The worker lives for the CLI process; the optional stop API
joins it for embedders/tests. No app lifecycle hook or Apple worker is installed.

Use disposable delegated cgroups for tests. Never impose limits on
the host's own services or shared ancestors; never change global swap, overcommit, governors, or caches.

## Darwin/iOS adapter contract — implementation deferred

Keep the same ticket/sample engine and guest accounting. A future supported
adapter must obtain native process-footprint and pressure information, identify
what its allowance means, reserve platform-specific safety headroom, use the
same monotonic capture/freshness contract, and map pressure notifications into
critical/brake/recovery state. Footprint is not interchangeable with virtual
allocation, host free pages, or a guaranteed per-process limit.

If a trustworthy allowance/headroom pair is unavailable, leave the feature
explicitly unsupported/disabled; do not invent a budget or silently substitute
Linux thresholds. Sampling/notification lifecycle, foreground/background
transitions, and shutdown must be tested with the actual app. No unsupported API,
entitlement, or `os_proc_available_memory` availability is assumed here. Linux
fixture success proves the shared mechanism, not Darwin measurements, jetsam
avoidance, host protections, signing, or device stability.

## Geometry and other reusable mechanisms

`memory_cluster.h` preserves a pure, bounded selection contract: at most one
2/4-page host span, one owner, compatible permissions, unmapped pages, range and
overflow checks, write-lock revalidation, and single-page allocation fallback.
It is **not connected to current fault allocation paths**. Synthetic 16KiB
selection tests are not real 16KiB allocation/performance evidence. This host's
4096-byte pages select one page. The lazy-reservation fault path commits
16-page windows on its own (see above) and does not use this selection.

Profiling/matching, instruction-count guards, semantic/restart tests, and frozen
workload oracles can be shared. Host emitters, ELF/Mach-O packaging, signing, and
recording layout compatibility still require platform-specific checks. No fusion
is imported without a complete gadget/emitter/guard set and measured benefit.

Cancellation tokens, signal eligibility, and cleanup ownership are already
mainlined. Reuse current guest-VFS/context/TCP APIs rather than the prototype's
obsolete raw-fd offload ABI. Linux adapter tests cover actual cancellation and
handler ownership; Apple lifecycle integration remains separate.

## Reproducible gates

```sh
make test-arm64-memory-policy NINJA='ninja -j2'
make test-arm64-memory-pressure
make test-arm64-memory-pressure-cgroup NINJA='ninja -j2'
make test-arm64-heldout-contract
BUILD_DIR="$PWD/build-arm64-linux" bash tests/arm64/upstream/run-offload-io.sh
```

See [Linux held-out qualification](legacy/reports/audits/HELDOUT_LINUX_2026-11-15.md)
and [Linux admission receipt](legacy/reports/audits/MEMORY_ADMISSION_LINUX_2026-11-15.md)
for exact evidence and its limitations.
