#ifndef TTY_H
#define TTY_H

#include "kernel/fs.h"
#include "fs/dev.h"

struct winsize_ {
    word_t row;
    word_t col;
    word_t xpixel;
    word_t ypixel;
};

// This is the definition of __kernel_termios from glibc
struct termios_ {
    dword_t iflags;
    dword_t oflags;
    dword_t cflags;
    dword_t lflags;
    byte_t line;
    byte_t cc[19];
};

// The same with the speeds, for TCGETS2.
struct termios2_ {
    struct termios_ termios;
    dword_t input_speed;
    dword_t output_speed;
};

// The terminal settings of System V, still asked for by TCGETA.
struct termio_ {
    word_t iflags;
    word_t oflags;
    word_t cflags;
    word_t lflags;
    byte_t line;
    byte_t cc[8];
};

#define VINTR_ 0
#define VQUIT_ 1
#define VERASE_ 2
#define VKILL_ 3
#define VEOF_ 4
#define VTIME_ 5
#define VMIN_ 6
#define VSWTC_ 7
#define VSTART_ 8
#define VSTOP_ 9
#define VSUSP_ 10
#define VEOL_ 11
#define VREPRINT_ 12
#define VDISCARD_ 13
#define VWERASE_ 14
#define VLNEXT_ 15
#define VEOL2_ 16

#define ISIG_ (1 << 0)
#define ICANON_ (1 << 1)
#define ECHO_ (1 << 3)
#define ECHOE_ (1 << 4)
#define ECHOK_ (1 << 5)
#define ECHOKE_ (1 << 11)
#define NOFLSH_ (1 << 7)
#define TOSTOP_ (1 << 8)
#define ECHONL_ (1 << 6)
#define ECHOCTL_ (1 << 9)
#define IEXTEN_ (1 << 15)

#define ISTRIP_ (1 << 5)
#define INLCR_ (1 << 6)
#define IGNCR_ (1 << 7)
#define ICRNL_ (1 << 8)
#define IXON_ (1 << 10)
#define IUTF8_ (1 << 14)

#define OPOST_ (1 << 0)
#define ONLCR_ (1 << 2)
#define OCRNL_ (1 << 3)
#define ONOCR_ (1 << 4)
#define ONLRET_ (1 << 5)
#define TABDLY_ (3 << 11)
#define XTABS_ (3 << 11)

#define CBAUD_ 0010017
#define CBAUD_38400_ 017
#define BOTHER_ 0010000
#define IBSHIFT_ 16
#define CS8_ 060
#define CREAD_ 0200

#define TCGETS_ 0x5401
#define TCSETS_ 0x5402
#define TCSETSW_ 0x5403
#define TCSETSF_ 0x5404
#define TCGETA_ 0x5405
#define TCSETA_ 0x5406
#define TCSETAW_ 0x5407
#define TCSETAF_ 0x5408
#define TCSBRK_ 0x5409
#define TCXONC_ 0x540a
#define TCFLSH_ 0x540b
#define TIOCEXCL_ 0x540c
#define TIOCNXCL_ 0x540d
#define TIOCSCTTY_ 0x540e
#define TIOCGPGRP_ 0x540f
#define TIOCSPGRP_ 0x5410
#define TIOCOUTQ_ 0x5411
#define TIOCGWINSZ_ 0x5413
#define TIOCSWINSZ_ 0x5414
#define TIOCPKT_ 0x5420
#define TIOCNOTTY_ 0x5422
#define TIOCSETD_ 0x5423
#define TIOCGETD_ 0x5424
#define TCSBRKP_ 0x5425
#define TIOCSBRK_ 0x5427
#define TIOCCBRK_ 0x5428
#define TIOCGSID_ 0x5429
#define TCGETS2_ 0x802c542a
#define TCSETS2_ 0x402c542b
#define TCSETSW2_ 0x402c542c
#define TCSETSF2_ 0x402c542d
#define TIOCGPTN_ 0x80045430
#define TIOCSPTLCK_ 0x40045431
#define TIOCSIG_ 0x40045436
#define TIOCGPKT_ 0x80045438
#define TIOCGPTLCK_ 0x80045439
#define TIOCGPTPEER_ 0x5441

#define TCIFLUSH_ 0
#define TCOFLUSH_ 1
#define TCIOFLUSH_ 2

struct tty_driver {
    const struct tty_driver_ops *ops;
    int major;
    struct tty **ttys;
    unsigned limit;
};

