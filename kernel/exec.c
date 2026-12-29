#include "kernel/signal.h"
#include "task.h"
#define _GNU_SOURCE
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "misc.h"
#include "kernel/calls.h"
#include "kernel/futex.h"
#include "kernel/random.h"
#include "kernel/errno.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "kernel/elf.h"
#include "kernel/vdso.h"
#include "kernel/mm.h"
#include "kernel/native_offload.h"

// The least room Linux gives argv and envp together, and the most it gives
// one string of them (MAX_ARG_STRLEN).
#define ARGV_MAX (32 * PAGE_SIZE)
#define ARG_STRLEN_MAX (32 * PAGE_SIZE)
// Room past the guest's strings for the arguments and variables exec adds.
#define ARGS_INJECT_ROOM PAGE_SIZE

typedef struct elf_header64 exec_elf_header;
typedef struct prg_header64 exec_prg_header;

struct exec_args {
    // number of arguments
    size_t count;
    // series of count null-terminated strings, plus an extra null for good measure
    const char *args;
};

// Linux's room for the strings and pointers of argv and envp together: a
// quarter of the stack limit, at most three quarters of 8 MiB, at least
// ARGV_MAX (2 MiB with the default 8 MiB stack; xargs and find -exec size
// their command lines from it).
static size_t exec_args_limit(void) {
    uint64_t stack = current->group->limits[RLIMIT_STACK_].cur;
    size_t limit = 6 << 20;
    if (stack / 4 < limit)
        limit = stack / 4;
    if (limit < ARGV_MAX)
        limit = ARGV_MAX;
    return limit;
}

static inline addr_t align_stack(addr_t sp);
static int user_clear(addr_t start, dword_t len);
static addr_t put_pointers(addr_t p, addr_t strings, struct exec_args args);
static inline addr_t copy_string(addr_t sp, const char *string);
static inline addr_t args_copy(addr_t sp, struct exec_args args);
static size_t args_size(struct exec_args args);

// Reads the executable at off without moving its file position: an execveat
// by descriptor (fexecve) shares it with the caller, and with the new
// program when it is not close-on-exec.
static ssize_t exec_pread(struct fd *fd, void *buf, size_t size, off_t_ off) {
    if (fd->ops->pread != NULL)
        return fd->ops->pread(fd, buf, size, off);
    off_t_ saved = fd->ops->lseek(fd, 0, SEEK_CUR);
    if (fd->ops->lseek(fd, off, SEEK_SET) < 0)
        return _EIO;
    ssize_t n = fd->ops->read(fd, buf, size);
    if (saved >= 0)
        fd->ops->lseek(fd, saved, SEEK_SET);
    return n;
}

// Whether the current task may run this file, also as the interpreter of a
// script or a program.
static int exec_check(struct fd *fd, struct statbuf *stat) {
    // A descriptor (execveat) may be a pipe, a socket or a directory: only
    // a regular file runs, as on Linux.
    if (fd->mount == NULL || fd->mount->fs->fstat == NULL)
        return _EACCES;
    int err = fd_stat_entry(fd, stat);
    if (err < 0)
        return err;
    if (!S_ISREG(stat->mode) || (fd_mount(fd)->flags & MS_NOEXEC_))
        return _EACCES;
    return access_check(stat, AC_X);
}

// Whether the user may run a program but not read it (mode 0711 or 4111). As
// on Linux, a process running it is then closed to its user (not_dumpable):
// the memory holds what the file does. Looked at once per execve, for the
// program and what runs it.
static __thread bool exec_unreadable;

static void exec_note_unreadable(struct statbuf *stat) {
    if (access_check(stat, AC_R) < 0)
        exec_unreadable = true;
}

// A process that has a tracer keeps it over an execve, and a tracer reads and
// changes the memory. So an unreadable program does not start under one that
// could not read the file either. pids_lock held.
static bool exec_tracer_kept_out(void) {
    return exec_unreadable && current->ptrace.traced && current->parent != NULL && current->parent->euid != 0;
}

static int read_header(struct fd *fd, exec_elf_header *header) {
    int err;
    if ((err = exec_pread(fd, header, sizeof(*header), 0)) != sizeof(*header)) {
        if (err < 0)
            return _EIO;
        return _ENOEXEC;
    }
    if (memcmp(&header->magic, ELF_MAGIC, sizeof(header->magic)) != 0
            || (header->type != ELF_EXECUTABLE && header->type != ELF_DYNAMIC)
            || header->bitness != ELF_CLASS
            || header->endian != ELF_LITTLEENDIAN
            || header->elfversion1 != 1
            || header->machine != ELF_MACHINE) {
        return _ENOEXEC;
    }
    return 0;
}

static int read_prg_headers(struct fd *fd, exec_elf_header header, exec_prg_header **ph_out) {
    ssize_t ph_size = sizeof(exec_prg_header) * header.phent_count;
    exec_prg_header *ph = malloc(ph_size);
    if (ph == NULL)
        return _ENOMEM;

    ssize_t n = exec_pread(fd, ph, ph_size, header.prghead_off);
    if (n != ph_size) {
        free(ph);
        return n < 0 ? _EIO : _ENOEXEC;
    }

    *ph_out = ph;
    return 0;
}

static int load_entry(exec_prg_header ph, addr_t bias, struct fd *fd) {
    int err;

    addr_t addr = ph.vaddr + bias;
    addr_t offset = ph.offset;
    addr_t memsize = ph.memsize;
    addr_t filesize = ph.filesize;

    int flags = P_READ;
    if (ph.flags & PH_W) flags |= P_WRITE;
    if (ph.flags & PH_X) flags |= P_EXEC;

    // A private file mapping: a written page is charged (P_PRIVATE_COPY).
    if ((err = fd->ops->mmap(fd, current->mem, PAGE(addr),
                    PAGE_ROUND_UP(filesize + PGOFFSET(addr)),
                    offset - PGOFFSET(addr), flags | P_PRIVATE_COPY, MMAP_PRIVATE)) < 0)
        return err;
    // TODO find a better place for these to avoid code duplication
    mem_pt(current->mem, PAGE(addr))->data->fd = fd_retain(fd);
    mem_pt(current->mem, PAGE(addr))->data->file_offset = offset - PGOFFSET(addr);

    if (memsize > filesize) {
        // put zeroes between addr + filesize and addr + memsize, call that bss
        dword_t bss_size = memsize - filesize;

        // first zero the tail from the end of the file mapping to the end
        // of the load entry or the end of the page, whichever comes first
        addr_t file_end = addr + filesize;
        dword_t tail_size = PAGE_SIZE - PGOFFSET(file_end);
        if (tail_size == PAGE_SIZE)
            // if you can calculate tail_size better and not have to do this please let me know
            tail_size = 0;

        if (tail_size != 0) {
            // Unlock and lock the mem because the user functions must be
            // called without locking mem.
            write_wrunlock(&current->mem->lock);
            user_clear(file_end, tail_size);
            write_wrlock(&current->mem->lock);
        }
        if (tail_size > bss_size)
            tail_size = bss_size;

        // then map the pages from after the file mapping up to and including the end of bss
        if (bss_size - tail_size != 0) {
            if ((err = pt_map_nothing(current->mem, PAGE_ROUND_UP(addr + filesize),
                    PAGE_ROUND_UP(bss_size - tail_size), flags)) < 0)
                return err;
        }
    }
    return 0;
}

static addr_t find_hole_for_elf(exec_elf_header *header, exec_prg_header *ph) {
    exec_prg_header *first = NULL, *last = NULL;
    for (int i = 0; i < header->phent_count; i++) {
        if (ph[i].type == PT_LOAD) {
            if (first == NULL)
                first = &ph[i];
            last = &ph[i];
        }
    }
    pages_t size = 0;
    if (first != NULL) {
        pages_t a = PAGE_ROUND_UP(last->vaddr + last->memsize);
        pages_t b = PAGE(first->vaddr);
        size = a - b;
    }
    return pt_find_hole(current->mem, size) << PAGE_BITS;
}

// The ids the program being started will have, for its auxiliary vector,
// set by do_execve_file before the program is loaded. secure (AT_SECURE)
// makes the C library ignore LD_PRELOAD, LD_LIBRARY_PATH and the like: set
// when the exec raises the effective ids (a setuid or setgid program) and
// for every exec_force_secure exec.
static __thread struct {
    uid_t_ uid, euid, gid, egid;
    bool secure;
} exec_ids;
__thread bool exec_force_secure;

static void exec_ids_set(uid_t_ euid, uid_t_ egid) {
    exec_ids.uid = current->uid;
    exec_ids.gid = current->gid;
    exec_ids.euid = euid;
    exec_ids.egid = egid;
    exec_ids.secure = exec_force_secure || euid != current->uid || egid != current->gid;
}

// Whether another task has this descriptor table. pids_lock held.
static bool files_shared(struct fdtable *files) {
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        struct task *task = pid_get_task(pid);
        if (task != NULL && task != current && task->files == files)
            return true;
    }
    return false;
}

int task_unshare(bool files, bool fs) {
    struct fdtable *old_files = NULL, *new_files = NULL;
    struct fs_info *old_fs = NULL, *new_fs = NULL;
    // The count also takes in readers holding the table for a moment (/proc):
    // a copy then keeps what is opened from here on out of their reach.
    if (files && current->files != NULL && current->files->refcount > 1) {
        new_files = fdtable_copy(current->files);
        if (IS_ERR(new_files))
            return PTR_ERR(new_files);
    }
    if (fs && current->fs != NULL && current->fs->refcount > 1) {
        new_fs = fs_info_copy(current->fs);
        if (new_fs == NULL) {
            if (new_files != NULL)
                fdtable_release(new_files);
            return _ENOMEM;
        }
    }
    // Others read a task's tables under pids_lock (/proc).
    lock(&pids_lock);
    bool keeps_locks = false;
    if (new_files != NULL) {
        old_files = current->files;
        current->files = new_files;
        keeps_locks = !files_shared(old_files);
    }
    if (new_fs != NULL) {
        old_fs = current->fs;
        current->fs = new_fs;
    }
    unlock(&pids_lock);
    // Record locks belong to the table. They stay with the tasks that go on
    // sharing it, as on Linux; when only a reader does, they are still ours.
    if (keeps_locks)
        fdtable_move_locks(old_files, new_files);
    if (old_files != NULL)
        fdtable_release(old_files);
    if (old_fs != NULL)
        fs_info_release(old_fs);
    return 0;
}

int exec_unshare_files_fs(bool fs_too) {
    return task_unshare(true, fs_too);
}