#define DEFINE_TTY_DRIVER(name, driver_ops, _major, size) \
    static struct tty *name##_ttys[size]; \
    struct tty_driver name = {.ops = driver_ops, .major = _major, .ttys = name##_ttys, .limit = size}

struct tty_driver_ops {
    int (*init)(struct tty *tty);
    int (*open)(struct tty *tty);
    int (*close)(struct tty *tty);
    int (*write)(struct tty *tty, const void *buf, size_t len, bool blocking);
    int (*ioctl)(struct tty *tty, int cmd, void *arg);
    void (*cleanup)(struct tty *tty);
};

// indexed by major number
extern struct tty_driver *tty_drivers[256];
extern struct tty_driver real_tty_driver;

struct tty {
    unsigned refcount;
    struct tty_driver *driver;
    bool hung_up;
    bool ever_opened;
    // Open files of this tty. A pty master whose slave has none reads what
    // is left, then EIO, as on Linux.
    unsigned open_fds;

#define TTY_BUF_SIZE 4096
// What a program writes waits for the master of its pty, about as much of it
// as on Linux: one program may hold both ends, and write a few screenfuls
// before it reads them.
#define TTY_MASTER_BUF_SIZE (1 << 14)
    // The bytes that wait to be read, bufsize of them and never more than
    // room, somewhere in the memory at store. A master's grows as it is
    // needed, and is given back once all is read.
    char *buf;
    // A flag is a marker indicating the end of a canonical mode input. Flags
    // are created by EOL and EOF characters. You can't backspace past a flag.
    // A master, which has no lines, has none (NULL).
    bool *buf_flag;
    size_t bufsize, room;
    char *store;
    bool *flag_store;
    size_t store_size;
    uint8_t packet_flags;
    cond_t produced;
    cond_t consumed;

    struct winsize_ winsize;
    struct termios_ termios;
    dword_t input_speed, output_speed;
    // Control-V was typed: the next character is taken as it is.
    bool literal_next;
    // Where the output left the cursor on its line, and where the line being
    // typed began: a tab that is rubbed out takes back what it covered.
    unsigned column, canon_column;
    int type;
    int num;

    pid_t_ session;
    pid_t_ fg_group;

    struct list fds;
    // only locks fds, to keep the lock order
    lock_t fds_lock;

    // Those who use this end of a pty from the other one, without a
    // reference (see tty_borrow_other), and whether the last reference has
    // gone, so that the last of them frees it.
    unsigned borrowers;
    // The master of this slave is closed, and with it goes its name.
    bool nameless;
    bool released;

    // Of a pty, the master's comes before the slave's. Lock order: pids_lock, then group->lock, then
    // ttys_lock, then tty->lock. Never take pids_lock with a tty locked:
    // signals (SIGWINCH, SIGINT, SIGHUP) are sent after unlocking.
    lock_t lock;

    union {
        pthread_t thread; // for real tty driver
        struct {
            struct tty *other;
            mode_t_ perms;
            uid_t_ uid;
            uid_t_ gid;
            bool locked;
            bool packet_mode;
        } pty;
        void *data;
    };
};

// if blocking, may return _EINTR, otherwise, may return _EAGAIN
ssize_t tty_input(struct tty *tty, const char *input, size_t len, bool blocking);
// Stores the size and returns the foreground process group, which the
// caller sends SIGWINCH after unlocking the tty, or 0 if the size is the same. Call with tty->lock held.
pid_t_ tty_set_winsize(struct tty *tty, struct winsize_ winsize);
// The same for a caller without the lock: locks, stores, unlocks, signals.
void tty_resize(struct tty *tty, struct winsize_ winsize);
void tty_hangup(struct tty *tty);
// Wakes readers and pollers of the tty, which must be locked.
void tty_wake(struct tty *tty, int events);

// public for the benefit of ptys
struct tty *tty_borrow_other(struct tty *tty);
void tty_give_back(struct tty *tty);
int pty_open_peer(struct tty *master, int flags);
struct tty *tty_get(struct tty_driver *driver, int type, int num);
struct tty *tty_alloc(struct tty_driver *driver, int type, int num);
int tty_open(struct tty *tty, struct fd *fd);
extern lock_t ttys_lock;
void tty_release(struct tty *tty); // must be called with ttys_lock

extern struct dev_ops tty_dev;
extern struct dev_ops ptmx_dev;

int ptmx_open(struct fd *fd);
// Should call with a driver declared *without* DEFINE_TTY_DRIVER, as it overwrites the ttys field.
struct tty *pty_open_fake(struct tty_driver *driver);

#endif