static int elf_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    int err = 0;

    // read the headers
    exec_elf_header header;
    if ((err = read_header(fd, &header)) < 0)
        return err;
    exec_prg_header *ph;
    if ((err = read_prg_headers(fd, header, &ph)) < 0)
        return err;

    // look for an interpreter
    char *interp_name = NULL;
    struct fd *interp_fd = NULL;
    bool replaced = false; // the old memory is gone
    bool interp_held = false; // fd_exec_begin
    exec_elf_header interp_header;
    exec_prg_header *interp_ph = NULL;
    for (unsigned i = 0; i < header.phent_count; i++) {
        if (ph[i].type != PT_INTERP)
            continue;
        if (interp_name) {
            // can't have two interpreters
            err = _EINVAL;
            goto out_free_interp;
        }

        if (ph[i].filesize == 0 || ph[i].filesize > MAX_PATH) {
            err = _ENAMETOOLONG;
            goto out_free_interp;
        }
        interp_name = malloc(ph[i].filesize + 1);
        err = _ENOMEM;
        if (interp_name == NULL)
            goto out_free_ph;

        // read the interpreter name out of the file
        err = _EIO;
        ssize_t interp_read = exec_pread(fd, interp_name, ph[i].filesize, ph[i].offset);
        if (interp_read < 0 || (uint64_t) interp_read != ph[i].filesize)
            goto out_free_interp;
        interp_name[ph[i].filesize] = '\0';

        // open interpreter and read headers
        interp_fd = generic_open_exec(AT_PWD, interp_name, 0);
        if (IS_ERR(interp_fd)) {
            err = PTR_ERR(interp_fd);
            goto out_free_interp;
        }
        struct statbuf interp_stat;
        if ((err = exec_check(interp_fd, &interp_stat)) < 0)
            goto out_free_interp;
        exec_note_unreadable(&interp_stat);
        if ((err = fd_exec_begin(interp_fd)) < 0)
            goto out_free_interp;
        interp_held = true;
        if ((err = read_header(interp_fd, &interp_header)) < 0) {
            if (err == _ENOEXEC) err = _ELIBBAD;
            goto out_free_interp;
        }
        if ((err = read_prg_headers(interp_fd, interp_header, &interp_ph)) < 0) {
            if (err == _ENOEXEC) err = _ELIBBAD;
            goto out_free_interp;
        }
    }

    lock(&pids_lock);
    err = exec_tracer_kept_out() ? _EACCES : 0;
    unlock(&pids_lock);
    if (err < 0)
        goto out_free_interp;

    // The other threads end first, as Linux's de_thread ends them at its
    // point of no return: one left running would find its program gone and
    // its close-on-exec descriptors closed.
    if ((err = exec_end_other_threads()) < 0)
        goto out_free_interp;
    if ((err = sighand_unshare()) < 0)
        goto out_free_interp;
    // As Linux does on every execve, the descriptor table becomes the
    // program's own (CLONE_FILES); a program that raises its ids also gets
    // its own root, working directory and umask (CLONE_FS), so a process of
    // the user that shared them cannot swap a descriptor or move the
    // working directory under it.
    if ((err = exec_unshare_files_fs(exec_ids.secure || exec_ids.euid != current->euid ||
                    exec_ids.egid != current->egid)) < 0)
        goto out_free_interp;

    // free the process's memory.
    // from this point on, if any error occurs the process will have to be
    // killed before it even starts. please don't be too sad about it, it's
    // just a process.
    //
    // general_lock protects current->mm. otherwise procfs might read the
    // pointer before it's released and then try to lock it after it's
    // released.
    struct mm *new_mm = mm_new();
    err = _ENOMEM;
    if (new_mm == NULL)
        goto out_free_interp;
    // A program that raises its ids, or that its user cannot read, is closed
    // to its user before its memory exists, not once it has the ids: who
    // opened it while it loads could change it. Who checks task_may_access
    // holds pids_lock and takes the address space with it.
    bool raises = exec_ids.secure || exec_ids.euid != current->euid || exec_ids.egid != current->egid;
    if (raises || exec_unreadable) {
        lock(&pids_lock);
        // One that attached since is found here; from now on none can.
        bool kept_out = exec_tracer_kept_out();
        if (!kept_out)
            current->group->not_dumpable = true;
        if (raises)
            current->pdeathsig = 0; // nor may its user have it signalled
        unlock(&pids_lock);
        if (kept_out) {
            mm_release(new_mm);
            err = _EACCES;
            goto out_free_interp;
        }
    }
    futex_exit_robust_list(); // while the old memory is there
    lock(&current->general_lock);
    struct mm *old_mm = current->mm;
    task_set_mm(current, new_mm);
    mm_release(old_mm);
    replaced = true;
    unlock(&current->general_lock);
    write_wrlock(&current->mem->lock);

    current->mm->exefile = fd_retain(fd);
    if (fd->inode != NULL)
        inode_executing_add(fd->inode, 1);

    addr_t load_addr = 0; // used for AX_PHDR
    bool load_addr_set = false;
    addr_t bias = 0; // offset for loading shared libraries as executables

    // Map loadable program segments.
    for (unsigned i = 0; i < header.phent_count; i++) {
        if (ph[i].type != PT_LOAD)
            continue;

        if (!load_addr_set && header.type == ELF_DYNAMIC) {
            // see giant comment in linux/fs/binfmt_elf.c, around line 950
            // ARM64: Always use dynamic placement to avoid conflicts with
            // V8's CodeRange hint at 0x574c0000.
            bias = find_hole_for_elf(&header, ph);
        }

        if ((err = load_entry(ph[i], bias, fd)) < 0)
            goto beyond_hope;

        // load_addr is used to get a value for AX_PHDR et al
        if (!load_addr_set) {
            load_addr = bias + ph[i].vaddr - ph[i].offset;
            load_addr_set = true;
        }

        // we have to know where the brk starts
        addr_t brk = bias + ph[i].vaddr + ph[i].memsize;
        if (brk > current->mm->start_brk)
            current->mm->start_brk = current->mm->brk = BYTES_ROUND_UP(brk);
    }

    addr_t entry = bias + header.entry_point;
    addr_t interp_base = 0;

    if (interp_name) {
        // Map the ELF interpreter segments.
        interp_base = find_hole_for_elf(&interp_header, interp_ph);
        for (int i = interp_header.phent_count - 1; i >= 0; i--) {
            if (interp_ph[i].type != PT_LOAD)
                continue;
            if ((err = load_entry(interp_ph[i], interp_base, interp_fd)) < 0)
                goto beyond_hope;
        }
        entry = interp_base + interp_header.entry_point;
    }


    // map vdso
    err = _ENOMEM;
    pages_t vdso_pages = sizeof(vdso_data) >> PAGE_BITS;
    // FIXME disgusting hack: musl's dynamic linker has a one-page hole, and
    // I'd rather not put the vdso in that hole. so find a two-page hole and
    // add one.
    page_t vdso_page = pt_find_hole(current->mem, vdso_pages + 1);
    if (vdso_page == BAD_PAGE)
        goto beyond_hope;
    vdso_page += 1;
    if ((err = vdso_map(current->mem, vdso_page)) < 0)
        goto beyond_hope;
    current->mm->vdso = vdso_page << PAGE_BITS;

    // map empty vvar pages alongside the VDSO
    err = _ENOMEM;
    page_t vvar_page = pt_find_hole(current->mem, VVAR_PAGES);
    if (vvar_page == BAD_PAGE)
        goto beyond_hope;
    if ((err = pt_map_nothing(current->mem, vvar_page, VVAR_PAGES, 0)) < 0)
        goto beyond_hope;
    mem_pt(current->mem, vvar_page)->data->name = "[vvar]";

    // STACK TIME!

    // ARM64: stack near top of 48-bit address space
    if ((err = pt_map_nothing(current->mem, STACK_INIT_PAGE, 1, P_READ | P_WRITE | P_GROWSDOWN)) < 0)
        goto beyond_hope;
    if ((err = pt_map_nothing(current->mem, STACK_TOP_PAGE, 1, P_READ)) < 0)
        goto beyond_hope;
    write_wrunlock(&current->mem->lock);
    addr_t sp = STACK_TOP_ADDR;
    // 64-bit Linux leaves 8 empty bytes at the bottom of the initial stack.
    sp -= sizeof(void *);

    err = _EFAULT;
    // first, copy stuff pointed to by argv/envp/auxv
    // filename, argc, argv
    // Note: lock is already released at this point
    addr_t file_addr = sp = copy_string(sp, file);
    if (sp == 0)
        goto out_free_interp;
    current->mm->env_end = sp;
    addr_t envp_addr = sp = args_copy(sp, envp);
    if (sp == 0)
        goto out_free_interp;
    current->mm->env_start = sp;
    current->mm->argv_end = sp;
    addr_t argv_addr = sp = args_copy(sp, argv);
    if (sp == 0)
        goto out_free_interp;
    current->mm->argv_start = sp;
    sp = align_stack(sp);

    addr_t platform_addr = sp = copy_string(sp, "aarch64");
    if (sp == 0)
        goto out_free_interp;
    // 16 random bytes so no system call is needed to seed a userspace RNG
    char random[16] = {};
    get_random(random, sizeof(random)); // if this fails, eh, no one's really using it
    addr_t random_addr = sp -= sizeof(random);
    if (user_put(sp, random))
        goto out_free_interp;

    // the way linux aligns the stack at this point is kinda funky
    // calculate how much space is needed for argv, envp, and auxv, subtract
    // that from sp, then align, then copy argv/envp/auxv from that down

    // declare elf aux now so we can know how big it is
    struct aux_ent aux[] = {
        // The internal VDSO supplies sigreturn trampolines, but it is not a
        // complete aarch64 Linux VDSO for userspace dynamic loaders to parse.
        {AX_SYSINFO_EHDR, 0},
        {AX_HWCAP, 0x003}, // FP|ASIMD only. Keep optional crypto/LSE features hidden until helper coverage is clean.
        {AX_PAGESZ, PAGE_SIZE},
        {AX_CLKTCK, 0x64},
        {AX_PHDR, load_addr + header.prghead_off},
        {AX_PHENT, sizeof(exec_prg_header)},
        {AX_PHNUM, header.phent_count},
        {AX_BASE, interp_base},
        {AX_FLAGS, 0},
        {AX_ENTRY, bias + header.entry_point},
        {AX_UID, exec_ids.uid},
        {AX_EUID, exec_ids.euid},
        {AX_GID, exec_ids.gid},
        {AX_EGID, exec_ids.egid},
        {AX_SECURE, exec_ids.secure},
        {AX_RANDOM, random_addr},
        {AX_HWCAP2, 0}, // suck that too
        {AX_EXECFN, file_addr},
        {AX_PLATFORM, platform_addr},
        {0, 0}
    };
    sp -= ((argv.count + 1) + (envp.count + 1) + 1) * ELF_PTR_SIZE;
    sp -= sizeof(aux);
    sp &=~ 0xf;

    // now copy down, start using p so sp is preserved
    addr_t p = sp;

    // argc
    {uint64_t argc64 = argv.count; if (user_put(p, argc64)) goto out_free_interp;}
    p += ELF_PTR_SIZE;

    p = put_pointers(p, argv_addr, argv);
    if (p != 0)
        p = put_pointers(p, envp_addr, envp);
    if (p == 0)
        goto out_free_interp;

    // copy auxv
    current->mm->auxv_start = p;
    if (user_put(p, aux))
        goto out_free_interp;
    p += sizeof(aux);
    current->mm->auxv_end = p;

    current->mm->stack_start = sp;
    current->cpu.sp = sp;
    current->cpu.pc = entry;
    // Zero all general-purpose registers
    memset(current->cpu.regs, 0, sizeof(current->cpu.regs));
    current->cpu.nzcv = 0;
    current->cpu.nf = 0;
    current->cpu.zf = 0;
    current->cpu.cf = 0;
    current->cpu.vf = 0;
    current->cpu.fpcr = 0;
    current->cpu.fpsr = 0;

    // Map V8 compressed pointer range as readable zeros.
    // V8's Zone allocator reuses memory without zeroing. Stale data containing
    // V8 compressed pointers (small integers like 0x9xxxx) can leak into real
    // pointer fields. Mapping these low pages with zeros means accidental
    // dereferences read zeros (NULL) instead of faulting with SIGSEGV.
    // This covers V8 cage offsets 0x80000-0x100000 which are common stale values.
    {
        const char *base_name = strrchr(file, '/');
        base_name = base_name ? base_name + 1 : file;
        if (strcmp(base_name, "node") == 0) {
            // Map zero pages at 0x0-0x100000 (first 1MB)
            // This catches both NULL dereferences and V8 compressed pointers
            page_t guard_start = 0; // page 0
            pages_t guard_pages = 0x100000 / PAGE_SIZE; // 256 pages = 1MB
            write_wrlock(&current->mem->lock);
            int map_err = pt_map_nothing(current->mem, guard_start, guard_pages, P_READ | P_WRITE);
            write_wrunlock(&current->mem->lock);
            (void)map_err; // guard pages are best-effort
        }
    }

    err = 0;
out_free_interp:
    if (err < 0 && replaced) {
        // There is no program to return the error to: the process ends by
        // SIGSEGV, which neither the old one's handler nor its mask keeps
        // off, as on Linux.
        lock(&current->sighand->lock);
        current->sighand->action[SIGSEGV_].handler = SIG_DFL_;
        unlock(&current->sighand->lock);
        force_signal(current, SIGSEGV_, SIGINFO_NIL);
    }
    if (interp_name != NULL)
        free(interp_name);
    if (interp_held)
        fd_exec_end(interp_fd);
    if (interp_fd != NULL && !IS_ERR(interp_fd))
        fd_close(interp_fd);
    if (interp_ph != NULL)
        free(interp_ph);
out_free_ph:
    free(ph);
    return err;

beyond_hope: // with the memory locked
    write_wrunlock(&current->mem->lock);
    goto out_free_interp;
}

static size_t args_size(struct exec_args args) {
    const char *args_end = args.args;
    for (size_t i = 0; i < args.count; i++) {
        args_end += strlen(args_end) + 1;
    }
    // don't forget the very last null terminator
    assert(args_end[0] == '\0');
    args_end++;
    return args_end - args.args;
}

static inline addr_t align_stack(addr_t sp) {
    return sp &~ (addr_t)0xf;
}

static inline addr_t copy_string(addr_t sp, const char *string) {
    size_t size = strlen(string) + 1;
    sp -= size;
    if (user_write(sp, string, size))
        return 0;
    return sp;
}

static inline addr_t args_copy(addr_t sp, struct exec_args args) {
    size_t size = args_size(args);
    sp -= size;
    if (user_write(sp, args.args, size))
        return 0;
    return sp;
}

// Writes the pointers to the strings, which are in the program's memory from
// strings on, and a null one after them, to p. Returns what follows, or 0.
static addr_t put_pointers(addr_t p, addr_t strings, struct exec_args args) {
    uint64_t pointers[64];
    size_t n = 0;
    const char *string = args.args;
    for (size_t i = 0; i <= args.count; i++) {
        pointers[n++] = i < args.count ? strings + (string - args.args) : 0;
        if (i < args.count)
            string += strlen(string) + 1;
        if (n == sizeof(pointers) / sizeof(pointers[0]) || i == args.count) {
            if (user_write(p, pointers, n * sizeof(pointers[0])))
                return 0;
            p += n * sizeof(pointers[0]);
            n = 0;
        }
    }
    return p;
}

// len is less than a page.
static int user_clear(addr_t start, dword_t len) {
    static const char zeros[PAGE_SIZE];
    return user_write(start, zeros, len);
}

static int format_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    int err = elf_exec(fd, file, argv, envp);
    if (err != _ENOEXEC)
        return err;
    // other formats would go here
    return _ENOEXEC;
}

// Set while an execveat runs a file found through a close-on-exec
// descriptor: its /dev/fd/N name is gone in the new program, so a script
// cannot be handed to its interpreter by it (Linux fails with ENOENT).
static __thread bool exec_path_inaccessible;

static int shebang_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    // read the first 128 bytes to get the shebang line out of
    char header[128];
    int size = exec_pread(fd, header, sizeof(header) - 1, 0);
    if (size < 0)
        return _EIO;
    header[size] = '\0';
    if (exec_path_inaccessible && size >= 2 && header[0] == '#' && header[1] == '!')
        return _ENOENT;

    // only look at the first line
    char *newline = strchr(header, '\n');
    if (newline == NULL)
        return _ENOEXEC;
    *newline = '\0';

    // format: #![spaces]interpreter[spaces]argument[spaces]
    char *p = header;
    if (p[0] != '#' || p[1] != '!')
        return _ENOEXEC;
    p += 2;
    while (*p == ' ')
        p++;
    if (*p == '\0')
        return _ENOEXEC;

    char *interpreter = p;
    while (*p != ' ' && *p != '\0')
        p++;
    if (*p != '\0') {
        *p++ = '\0';
        while (*p == ' ')
            p++;
    }

    char *argument = p;
    // Strip trailing spaces from the optional interpreter argument without
    // walking back into the interpreter string when no argument is present.
    char *end = argument + strlen(argument);
    while (end > argument && end[-1] == ' ')
        *--end = '\0';
    if (*argument == '\0')
        argument = NULL;

    struct exec_args argv_rest = {
        .count = argv.count - 1,
        .args = argv.args + strlen(argv.args) + 1,
    };
    size_t args_rest_size = args_size(argv_rest);
    size_t extra_args_size = strlen(interpreter) + 1 + strlen(file) + 1;
    if (argument)
        extra_args_size += strlen(argument) + 1;
    if (args_rest_size + extra_args_size >= exec_args_limit())
        return _E2BIG;

    char *new_argv_buf = malloc(args_rest_size + extra_args_size);
    if (new_argv_buf == NULL)
        return _ENOMEM;
    struct exec_args new_argv = {.args = new_argv_buf};
    size_t n = 0;
    strcpy(new_argv_buf, interpreter);
    new_argv.count++;
    n += strlen(interpreter) + 1;
    if (argument) {
        strcpy(new_argv_buf + n, argument);
        new_argv.count++;
        n += strlen(argument) + 1;
    }
    strcpy(new_argv_buf + n, file);
    n += strlen(file) + 1;
    new_argv.count++;
    memcpy(new_argv_buf + n, argv_rest.args, args_rest_size);
    new_argv.count += argv_rest.count;

    struct fd *interpreter_fd = generic_open_exec(AT_PWD, interpreter, 0);
    if (IS_ERR(interpreter_fd)) {
        free(new_argv_buf);
        return PTR_ERR(interpreter_fd);
    }
    struct statbuf stat;
    int err = exec_check(interpreter_fd, &stat);
    if (err == 0)
        err = fd_exec_begin(interpreter_fd);
    if (err == 0) {
        exec_note_unreadable(&stat);
        err = format_exec(interpreter_fd, interpreter, new_argv, envp);
        fd_exec_end(interpreter_fd);
    }
    free(new_argv_buf);
    fd_close(interpreter_fd);
    return err;
}

// file: the name the program is started by (AT_EXECFN, the script an
// interpreter is given, comm); fd: the file, with a reference the caller
// keeps.
static int do_execve_file(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    struct statbuf stat;
    int err = exec_check(fd, &stat);
    if (err < 0)
        return err;
    exec_unreadable = false;
    exec_note_unreadable(&stat);

    // setuid/setgid, unless prctl(PR_SET_NO_NEW_PRIVS) was set or the task
    // is traced (its tracer could change the raised program), and only for
    // a program, never for a script (as on Linux: the script could be
    // swapped between the check and the interpreter opening it). A mount with
    // nosuid raises no one: its files may be whatever a user says they are.
    bool raise = !current->no_new_privs && !current->ptrace.traced && !(fd_mount(fd)->flags & MS_NOSUID_);
    uid_t_ euid = raise && (stat.mode & S_ISUID) ? stat.uid : current->euid;
    uid_t_ egid = raise && (stat.mode & S_ISGID) ? stat.gid : current->egid;
    exec_ids_set(euid, egid);
    // Not opened for writing while it is read and mapped. A program that runs
    // is counted on its own (exefile).
    err = fd_exec_begin(fd);
    if (err < 0)
        return err;
    err = format_exec(fd, file, argv, envp);
    if (err == _ENOEXEC) {
        raise = false;
        euid = current->euid;
        egid = current->egid;
        exec_ids_set(euid, egid);
        err = shebang_exec(fd, file, argv, envp);
    }
    fd_exec_end(fd);
    if (err < 0)
        return err;

    // Neither a message queue nor the end of a child signals the new program
    // as the old one asked: it may have other ids.
    ipc_exec_group(current->group);
    lock(&pids_lock);
    current->group->exec_count++;
    unlock(&pids_lock);

    current->euid = euid;
    current->egid = egid;
    // Every execve copies the effective ids to the saved ones, as on Linux.
    current->suid = current->euid;
    current->sgid = current->egid;
    current->fsuid = current->euid;
    current->fsgid = current->egid;
    // A root program gets every capability of the bounding set back.
    current->cap_perm_dropped = current->cap_bset_dropped;
    current->cap_eff_dropped = 0;
    current->keep_caps = false;
    // A new program is dumpable again, as on Linux, unless it raised its ids,
    // runs with other effective ids than its real ones, or cannot be read by
    // its user.
    current->group->not_dumpable = (raise && (stat.mode & (S_ISUID | S_ISGID))) || exec_ids.secure ||
        exec_unreadable;

    // save current->comm
    lock(&current->general_lock);
    const char *basename = strrchr(file, '/');
    if (basename == NULL)
        basename = file;
    else
        basename++;
    strncpy(current->comm, basename, sizeof(current->comm));
    unlock(&current->general_lock);

    update_thread_name();

    // cloexec
    // consider putting this in fd.c?
    fdtable_do_cloexec(current->files);

    posix_timers_exec(current->group);

    // reset signal handlers
    lock(&current->sighand->lock);
    for (int sig = 0; sig < NUM_SIGS; sig++) {
        struct sigaction_ *action = &current->sighand->action[sig];
        if (action->handler != SIG_IGN_)
            action->handler = SIG_DFL_;
    }
    current->altstack = 0;
    current->altstack_size = 0;
    unlock(&current->sighand->lock);

    current->rseq_addr = 0;
    current->rseq_len = 0;
    current->rseq_sig = 0;
    current->rseq_registered = false;
    current->did_exec = true;
    vfork_notify(current);

    if (current->ptrace.traced) {
        lock(&pids_lock);
        send_signal(current, SIGTRAP_, (struct siginfo_) {
            .code = SI_USER_,
            .kill.pid = current->tgid,
            .kill.uid = current->uid,
        });
        unlock(&pids_lock);
    }

    return 0;
}

int __do_execve(const char *file, struct exec_args argv, struct exec_args envp) {
    struct fd *fd = generic_open_exec(AT_PWD, file, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    int err = do_execve_file(fd, file, argv, envp);
    fd_close(fd);
    return err;
}

static struct exec_args exec_args_count(size_t argc, const char *argv_p) {
    return (struct exec_args) {.count = argc, .args = argv_p};
}

static struct exec_args exec_env_count(const char *envp_p) {
    struct exec_args envp = {.args = envp_p};
    while (*envp_p != '\0') {
        envp_p += strlen(envp_p) + 1;
        envp.count++;
    }
    return envp;
}

int do_execve(const char *file, size_t argc, const char *argv_p, const char *envp_p) {
    return __do_execve(file, exec_args_count(argc, argv_p), exec_env_count(envp_p));
}

// The strings of argv or envp. The buffer grows with them: one of the largest
// size there may be is mapped and unmapped by the host at every execve.
struct exec_strings {
    char *buf;
    size_t cap; // always ARGS_INJECT_ROOM more than what is read
};
#define EXEC_STRINGS_FIRST (32 << 10)

static bool exec_strings_room(struct exec_strings *strings, size_t size) {
    size += ARGS_INJECT_ROOM;
    if (size <= strings->cap)
        return true;
    size_t cap = strings->cap != 0 ? strings->cap : EXEC_STRINGS_FIRST;
    while (cap < size)
        cap *= 2;
    char *buf = realloc(strings->buf, cap);
    if (buf == NULL)
        return false;
    strings->buf = buf;
    strings->cap = cap;
    return true;
}

// Reads a NULL-ended array of strings, each followed by its NUL and all by
// one more, in at most max bytes; *used gets the bytes of the strings.
// Returns how many there were.
static ssize_t user_read_string_array(addr_t addr, struct exec_strings *strings, size_t max, size_t *used) {
    size_t i = 0;
    size_t p = 0;
    for (;;) {
        uint64_t str_addr64;
        if (user_get(addr + i * ELF_PTR_SIZE, str_addr64))
            return _EFAULT;
        addr_t str_addr = (addr_t) str_addr64;
        if (str_addr == 0)
            break;
        size_t str_p = 0;
        for (bool ended = false; !ended; ) {
            if (p >= max || str_p >= ARG_STRLEN_MAX)
                return _E2BIG;
            // Some bytes at a time, never past the page the string is on:
            // the next one need not be there.
            addr_t from = str_addr + str_p;
            size_t chunk = PAGE_SIZE - PGOFFSET(from);
            if (chunk > 256)
                chunk = 256;
            if (chunk > max - p)
                chunk = max - p;
            if (chunk > ARG_STRLEN_MAX - str_p)
                chunk = ARG_STRLEN_MAX - str_p;
            if (!exec_strings_room(strings, p + chunk + 1))
                return _ENOMEM;
            char *buf = strings->buf;
            if (user_read(from, buf + p, chunk))
                return _EFAULT;
            const char *end = memchr(buf + p, '\0', chunk);
            ended = end != NULL;
            if (ended)
                chunk = end - (buf + p) + 1;
            str_p += chunk;
            p += chunk;
        }
        i++;
    }
    if (p >= max)
        return _E2BIG;
    if (!exec_strings_room(strings, p + 1))
        return _ENOMEM;
    strings->buf[p] = '\0';
    *used = p;
    return i;
}

// The file execveat names, opened, when it is not simply a path as execve
// takes it: a descriptor (AT_EMPTY_PATH), a path relative to a directory
// descriptor, or AT_SYMLINK_NOFOLLOW. NULL with *err 0 when it is a plain
// path. filename becomes the name the program is started by, as on Linux:
// /dev/fd/N or /dev/fd/N/path for one found through a descriptor.
static struct fd *execveat_open(fd_t dirfd, char *filename, size_t size, int_t flags, int *err) {
    *err = 0;
    if (flags & ~(AT_EMPTY_PATH_ | AT_SYMLINK_NOFOLLOW_)) {
        *err = _EINVAL;
        return NULL;
    }
    bool by_fd = filename[0] == '\0';
    bool relative = !by_fd && filename[0] != '/' && dirfd != AT_FDCWD_;
    if (by_fd && !(flags & AT_EMPTY_PATH_)) {
        *err = _ENOENT;
        return NULL;
    }
    if (!by_fd && !relative && !(flags & AT_SYMLINK_NOFOLLOW_))
        return NULL;

    struct fd *fd;
    if (by_fd) {
        fd = dirfd == AT_FDCWD_ ? NULL : f_get_retained(dirfd);
        if (fd == NULL) {
            *err = dirfd == AT_FDCWD_ ? _EACCES : _EBADF;
            return NULL;
        }
        // An O_PATH descriptor names the file without opening it: open it.
        // One open for reading or writing is used as it is; the execute
        // permission is checked on either.
        if (fd->flags & O_PATH_) {
            struct fd *named = fd;
            fd = generic_open_exec_fd(named);
            fd_close(named);
        }
    } else {
        struct fd *at = dirfd == AT_FDCWD_ ? AT_PWD : f_get_retained(dirfd);
        if (at == NULL) {
            *err = _EBADF;
            return NULL;
        }
        fd = generic_open_exec(at, filename, flags & AT_SYMLINK_NOFOLLOW_ ? O_NOFOLLOW_ : 0);
        if (at != AT_PWD)
            fd_close(at);
    }
    if (IS_ERR(fd)) {
        *err = PTR_ERR(fd);
        return NULL;
    }

    char name[MAX_PATH];
    int n = 0;
    if (by_fd)
        n = snprintf(name, sizeof(name), "/dev/fd/%d", dirfd);
    else if (relative)
        n = snprintf(name, sizeof(name), "/dev/fd/%d/%s", dirfd, filename);
    if (n < 0 || (size_t) n >= size || (size_t) n >= sizeof(name)) {
        fd_close(fd);
        *err = _ENAMETOOLONG;
        return NULL;
    }
    if (by_fd || relative)
        strcpy(filename, name);
    return fd;
}

static dword_t execve_common(fd_t dirfd, addr_t filename_addr, addr_t argv_addr, addr_t envp_addr, int_t flags) {
    char filename[MAX_PATH];
    int path_err = user_read_path(filename_addr, filename, sizeof(filename));
    if (path_err < 0)
        return path_err;
    int open_err;
    struct fd *exec_fd = execveat_open(dirfd, filename, sizeof(filename), flags, &open_err);
    if (open_err < 0)
        return open_err;

    // The strings of argv and envp and their pointers share one limit, as
    // on Linux; each buffer has room for what is injected below too.
    size_t limit = exec_args_limit();
    struct exec_strings argv_strings = {0}, envp_strings = {0};
    size_t argv_used = 0, envp_used = 0;
    int err = _ENOMEM;
    char *envp = NULL;
    ssize_t argc = user_read_string_array(argv_addr, &argv_strings, limit, &argv_used);
    char *argv = argv_strings.buf;
    if (argc < 0) {
        err = argc;
        goto err_free_argv;
    }
    // Programs take argv[0] for granted: Linux gives them an empty one.
    if (argc == 0) {
        argv[0] = argv[1] = '\0';
        argc = 1;
        argv_used = 1;
    }

    if (!exec_strings_room(&envp_strings, 2))
        goto err_free_envp;
    envp = envp_strings.buf;
    if (envp_addr != 0) {
        ssize_t envc = user_read_string_array(envp_addr, &envp_strings, limit - argv_used, &envp_used);
        envp = envp_strings.buf;
        if (envc < 0) {
            err = envc;
            goto err_free_envp;
        }
        if (argv_used + envp_used + (argc + envc) * ELF_PTR_SIZE > limit) {
            err = _E2BIG;
            goto err_free_envp;
        }
    } else {
        // Do not take advantage of this nonstandard and nonportable misfeature!
        // - Michael Kerrisk, execve(2)
        envp[0] = envp[1] = '\0';
    }

    STRACE("execve(\"%.1000s\", {", filename);
    const char *args = argv;
    while (*args != '\0') {
        STRACE("\"%.1000s\", ", args);
        args += strlen(args) + 1;
    }
    STRACE("}, {");
    args = envp;
    while (*args != '\0') {
        STRACE("\"%.1000s\", ", args);
        args += strlen(args) + 1;
    }
    STRACE("})");

    // Force-inject environment variables into every execve'd process.
    // mode=0: inject only if not present, mode=1: replace existing value,
    // mode=2: inject only if neither FTL variable (JSC_ or BUN_JSC_) is present
    static const struct { const char *kv; size_t prefix_len; int mode; } inject_envs[] = {
        { "PYTHONMALLOC=malloc", 13, 1 },      // FORCE bypass pymalloc arenas (mode=1: always replace)
        { "PIP_PROGRESS_BAR=off", 17, 0 },     // Disable pip progress bar
        { "PYTHONDONTWRITEBYTECODE=1", 25, 0 }, // Skip .pyc generation to reduce allocs
        // Go async preemption sends SIGURG and reads/modifies mcontext at a
        // fixed offset. Our JIT delivers signals at gadget boundaries, not at
        // the exact interrupted instruction, so the PC in the signal frame is
        // imprecise. cpu_poke reduces latency but can't fix PC precision.
        // Cooperative preemption (function-call checkpoints) works correctly.
        { "GODEBUG=asyncpreemptoff=1", 8, 0 }, // Disable Go async preemption
        // Limit Go threads to reduce TLB stale-pointer crashes from concurrent
        // page table modifications. GOMAXPROCS=2 is sufficient for most Go CLI
        // tools and eliminates nearly all multi-thread race conditions.
        { "GOMAXPROCS=2", 11, 0 },             // Limit Go thread count
        // JavaScriptCore's concurrent/parallel GC uses timer-driven background
        // work plus signal-suspend handshakes for marker threads. iSH delivers
        // guest signals at syscall/gadget boundaries, so marker suspension can
        // spin forever when a target thread is parked in futex/syscall context;
        // timer-driven Bun event-loop callbacks can also stall behind concurrent
        // GC. Keep GC enabled, but make it serial/non-concurrent in the guest.
        { "JSC_numberOfGCMarkers=1", 22, 0 },  // Avoid multi-marker GC suspend hangs
        { "JSC_useConcurrentGC=0", 19, 0 },     // Keep Bun timers/server progress reliable
        // New Bun releases disable JSC_* environment options and instead
        // apply BUN_JSC_* during engine initialisation. Keep both versions safe.
        // Measured cost of these two (Bun 1.4.4, importing a 6 MiB module,
        // 3 runs each, tests/linux-ci/bench.py env): 34.3 s median with them,
        // 34.9 s with JavaScriptCore's defaults (concurrent GC, 4 markers),
        // peak RSS 255 vs 258 MiB, so stability costs no speed. Injected only
        // when unset, so a user's own value wins.
        { "BUN_JSC_numberOfGCMarkers=1", 26, 0 },
        { "BUN_JSC_useConcurrentGC=0", 23, 0 },
        // JavaScriptCore's top tier (FTL) compiles in the guest, where its
        // optimiser runs interpreted, and costs more than it returns for the
        // run lengths seen here: with it off a CPU-bound script took 3.2 s
        // instead of 3.7-5.0 s and four worker threads 8.5 s instead of
        // 12.9 s (Linux profile workflow, Bun 1.4.4); the lower JIT tiers stay
        // on. Neither is injected when the user set either, so that one
        // setting turns FTL back on for every Bun version.
        { "JSC_useFTLJIT=0", 14, 2 },
        { "BUN_JSC_useFTLJIT=0", 18, 2 },
    };
    bool ftl_set = false;
    for (char *e = envp; *e != '\0'; e += strlen(e) + 1) {
        if (strncmp(e, "JSC_useFTLJIT=", 14) == 0 || strncmp(e, "BUN_JSC_useFTLJIT=", 18) == 0)
            ftl_set = true;
    }
    for (size_t vi = 0; vi < sizeof(inject_envs)/sizeof(inject_envs[0]); vi++) {
        if (inject_envs[vi].mode == 2 && ftl_set)
            continue;
        char *e = envp;
        char *found_at = NULL;
        while (*e != '\0') {
            if (strncmp(e, inject_envs[vi].kv, inject_envs[vi].prefix_len) == 0)
                found_at = e;
            e += strlen(e) + 1;
        }
        size_t total_used = (e - envp) + 1; // includes final \0
        if (found_at != NULL && inject_envs[vi].mode == 1) {
            // Replace: remove old value, then append new one
            size_t old_len = strlen(found_at) + 1;
            size_t tail = total_used - (found_at - envp) - old_len;
            memmove(found_at, found_at + old_len, tail);
            total_used -= old_len;
            found_at = NULL; // treat as not found so it gets appended
        }
        if (found_at == NULL) {
            size_t inject_len = strlen(inject_envs[vi].kv) + 1;
            if (total_used + inject_len + 1 <= envp_strings.cap) {
                memcpy(envp + total_used - 1, inject_envs[vi].kv, inject_len);
                envp[total_used - 1 + inject_len] = '\0';
            }
        }
    }

    // Inject V8 flags when a file named exactly "node" is executed, to work
    // around scope corruption seen under emulation; ISH_NODE_NO_ARG_INJECTION=1
    // in the environment turns this off. Injected right after argv[0], unless
    // already present:
    // --jitless: no V8 machine-code generation (Ignition interpreter only)
    // --no-lazy: eager compilation (avoids Zone reuse patterns that corrupt scopes)
    // --max-old-space-size=512: cap the old generation at 512 MiB
    // --require=/lib/wasm-polyfill.js, --require=/lib/fetch-polyfill.js: only
    //   when those files exist in the guest
    {
        const char *base = strrchr(filename, '/');
        base = base ? base + 1 : filename;
        if (strcmp(base, "node") == 0) {
            bool skip_node_arg_injection = false;
            for (char *e = envp; *e != '\0'; e += strlen(e) + 1) {
                if (strcmp(e, "ISH_NODE_NO_ARG_INJECTION=1") == 0) {
                    skip_node_arg_injection = true;
                    break;
                }
            }
            if (skip_node_arg_injection)
                goto node_arg_injection_done;

            static const char *inject_args_base[] = {
                "--jitless",
                "--no-lazy",
                "--max-old-space-size=512",
            };
            // Conditionally inject --require for polyfill files that exist in guest fs
            static const char *optional_requires[] = {
                "--require=/lib/wasm-polyfill.js",    // WebAssembly shim (must load first)
                "--require=/lib/fetch-polyfill.js",   // fetch() via native http/https
            };
            const char *inject_args[8]; // base args + optional requires
            size_t inject_count = 0;
            for (size_t i = 0; i < sizeof(inject_args_base)/sizeof(inject_args_base[0]); i++)
                inject_args[inject_count++] = inject_args_base[i];
            for (size_t i = 0; i < sizeof(optional_requires)/sizeof(optional_requires[0]); i++) {
                // Extract path after "--require="
                const char *path = optional_requires[i] + 10; // strlen("--require=")
                struct fd *fd = generic_open(path, O_RDONLY_, 0);
                if (!IS_ERR(fd)) {
                    fd_close(fd);
                    inject_args[inject_count++] = optional_requires[i];
                }
            }
            for (size_t ai = 0; ai < inject_count; ai++) {
                const char *arg = inject_args[ai];
                size_t arg_len = strlen(arg) + 1; // includes NUL

                // Find end of argv buffer
                char *p = argv;
                while (*p != '\0')
                    p += strlen(p) + 1;
                size_t total_used = (p - argv) + 1;

                // Check if already present
                bool found = false;
                char *q = argv;
                while (*q != '\0') {
                    if (strcmp(q, arg) == 0) { found = true; break; }
                    q += strlen(q) + 1;
                }

                if (!found && total_used + arg_len + 1 <= argv_strings.cap) {
                    char *after_argv0 = argv + strlen(argv) + 1;
                    size_t tail = total_used - (after_argv0 - argv);
                    memmove(after_argv0 + arg_len, after_argv0, tail);
                    memcpy(after_argv0, arg, arg_len);
                    argc++;
                }
            }
node_arg_injection_done: ;
        }

        // Inject LD_PRELOAD for zero_malloc.so to zero large malloc/free.
        // V8's Zone allocator reuses freed memory without zeroing, causing
        // stale pointer dereferences. This library zeros blocks >= 4096 bytes
        // on both malloc and free (Zone segments are >= 8KB).
        if (strcmp(base, "node") == 0) {
            struct fd *zero_free_fd = generic_open("/lib/zero_free.so", O_RDONLY_, 0);
            if (!IS_ERR(zero_free_fd)) {
                fd_close(zero_free_fd);
                static const char *ld_preload = "LD_PRELOAD=/lib/zero_free.so";
                size_t env_len = strlen(ld_preload) + 1;

                // Check if LD_PRELOAD is already set
                bool found = false;
                char *q = envp;
                while (*q != '\0') {
                    if (strncmp(q, "LD_PRELOAD=", 11) == 0) { found = true; break; }
                    q += strlen(q) + 1;
                }
                if (!found) {
                    char *p = envp;
                    while (*p != '\0')
                        p += strlen(p) + 1;
                    size_t total_used = (p - envp) + 1;
                    if (total_used + env_len + 1 <= envp_strings.cap) {
                        memcpy(p, ld_preload, env_len);
                        p[env_len] = '\0';
                    }
                }
            }
        }
    }

    // Native offload: check if this binary should run natively on the host
    // (by path only: a file execveat found by descriptor runs here).
    bool offload_is_generic = false;
    const char *native_path = exec_fd != NULL ? NULL :
        native_offload_lookup_exec(filename, envp, &offload_is_generic);
    if (native_path && offload_is_generic) {
        // A system-path shell wrapper is still the user's program. Missing
        // files may offload: the app's built-in command need not exist on disk.
        struct fd *probe = generic_open(filename, O_RDONLY_ | O_NONBLOCK_, 0);
        if (!IS_ERR(probe)) {
            struct statbuf stat;
            char magic[2];
            if (probe->mount->fs->fstat(probe, &stat) == 0 && S_ISREG(stat.mode) &&
                    probe->ops->read && probe->ops->read(probe, magic, sizeof(magic)) == 2 &&
                    magic[0] == '#' && magic[1] == '!')
                native_path = NULL;
            fd_close(probe);
        }
    }
    if (native_path) {
        // native_offload_exec calls do_exit() on success, which unwinds via
        // pthread_exit() and skips the err_free_{argv,envp} labels below.
        // Register pthread cleanup handlers so the argument buffers are
        // freed on that unwind path; without them each native-offloaded exec
        // (ffmpeg, minis-open, …) leaks both buffers per process.
        pthread_cleanup_push(free, envp);
        pthread_cleanup_push(free, argv);
        err = native_offload_exec(native_path, filename, argc, argv, envp);
        // Only reach here on fallback. Do not execute cleanups — the normal
        // err_free_{argv,envp} path below will free them.
        pthread_cleanup_pop(0);
        pthread_cleanup_pop(0);
        if (err == 0) {
            // Should not reach here (do_exit doesn't return), but just in case
            goto err_free_envp;
        }
        // A group exit, or another thread's execve, under way ends this
        // thread (the _EAGAIN of ending the other threads): an emulated exec
        // would only meet the same, so the call ends here with it, and the
        // thread ends on its way back.
        if (err == _EAGAIN && exec_thread_ending())
            goto err_free_envp;
        // Fall through to emulated exec on failure
        printk("native_offload: fallback to emulated exec for %s\n", filename);
    }

    if (exec_fd != NULL) {
        bool cloexec = false;
        // A name execveat_open made from the descriptor: /dev/fd/N[/path].
        if (strncmp(filename, "/dev/fd/", 8) == 0 && dirfd != AT_FDCWD_) {
            lock(&current->files->lock);
            cloexec = (unsigned) dirfd < current->files->size && bit_test(dirfd, current->files->cloexec);
            unlock(&current->files->lock);
        }
        exec_path_inaccessible = cloexec;
        err = do_execve_file(exec_fd, filename, exec_args_count(argc, argv), exec_env_count(envp));
        exec_path_inaccessible = false;
    } else
        err = do_execve(filename, argc, argv, envp);

err_free_envp:
    free(envp);
err_free_argv:
    free(argv);
    if (exec_fd != NULL)
        fd_close(exec_fd);
    return err;
}

dword_t sys_execve(addr_t filename_addr, addr_t argv_addr, addr_t envp_addr) {
    return execve_common(AT_FDCWD_, filename_addr, argv_addr, envp_addr, 0);
}

dword_t sys_execveat(fd_t dirfd, addr_t filename_addr, addr_t argv_addr, addr_t envp_addr, int_t flags) {
    STRACE("execveat(%d, %#llx, ..., %#x)", dirfd, (unsigned long long) filename_addr, flags);
    return execve_common(dirfd, filename_addr, argv_addr, envp_addr, flags);
}
