#define DEFAULT_CHANNEL debug
#include "debug.h"
#include <ctype.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/poll.h"
#include "fs/tty.h"
#include "fs/devices.h"

extern struct tty_driver pty_master;
extern struct tty_driver pty_slave;

struct tty_driver *tty_drivers[256] = {
    [TTY_CONSOLE_MAJOR] = NULL, // will be filled in by create_stdio
    [TTY_PSEUDO_MASTER_MAJOR] = &pty_master,
    [TTY_PSEUDO_SLAVE_MAJOR] = &pty_slave,
};

// lock this before locking a tty
lock_t ttys_lock = LOCK_INITIALIZER;

struct tty *tty_alloc(struct tty_driver *driver, int type, int num) {
    // Cleared: the packet mode of a pty master is off until it is asked for.
    struct tty *tty = calloc(1, sizeof(struct tty));
    if (tty == NULL)
        return NULL;
    tty->store_size = TTY_BUF_SIZE;
    tty->room = driver == &pty_master ? TTY_MASTER_BUF_SIZE : TTY_BUF_SIZE;
    tty->buf = tty->store = malloc(tty->store_size);
    if (driver != &pty_master)
        tty->buf_flag = tty->flag_store = calloc(tty->store_size, sizeof(bool));
    if (tty->store == NULL || (tty->flag_store == NULL && driver != &pty_master)) {
        free(tty->store);
        free(tty->flag_store);
        free(tty);
        return NULL;
    }

    tty->refcount = 0;
    tty->driver = driver;
    tty->type = type;
    tty->num = num;
    tty->hung_up = false;
    tty->ever_opened = false;
    tty->open_fds = 0;
    tty->session = 0;
    tty->fg_group = 0;
    list_init(&tty->fds);

    tty->termios.iflags = ICRNL_ | IXON_;
    tty->termios.oflags = OPOST_ | ONLCR_;
    tty->termios.cflags = CBAUD_38400_ | CS8_ | CREAD_;
    tty->termios.lflags = ISIG_ | ICANON_ | ECHO_ | ECHOE_ | ECHOK_ | ECHOCTL_ | ECHOKE_ | IEXTEN_;
    // from include/asm-generic/termios.h
    memcpy(tty->termios.cc, "\003\034\177\025\004\0\1\0\021\023\032\0\022\017\027\026\0\0\0", 19);
    memset(&tty->winsize, 0, sizeof(tty->winsize));
    tty->input_speed = tty->output_speed = 38400;
    tty->literal_next = false;
    tty->column = tty->canon_column = 0;
    tty->borrowers = 0;
    tty->nameless = false;
    tty->released = false;

    lock_init(&tty->lock);
    lock_init(&tty->fds_lock);
    cond_init(&tty->produced);
    cond_init(&tty->consumed);
    tty->bufsize = 0;
    tty->packet_flags = 0;

    return tty;
}

static void tty_free(struct tty *tty) {
    cond_destroy(&tty->produced);
    cond_destroy(&tty->consumed);
    free(tty->store);
    free(tty->flag_store);
    free(tty);
}

struct tty *tty_get(struct tty_driver *driver, int type, int num) {
    // num is a guest-chosen minor when a device node is opened.
    if (num < 0 || (unsigned) num >= driver->limit)
        return ERR_PTR(_ENXIO);
    lock(&ttys_lock);
    struct tty *tty = driver->ttys[num];
    // pty_reserve_next stores 1 to avoid races on the same tty
    if (tty == NULL || tty == (void *) 1 /* ew */) {
        tty = tty_alloc(driver, type, num);
        if (tty == NULL) {
            unlock(&ttys_lock);
            return ERR_PTR(_ENOMEM);
        }

        if (driver->ops->init) {
            int err = driver->ops->init(tty);
            if (err < 0) {
                unlock(&ttys_lock);
                tty_free(tty);
                return ERR_PTR(err);
            }
        }
        driver->ttys[num] = tty;
    }
    lock(&tty->lock);
    tty->refcount++;
    tty->ever_opened = true;
    unlock(&tty->lock);
    unlock(&ttys_lock);
    return tty;
}

// The other end of a pty, NULL for a terminal of the app's (whose driver
// keeps its own data in the same place) and once the master is closed.
static struct tty *pty_other(struct tty *tty) {
    if (tty->driver != &pty_master && tty->driver != &pty_slave)
        return NULL;
    return tty->pty.other;
}

// The other end of a pty, kept until tty_give_back even if its last file is
// closed meanwhile: a program that writes to a slave may sleep in the
// master's buffer while the master is closed.
struct tty *tty_borrow_other(struct tty *tty) {
    lock(&ttys_lock);
    lock(&tty->lock);
    struct tty *other = pty_other(tty);
    unlock(&tty->lock);
    if (other != NULL) {
        lock(&other->lock);
        other->borrowers++;
        unlock(&other->lock);
    }
    unlock(&ttys_lock);
    return other;
}

void tty_give_back(struct tty *tty) {
    lock(&tty->lock);
    bool last = --tty->borrowers == 0 && tty->released;
    unlock(&tty->lock);
    if (last)
        tty_free(tty);
}

static void tty_poll_wakeup(struct tty *tty, int events) {
    unlock(&tty->lock);
    struct fd *fd;
    lock(&tty->fds_lock);
    list_for_each_entry(&tty->fds, fd, tty_other_fds) {
        poll_wakeup(fd, events);
    }
    unlock(&tty->fds_lock);
    lock(&tty->lock);
}

void tty_release(struct tty *tty) {
    lock(&tty->lock);
    if (--tty->refcount == 0) {
        struct tty_driver *driver = tty->driver;
        if (driver->ops->cleanup)
            driver->ops->cleanup(tty);
        if (driver->ttys[tty->num] == tty)
            driver->ttys[tty->num] = NULL;
        // Whoever still sleeps in it wakes, and the last of them frees it.
        tty->hung_up = tty->released = true;
        bool borrowed = tty->borrowers != 0;
        if (borrowed) {
            notify(&tty->produced);
            notify(&tty->consumed);
        }
        unlock(&tty->lock);
        if (!borrowed)
            tty_free(tty);
    } else {
        unlock(&tty->lock);
    }
}

// must call with tty lock
static void tty_set_controlling(struct tgroup *group, struct tty *tty) {
    lock(&group->lock);
    if (group->tty == NULL) {
        tty->refcount++;
        group->tty = tty;
        tty->session = group->sid;
        tty->fg_group = group->pgid;
    }
    unlock(&group->lock);
}

// by default, /dev/console is /dev/tty1
int console_major = TTY_CONSOLE_MAJOR;
int console_minor = 1;

int tty_open(struct tty *tty, struct fd *fd) {
    fd->tty = tty;

    lock(&tty->fds_lock);
    list_add(&tty->fds, &fd->tty_other_fds);
    unlock(&tty->fds_lock);
    lock(&tty->lock);
    tty->open_fds++;
    unlock(&tty->lock);

    // Linux never makes a pty master a controlling terminal.
    if (!(fd->flags & O_NOCTTY_) && tty->driver != &pty_master) {
        // Make this our controlling terminal if:
        // - the terminal doesn't already have a session
        // - we're a session leader
        lock(&pids_lock);
        lock(&tty->lock);
        if (tty->session == 0 && current->group->sid == current->tgid)
            tty_set_controlling(current->group, tty);
        unlock(&tty->lock);
        unlock(&pids_lock);
    }

    return 0;
}

static int tty_device_open(int major, int minor, struct fd *fd) {
    struct tty *tty;
    if (major == TTY_ALTERNATE_MAJOR) {
        if (minor == DEV_TTY_MINOR) {
            lock(&ttys_lock);
            lock(&current->group->lock);
            tty = current->group->tty;
            unlock(&current->group->lock);
            if (tty != NULL) {
                lock(&tty->lock);
                tty->refcount++;
                unlock(&tty->lock);
            }
            unlock(&ttys_lock);
            if (tty == NULL)
                return _ENXIO;
        } else if (minor == DEV_CONSOLE_MINOR) {
            return tty_device_open(console_major, console_minor, fd);
        } else if (minor == DEV_PTMX_MINOR) {
            return ptmx_open(fd);
        } else {
            return _ENXIO;
        }
    } else {
        struct tty_driver *driver = tty_drivers[major];
        // The console driver is not there until create_stdio runs. A pty
        // master comes only from /dev/ptmx: a node made for one would take
        // over the slot of a pty that is in use.
        if (driver == NULL || major == TTY_PSEUDO_MASTER_MAJOR)
            return _ENXIO;
        tty = tty_get(driver, major, minor);
        if (IS_ERR(tty))
            return PTR_ERR(tty);
    }

    if (tty->driver->ops->open) {
        int err = tty->driver->ops->open(tty);
        if (err < 0) {
            lock(&ttys_lock);
            tty_release(tty);
            unlock(&ttys_lock);
            return err;
        }
    }

    return tty_open(tty, fd);
}

// SIGHUP and SIGCONT to the leader of a session whose terminal was hung up,
// as Linux sends them.
static void tty_signal_session_leader(pid_t_ sid) {
    // A process group torn down by the exit safety valve closes its files
    // with pids_lock held; it is ending anyway.
    if (pthread_equal(pids_lock.owner, pthread_self()))
        return;
    lock(&pids_lock);
    struct task *leader = pid_get_task(sid);
    if (leader != NULL && leader->group != NULL && leader->group->sid == sid) {
        // To the process: the leader thread may have exited before it.
        send_process_signal_locked(leader, SIGHUP_, SIGINFO_NIL);
        send_process_signal_locked(leader, SIGCONT_, SIGINFO_NIL);
    }
    unlock(&pids_lock);
}

static int tty_close(struct fd *fd) {
    if (fd->tty != NULL) {
        struct tty *tty = fd->tty;
        lock(&tty->fds_lock);
        list_remove_safe(&fd->tty_other_fds);
        unlock(&tty->fds_lock);
        lock(&ttys_lock);
        lock(&tty->lock);
        if (tty->open_fds > 0)
            tty->open_fds--;
        // The last close of a pty master hangs up the slave (pty_master_cleanup).
        pid_t_ hangup_session = 0;
        if (tty->driver == &pty_master && tty->refcount == 1 && tty->pty.other != NULL) {
            struct tty *slave = tty->pty.other;
            lock(&slave->lock);
            hangup_session = slave->session;
            unlock(&slave->lock);
        }
        unlock(&tty->lock);
        if (tty->driver->ops->close)
            tty->driver->ops->close(tty);
        tty_release(tty);
        unlock(&ttys_lock);
        if (hangup_session != 0)
            tty_signal_session_leader(hangup_session);
    }
    return 0;
}

static void tty_input_wakeup(struct tty *tty) {
    notify(&tty->produced);
    tty_poll_wakeup(tty, POLL_READ);
}

// A writer is told of room only once there is this much of it, as on Linux,
// so that it does not wake for every byte that is read.
#define TTY_WAKEUP_ROOM 256

static bool tty_has_line(struct tty *tty) {
    return memchr(tty->buf_flag, true, tty->bufsize) != NULL;
}

// Whether the other end can write without waiting. A line that has not ended
// never keeps it waiting: what does not fit is dropped (see tty_make_room).
static bool tty_takes_input(struct tty *tty) {
    if (tty->room - tty->bufsize >= TTY_WAKEUP_ROOM)
        return true;
    return tty->termios.lflags & ICANON_ && !tty_has_line(tty);
}

// What was read or dropped from the tty, which must not be locked, made room:
// the other end of the pty may be waiting for it in poll.
static void tty_tell_writer(struct tty *tty) {
    struct tty *other = tty_borrow_other(tty);
    if (other == NULL)
        return;
    lock(&other->lock);
    tty_poll_wakeup(other, POLL_WRITE);
    unlock(&other->lock);
    tty_give_back(other);
}

static bool char_continues(struct tty *tty, char ch) {
    return tty->termios.iflags & IUTF8_ && (ch & 0xc0) == 0x80;
}

static bool char_is_control(char ch) {
    return (unsigned char) ch < ' ' || ch == '\x7f';
}

// The most bytes one character of output becomes: a tab made of spaces.
#define TTY_OUTPUT_MAX 8

// What a character written to the terminal becomes on its way out, and where
// that leaves the cursor.
static size_t tty_output_char(struct tty *tty, char ch, char *out) {
    dword_t oflags = tty->termios.oflags;
    if (!(oflags & OPOST_)) {
        *out = ch;
        return 1;
    }
    size_t size = 0;
    switch (ch) {
        case '\n':
            if (oflags & ONLCR_)
                out[size++] = '\r';
            if (oflags & (ONLCR_ | ONLRET_))
                tty->column = 0;
            break;
        case '\r':
            if (oflags & ONOCR_ && tty->column == 0)
                return 0;
            if (oflags & OCRNL_) {
                ch = '\n';
                if (oflags & ONLRET_)
                    tty->column = 0;
            } else {
                tty->column = 0;
            }
            break;
        case '\t': {
            unsigned spaces = 8 - tty->column % 8;
            tty->column += spaces;
            if ((oflags & TABDLY_) == XTABS_) {
                memset(out, ' ', spaces);
                return spaces;
            }
            break;
        }
        case '\b':
            if (tty->column > 0)
                tty->column--;
            break;
        default:
            if (!char_is_control(ch) && !char_continues(tty, ch))
                tty->column++;
            break;
    }
    out[size++] = ch;
    return size;
}

// What the terminal shows of the input. It is gathered with the tty locked
// and written once it is not: the driver takes the lock of the other end.
struct tty_echo {
    char *text;
    size_t size, room;
};

static void tty_echo(struct tty *tty, struct tty_echo *echo, const char *data, size_t size) {
    size_t most = echo->size + size * TTY_OUTPUT_MAX;
    if (most > echo->room) {
        size_t room = most * 2 + 64;
        char *text = realloc(echo->text, room);
        if (text == NULL)
            return;
        echo->text = text;
        echo->room = room;
    }
    for (size_t i = 0; i < size; i++)
        echo->size += tty_output_char(tty, data[i], echo->text + echo->size);
}

static void tty_echo_char(struct tty *tty, struct tty_echo *echo, char ch) {
    if (tty->termios.lflags & ECHOCTL_ && char_is_control(ch) && ch != '\t') {
        char shown[2] = {'^', ch ^ '\100'};
        tty_echo(tty, echo, shown, 2);
    } else {
        tty_echo(tty, echo, &ch, 1);
    }
}

// Writes the echo, then wakes the readers: a program that is woken by a line
// writes behind the echo of it. Call with the tty locked, which it is again
// afterwards.
static void tty_input_done(struct tty *tty, struct tty_echo *echo, bool wake) {
    if (echo->size != 0) {
        unlock(&tty->lock);
        tty->driver->ops->write(tty, echo->text, echo->size, false);
        echo->size = 0;
        lock(&tty->lock);
    }
    if (wake)
        tty_input_wakeup(tty);
}

// Makes n more bytes fit behind those that wait. The caller has seen that
// room allows them; false if there is no memory for them.
static bool tty_reserve(struct tty *tty, size_t n) {
    size_t before = tty->buf - tty->store;
    size_t need = tty->bufsize + n;
    if (before + need <= tty->store_size)
        return true;
    if (need <= tty->store_size) {
        memmove(tty->store, tty->buf, tty->bufsize);
        if (tty->flag_store != NULL)
            memmove(tty->flag_store, tty->buf_flag, tty->bufsize);
        tty->buf_flag = tty->flag_store;
        tty->buf = tty->store;
        return true;
    }
    // Only a master's room is larger than what it starts with.
    size_t size = tty->store_size;
    while (size < need)
        size *= 2;
    char *store = malloc(size);
    if (store == NULL)
        return false;
    memcpy(store, tty->buf, tty->bufsize);
    free(tty->store);
    tty->buf = tty->store = store;
    tty->store_size = size;
    return true;
}

// Nothing waits any more: what the output of a master took is given back.
static void tty_emptied(struct tty *tty) {
    tty->bufsize = 0;
    if (tty->store_size > TTY_BUF_SIZE) {
        char *store = malloc(TTY_BUF_SIZE);
        if (store != NULL) {
            free(tty->store);
            tty->store = store;
            tty->store_size = TTY_BUF_SIZE;
        }
    }
    tty->buf = tty->store;
    tty->buf_flag = tty->flag_store;
}

// Waits until there is room for a character. In canonical mode a line longer
// than the buffer loses what does not fit instead, so that its end can still
// come.
static int tty_make_room(struct tty *tty, struct tty_echo *echo, bool blocking, bool ends) {
    for (;;) {
        // The last place is for the end of the line.
        if (tty->termios.lflags & ICANON_ && tty->bufsize >= tty->room - 1 && !tty_has_line(tty)) {
            tty->bufsize = tty->room - (ends ? 1 : 2);
            break;
        }
        if (tty->bufsize < tty->room)
            break;
        if (!blocking)
            return _EAGAIN;
        // The readers have not been told yet of what fills the buffer.
        tty_input_done(tty, echo, true);
        if (tty->bufsize < tty->room)
            break;
        if (tty->hung_up)
            return _EIO;
        if (wait_for(&tty->consumed, &tty->lock, NULL))
            return _EINTR;
        if (tty->hung_up)
            return _EIO;
    }
    return 0;
}

static void tty_push_char(struct tty *tty, char ch, bool flag) {
    tty_reserve(tty, 1); // within what it has: this is no master
    tty->buf[tty->bufsize] = ch;
    tty->buf_flag[tty->bufsize++] = flag;
}

static bool tty_send_input_signal(struct tty *tty, char ch, sigset_t_ *queue) {
    if (!(tty->termios.lflags & ISIG_))
        return false;
    unsigned char *cc = tty->termios.cc;
    int sig;
    if (ch == '\0')
        return false; // '\0' is used to disable cc entries
    else if (ch == cc[VINTR_])
        sig = SIGINT_;
    else if (ch == cc[VQUIT_])
        sig = SIGQUIT_;
    else if (ch == cc[VSUSP_])
        sig = SIGTSTP_;
    else
        return false;

    if (tty->fg_group != 0) {
        if (!(tty->termios.lflags & NOFLSH_)) {
            tty->bufsize = 0;
            notify(&tty->consumed);
        }
        sigset_add(queue, sig);
    }
    return true;
}

// Where the line being typed starts in the buffer: after the last one that
// has ended.
static size_t tty_line_start(struct tty *tty) {
    size_t start = tty->bufsize;
    while (start > 0 && !tty->buf_flag[start - 1])
        start--;
    return start;
}

// Takes back a tab on the screen: as many columns as it took there.
static void tty_erase_tab(struct tty *tty, struct tty_echo *echo, size_t start) {
    unsigned column = 0;
    bool after_tab = false;
    for (size_t i = tty->bufsize; i > start && !after_tab; i--) {
        char ch = tty->buf[i - 1];
        if (ch == '\t')
            after_tab = true;
        else if (char_is_control(ch))
            column += tty->termios.lflags & ECHOCTL_ ? 2 : 0;
        else if (!char_continues(tty, ch))
            column++;
    }
    if (!after_tab)
        column += tty->canon_column;
    for (unsigned n = 8 - column % 8; n > 0; n--)
        tty_echo(tty, echo, "\b", 1);
}

// The characters that take back a letter, a word, or the line, as Linux's
// eraser does it.
static void tty_erase(struct tty *tty, struct tty_echo *echo, char key) {
    dword_t lflags = tty->termios.lflags;
    unsigned char *cc = tty->termios.cc;
    size_t start = tty_line_start(tty);
    if (tty->bufsize == start)
        return;
    bool letter = key == (char) cc[VERASE_], word = !letter && key == (char) cc[VWERASE_];
    if (!letter && !word) {
        if (!(lflags & ECHO_)) {
            tty->bufsize = start;
            return;
        }
        if ((lflags & (ECHOK_ | ECHOKE_ | ECHOE_)) != (ECHOK_ | ECHOKE_ | ECHOE_)) {
            tty->bufsize = start;
            tty_echo_char(tty, echo, key);
            if (lflags & ECHOK_)
                tty_echo(tty, echo, "\n", 1);
            return;
        }
    }

    bool in_word = false;
    while (tty->bufsize > start) {
        size_t head = tty->bufsize;
        do {
            head--;
        } while (head > start && char_continues(tty, tty->buf[head]));
        char ch = tty->buf[head];
        if (char_continues(tty, ch))
            break;
        if (word) {
            if (isalnum((unsigned char) ch) || ch == '_')
                in_word = true;
            else if (in_word)
                break;
        }
        tty->bufsize = head;
        if (lflags & ECHO_) {
            if (letter && !(lflags & ECHOE_)) {
                tty_echo_char(tty, echo, key);
            } else if (ch == '\t') {
                tty_erase_tab(tty, echo, start);
            } else {
                if (char_is_control(ch) && lflags & ECHOCTL_)
                    tty_echo(tty, echo, "\b \b", 3);
                if (!char_is_control(ch) || lflags & ECHOCTL_)
                    tty_echo(tty, echo, "\b \b", 3);
            }
        }
        if (letter)
            break;
    }
}

// One character of input. Returns an error if there was no room for it; sets
// *wake if there is something new to read.
static int tty_input_char(struct tty *tty, char ch, struct tty_echo *echo, sigset_t_ *queue, bool *wake, bool blocking) {
    // Read again for each character: a wait for room lets others change them.
    dword_t lflags = tty->termios.lflags;
    dword_t iflags = tty->termios.iflags;
    unsigned char *cc = tty->termios.cc;
    int err;

    if (iflags & ISTRIP_)
        ch &= 0x7f;
    bool literal = tty->literal_next;
    if (literal)
        goto plain;
    if (tty_send_input_signal(tty, ch, queue)) {
        if (lflags & ECHO_)
            tty_echo_char(tty, echo, ch);
        return 0;
    }
    if (ch == '\r') {
        if (iflags & IGNCR_)
            return 0;
        if (iflags & ICRNL_)
            ch = '\n';
    } else if (ch == '\n' && iflags & INLCR_) {
        ch = '\r';
    }

    // '\0' is used to disable cc entries
    if (lflags & ICANON_ && ch != '\0') {
        bool extended = lflags & IEXTEN_;
        if (ch == (char) cc[VERASE_] || ch == (char) cc[VKILL_] || (extended && ch == (char) cc[VWERASE_])) {
            tty_erase(tty, echo, ch);
            return 0;
        }
        if (extended && ch == (char) cc[VLNEXT_]) {
            tty->literal_next = true;
            if (lflags & ECHO_ && lflags & ECHOCTL_)
                tty_echo(tty, echo, "^\b", 2);
            return 0;
        }
        if (extended && lflags & ECHO_ && ch == (char) cc[VREPRINT_]) {
            tty_echo_char(tty, echo, ch);
            tty_echo(tty, echo, "\n", 1);
            for (size_t i = tty_line_start(tty); i < tty->bufsize; i++)
                tty_echo_char(tty, echo, tty->buf[i]);
            return 0;
        }
        bool eof = ch == (char) cc[VEOF_];
        if (eof || ch == '\n' || ch == (char) cc[VEOL_] || (extended && ch == (char) cc[VEOL2_])) {
            err = tty_make_room(tty, echo, blocking, true);
            if (err < 0)
                return err;
            if (ch == '\n') {
                if (lflags & (ECHO_ | ECHONL_))
                    tty_echo(tty, echo, "\n", 1);
            } else if (!eof && lflags & ECHO_) {
                tty_echo_char(tty, echo, ch);
            }
            // A null byte with a flag is the end of the file.
            tty_push_char(tty, eof ? '\0' : ch, true);
            *wake = true;
            return 0;
        }
    }

plain:
    err = tty_make_room(tty, echo, blocking, false);
    if (err < 0)
        return err;
    tty->literal_next = false;
    if (lflags & ECHO_) {
        if (tty->bufsize == 0 || tty->buf_flag[tty->bufsize - 1])
            tty->canon_column = tty->column;
        if (ch == '\n' && !literal)
            tty_echo(tty, echo, "\n", 1);
        else
            tty_echo_char(tty, echo, ch);
    }
    tty_push_char(tty, ch, false);
    if (!(lflags & ICANON_))
        *wake = true;
    return 0;
}

ssize_t tty_input(struct tty *tty, const char *input, size_t size, bool blocking) {
    int err = 0;
    size_t done = 0;
    sigset_t_ queue = 0; // to prevent having to lock tty->lock and pids_lock at the same time
    struct tty_echo echo = {};
    bool wake = false;

    lock(&tty->lock);
    while (done < size && err == 0) {
        // Nothing to look for in the bytes: the output of a program, on its
        // way to the master of its pty.
        if (!(tty->termios.lflags & (ISIG_ | ICANON_ | ECHO_)) &&
                !(tty->termios.iflags & (INLCR_ | IGNCR_ | ICRNL_ | ISTRIP_)) && !tty->literal_next) {
            err = tty_make_room(tty, &echo, blocking, false);
            if (err < 0)
                break;
            size_t n = tty->room - tty->bufsize;
            if (n > size - done)
                n = size - done;
            if (!tty_reserve(tty, n)) {
                n = tty->store_size - tty->bufsize;
                if (n == 0) {
                    err = _ENOMEM;
                    break;
                }
                tty_reserve(tty, n);
            }
            memcpy(tty->buf + tty->bufsize, input + done, n);
            if (tty->buf_flag != NULL)
                memset(tty->buf_flag + tty->bufsize, false, n);
            tty->bufsize += n;
            done += n;
            wake = true;
            continue;
        }
        err = tty_input_char(tty, input[done], &echo, &queue, &wake, blocking);
        if (err == 0)
            done++;
    }
    tty_input_done(tty, &echo, wake);
    pid_t_ fg_group = tty->fg_group;
    assert(tty->bufsize <= tty->room);
    unlock(&tty->lock);
    free(echo.text);

    if (fg_group != 0) {
        for (int sig = 1; sig < NUM_SIGS; sig++) {
            if (sigset_has(queue, sig))
                send_group_signal(fg_group, sig, SIGINFO_NIL);
        }
    }

    if (done > 0)
        return done;
    return err;
}

// expects bufsize <= tty->bufsize
static void tty_read_into_buf(struct tty *tty, void *buf, size_t bufsize) {
    assert(bufsize <= tty->bufsize);
    memcpy(buf, tty->buf, bufsize);
    tty->bufsize -= bufsize;
    tty->buf += bufsize;
    if (tty->buf_flag != NULL)
        tty->buf_flag += bufsize;
    if (tty->bufsize == 0)
        tty_emptied(tty);
    notify(&tty->consumed);
}

static size_t tty_canon_size(struct tty *tty) {
    bool *flag_ptr = memchr(tty->buf_flag, true, tty->bufsize);
    if (flag_ptr == NULL)
        return -1;
    return flag_ptr - tty->buf_flag + 1;
}

static bool pty_is_half_closed_master(struct tty *tty) {
    if (tty->driver != &pty_master)
        return false;

    // The master keeps the slave. Its last close wakes the master once these
    // have changed.
    struct tty *slave = tty->pty.other;
    return slave->ever_opened && (__atomic_load_n(&slave->open_fds, __ATOMIC_ACQUIRE) == 0 || slave->hung_up);
}

static bool tty_is_current(struct tty *tty) {
    // Without the group's lock: a fork holds that one when it takes tty->lock,
    // which the caller has.
    return __atomic_load_n(&current->group->tty, __ATOMIC_ACQUIRE) == tty;
}

// Linux's tty_check_change, with tty->lock held: a process of a background
// group that reads its controlling terminal (SIGTTIN), writes to it with
// TOSTOP set or changes its settings (SIGTTOU) stops with its whole group.
// A SIGTTOU it ignores or blocks lets the call go on; a SIGTTIN it ignores
// or blocks, or a group that is orphaned, fails it with EIO.
static int tty_signal_if_background(struct tty *tty, pid_t_ current_pgid, bool orphaned, int sig) {
    // you can apparently access a terminal that's not your controlling
    // terminal all you want
    if (!tty_is_current(tty))
        return 0;
    // check if we're in the foreground
    if (tty->fg_group == 0 || current_pgid == tty->fg_group)
        return 0;

    if (!background_signal_taken(sig))
        return sig == SIGTTIN_ ? _EIO : 0;
    if (orphaned)
        return _EIO;
    // To the whole process group, as Linux's tty_check_change: the rest of
    // a background pipeline stops with it (it went to the caller's process
    // alone). pids_lock comes before tty->lock.
    unlock(&tty->lock);
    send_group_signal(current_pgid, sig, SIGINFO_NIL);
    lock(&tty->lock);
    return _EINTR;
}

// What a reader that slept as the tty was hung up gets: EIO once the master is
// closed, else the end of the file, which is all that later reads get.
static int tty_end_of_sleep(struct tty *tty) {
    return tty->nameless ? _EIO : 0;
}

static ssize_t tty_read(struct fd *fd, void *buf, size_t bufsize) {
    int err = 0;
    bool was_full = false;
    struct tty *tty = fd->tty;
    lock(&pids_lock);
    lock(&tty->lock);
    // A hung-up tty reads end of file. A pty master whose slave is closed
    // reads what is left first: the wait loops below return EIO after that.
    if (tty->hung_up) {
        unlock(&pids_lock);
        goto error;
    }

    pid_t_ current_pgid = current->group->pgid;
    bool orphaned = pgrp_orphaned_locked(current_pgid);
    unlock(&pids_lock);
    err = tty_signal_if_background(tty, current_pgid, orphaned, SIGTTIN_);
    // Nothing to read is nothing to wait for.
    if (err < 0 || bufsize == 0)
        goto error;

    int bufsize_extra = 0;
    if (tty->driver == &pty_master && tty->pty.packet_mode) {
        char *cbuf = buf;
        *cbuf++ = tty->packet_flags;
        bufsize--;
        bufsize_extra++;
        buf = cbuf;
        if (tty->packet_flags != 0) {
            bufsize = 0;
            goto out;
        }

        // check again in case bufsize was 1
        if (bufsize == 0)
            goto out;
    }

    // The least it waits for and how long, as the terminal is now: time is in
    // tenths of a second. With a minimum it runs between bytes, from the
    // first one; without, it is the longest wait for any byte.
    bool lines = tty->termios.lflags & ICANON_;
    dword_t min = lines ? 1 : tty->termios.cc[VMIN_];
    dword_t time = lines ? 0 : tty->termios.cc[VTIME_];
    struct timespec timeout = {.tv_sec = time / 10, .tv_nsec = (time % 10) * 100000000};
    bool any = min == 0;
    if (any)
        min = 1;
    if (min > bufsize)
        min = bufsize;

    for (;;) {
        // Looked at each time: a program that starts to read keys, or stops,
        // changes it under one that sleeps here.
        lines = tty->termios.lflags & ICANON_;
        if (lines) {
            size_t canon_size = tty_canon_size(tty);
            if (canon_size != (size_t) -1) {
                // null byte means eof was typed
                if (tty->buf[canon_size-1] == '\0')
                    canon_size--;
                if (bufsize > canon_size)
                    bufsize = canon_size;
                break;
            }
        } else if (tty->bufsize >= min) {
            break;
        }

        err = _EIO;
        if (pty_is_half_closed_master(tty))
            goto error;
        err = tty_end_of_sleep(tty);
        if (tty->hung_up)
            goto error;
        err = 0;
        if (any && time == 0)
            goto error;
        bool some = !lines && tty->bufsize > 0;
        if (fd->flags & O_NONBLOCK_) {
            if (some)
                break;
            err = _EAGAIN;
            goto error;
        }
        bool timed = time != 0 && (any || some);
        err = wait_for(&tty->produced, &tty->lock, timed ? &timeout : NULL);
        if (err == _EINTR)
            goto error;
        if (err == _ETIMEDOUT) {
            err = 0;
            if (tty->termios.lflags & ICANON_)
                goto error;
            break;
        }
    }
    err = 0;

    was_full = !tty_takes_input(tty);
    if (bufsize > tty->bufsize)
        bufsize = tty->bufsize;
    tty_read_into_buf(tty, buf, bufsize);
    if (tty->bufsize > 0 && tty->buf[0] == '\0' && tty->buf_flag != NULL && tty->buf_flag[0]) {
        // remove the eof so the next read can succeed
        char dummy;
        tty_read_into_buf(tty, &dummy, 1);
    }

    was_full = was_full && tty_takes_input(tty);

out:
    unlock(&tty->lock);
    if (was_full)
        tty_tell_writer(tty);
    return bufsize + bufsize_extra;
error:
    unlock(&tty->lock);
    return err;
}

// tty_signal_if_background for SIGTTOU, with neither pids_lock nor tty->lock
// held.
static int tty_check_change(struct tty *tty) {
    lock(&pids_lock);
    pid_t_ current_pgid = current->group->pgid;
    bool orphaned = pgrp_orphaned_locked(current_pgid);
    unlock(&pids_lock);
    lock(&tty->lock);
    int err = tty_signal_if_background(tty, current_pgid, orphaned, SIGTTOU_);
    unlock(&tty->lock);
    return err;
}

static ssize_t tty_write(struct fd *fd, const void *buf, size_t bufsize) {
    struct tty *tty = fd->tty;
    lock(&tty->lock);
    bool tostop = tty->termios.lflags & TOSTOP_;
    unlock(&tty->lock);
    if (tostop) {
        int err = tty_check_change(tty);
        if (err < 0)
            return err;
    }

    bool blocking = !(fd->flags & O_NONBLOCK_);
    const char *text = buf;
    if (bufsize == 0) {
        lock(&tty->lock);
        bool hung_up = tty->hung_up;
        unlock(&tty->lock);
        return hung_up ? _EIO : 0;
    }
    char *changed = NULL;
    size_t done = 0, room = 0;
    int err = 0;
    while (done < bufsize) {
        lock(&tty->lock);
        if (tty->hung_up) {
            unlock(&tty->lock);
            err = _EIO;
            break;
        }
        // The driver is called without the lock, which it may take of the
        // other end of a pty.
        if (!(tty->termios.oflags & OPOST_)) {
            unlock(&tty->lock);
            err = tty->driver->ops->write(tty, text + done, bufsize - done, blocking);
            if (err > 0)
                done += err;
            break;
        }

        // How far each piece goes: as much as there is memory for and, for a
        // writer that does not wait, as the other end has room for. What is
        // written then arrives whole, and what is not is not reported.
        if (changed == NULL) {
            room = (bufsize - done) * 2 + TTY_OUTPUT_MAX;
            if (room > 1 << 17)
                room = 1 << 17;
            changed = malloc(room);
            if (changed == NULL) {
                unlock(&tty->lock);
                err = _ENOMEM;
                break;
            }
        }
        size_t most = room;
        struct tty *other = blocking ? NULL : pty_other(tty);
        if (other != NULL) {
            size_t used = __atomic_load_n(&other->bufsize, __ATOMIC_RELAXED);
            size_t left = used < other->room ? other->room - used : 0;
            if (left < most)
                most = left;
        }
        unsigned column = tty->column;
        size_t taken = 0, size = 0;
        while (done + taken < bufsize) {
            char out[TTY_OUTPUT_MAX];
            unsigned before = tty->column;
            size_t n = tty_output_char(tty, text[done + taken], out);
            if (size + n > most) {
                tty->column = before;
                break;
            }
            memcpy(changed + size, out, n);
            size += n;
            taken++;
        }
        unlock(&tty->lock);
        if (taken == 0) {
            err = _EAGAIN;
            break;
        }
        err = size == 0 ? 0 : tty->driver->ops->write(tty, changed, size, blocking);
        if (err >= 0 && (size_t) err >= size) {
            done += taken;
            continue;
        }
        // Cut short, by a signal or by another writer: count the characters
        // that went out whole.
        lock(&tty->lock);
        tty->column = column;
        size_t written = 0;
        while (err > 0) {
            char out[TTY_OUTPUT_MAX];
            unsigned before = tty->column;
            written += tty_output_char(tty, text[done], out);
            if (written > (size_t) err) {
                tty->column = before;
                break;
            }
            done++;
        }
        unlock(&tty->lock);
        break;
    }
    free(changed);
    if (done > 0)
        return done;
    return err;
}

static int tty_poll(struct fd *fd) {
    struct tty *tty = fd->tty;
    int types = POLL_WRITE;
    // Whether there is room at the other end of a pty. The master keeps the
    // slave, whose lock may be taken here; the slave has its master as long
    // as its own lock is held, and only looks at how much it holds.
    if (tty->driver == &pty_master) {
        struct tty *slave = tty->pty.other;
        lock(&slave->lock);
        if (!tty_takes_input(slave))
            types = 0;
        unlock(&slave->lock);
    }
    lock(&tty->lock);
    if (tty->driver == &pty_slave && tty->pty.other != NULL &&
            __atomic_load_n(&tty->pty.other->bufsize, __ATOMIC_RELAXED) > tty->pty.other->room - TTY_WAKEUP_ROOM)
        types = 0;
    if (tty->hung_up) {
        types |= POLL_READ | POLL_WRITE | POLL_ERR | POLL_HUP;
    } else if (pty_is_half_closed_master(tty)) {
        types |= POLL_HUP;
        if (tty->bufsize > 0)
            types |= POLL_READ;
    } else if (tty->termios.lflags & ICANON_) {
        if (tty_canon_size(tty) != (size_t) -1)
            types |= POLL_READ;
    } else {
        // A program that waits for several bytes is told once they are there.
        byte_t *cc = tty->termios.cc;
        if (tty->bufsize >= (cc[VTIME_] == 0 && cc[VMIN_] > 1 ? cc[VMIN_] : 1))
            types |= POLL_READ;
    }
    if (tty->driver == &pty_master && tty->packet_flags != 0)
        types |= POLL_PRI;
    unlock(&tty->lock);
    return types;
}

static ssize_t tty_ioctl_size(int cmd) {
    switch (cmd) {
        case TCGETS_: case TCSETS_: case TCSETSF_: case TCSETSW_:
            return sizeof(struct termios_);
        case TCGETS2_: case TCSETS2_: case TCSETSW2_: case TCSETSF2_:
            return sizeof(struct termios2_);
        case TCGETA_: case TCSETA_: case TCSETAF_: case TCSETAW_:
            return sizeof(struct termio_);
        case TIOCGWINSZ_: case TIOCSWINSZ_:
            return sizeof(struct winsize_);
        case TIOCGPGRP_: case TIOCSPGRP_:
        case TIOCSPTLCK_: case TIOCGPTLCK_: case TIOCGPTN_:
        case TIOCPKT_: case TIOCGPKT_:
        case FIONREAD_: case TIOCOUTQ_: case TIOCGSID_:
        case TIOCGETD_: case TIOCSETD_:
            return sizeof(dword_t);
        case TCFLSH_: case TIOCSCTTY_: case TCSBRK_: case TCSBRKP_: case TCXONC_:
        case TIOCEXCL_: case TIOCNXCL_: case TIOCNOTTY_: case TIOCGPTPEER_:
            return 0;
    }
    // None there is, which tty_ioctl tells apart from a terminal that is gone.
    return 0;
}

// The terminal of a pty, which job control is about, whichever end the call is
// made on. The master, which the caller has open, keeps it.
static struct tty *tty_terminal(struct tty *tty) {
    return tty->driver == &pty_master ? tty->pty.other : tty;
}

// With neither pids_lock nor tty->lock held, as the next two.
static int tiocsctty(struct tty *tty, int force, bool readable) {
    int err = 0;
    lock(&pids_lock);
    lock(&tty->lock);
    if (tty->hung_up) {
        err = _EIO;
        goto out;
    }
    // do nothing if this is already our controlling tty
    if (current->group->sid == current->tgid && current->group->sid == tty->session)
        goto out;
    // must lead its session, and must not already have a tty
    if (current->group->sid != current->tgid || current->group->tty != NULL) {
        err = _EPERM;
        goto out;
    }

    if (tty->session) {
        if (force == 1 && superuser()) {
            // steal it
            // A session whose processes are all gone has no pid left.
            struct pid *pid = pid_get(tty->session);
            struct tgroup *tgroup;
            if (pid != NULL) {
                list_for_each_entry(&pid->session, tgroup, session) {
                    lock(&tgroup->lock);
                    if (tgroup->tty == tty) {
                        tgroup->tty = NULL;
                        tty->refcount--;
                    }
                    unlock(&tgroup->lock);
                }
            }
        } else {
            err = _EPERM;
            goto out;
        }
    }

    // One that may only be written to is not taken, as on Linux.
    if (!readable && !superuser()) {
        err = _EPERM;
        goto out;
    }
    tty_set_controlling(current->group, tty);
out:
    unlock(&tty->lock);
    unlock(&pids_lock);
    return err;
}

static int tiocspgrp(struct tty *tty, pid_t_ pgid) {
    lock(&pids_lock);
    bool is_current = tty_is_current(tty); // which pids_lock keeps
    lock(&tty->lock);
    pid_t_ sid = current->group->sid;
    int err = 0;
    if (tty->hung_up || !is_current || sid != tty->session) {
        err = _ENOTTY;
        goto out;
    }
    // The new foreground group has to be one of this session. As on Linux,
    // the id of a process that leads no group is taken too.
    struct pid *pid = pgid > 0 ? pid_get(pgid) : NULL;
    struct tgroup *group = NULL;
    if (pid != NULL && !list_empty(&pid->pgroup))
        group = list_first_entry(&pid->pgroup, struct tgroup, pgroup);
    else if (pid != NULL && pid->task != NULL)
        group = pid->task->group;
    if (pgid < 0)
        err = _EINVAL;
    else if (group == NULL)
        err = _ESRCH;
    else if (group->sid != sid)
        err = _EPERM;
    else
        tty->fg_group = pgid;
out:
    unlock(&tty->lock);
    unlock(&pids_lock);
    return err;
}

// A process gives up its terminal. If it leads the session, so does every
// other process of it, and the foreground group is told as by a hang-up.
static int tiocnotty(struct tty *tty) {
    if (!tty_is_current(tty))
        return _ENOTTY;
    lock(&pids_lock);
    pid_t_ sid = current->group->sid, fg_group = 0;
    if (sid == current->tgid) {
        lock(&tty->lock);
        fg_group = tty->fg_group;
        unlock(&tty->lock);
        session_drop_tty(sid);
    } else {
        lock(&current->group->lock);
        bool had = current->group->tty == tty;
        if (had)
            current->group->tty = NULL;
        unlock(&current->group->lock);
        if (had) {
            lock(&ttys_lock);
            tty_release(tty);
            unlock(&ttys_lock);
        }
    }
    unlock(&pids_lock);
    if (fg_group != 0) {
        // By the caller, as on Linux, and so only if it may.
        kill_process_group(fg_group, SIGHUP_);
        kill_process_group(fg_group, SIGCONT_);
    }
    return 0;
}

// The signal of a key typed at the master, whether or not the terminal takes
// such keys now.
static int tiocsig(struct tty *master, int sig) {
    if (sig != SIGINT_ && sig != SIGQUIT_ && sig != SIGTSTP_)
        return _EINVAL;
    struct tty *tty = tty_terminal(master);
    lock(&tty->lock);
    pid_t_ fg_group = tty->fg_group;
    unlock(&tty->lock);
    if (fg_group != 0)
        send_group_signal(fg_group, sig, SIGINFO_NIL);
    return 0;
}

static int tiocgpgrp(struct tty *tty, pid_t_ *fg_group) {
    int err = 0;
    struct tty *slave = tty_terminal(tty);
    if (slave != tty) {
        lock(&slave->lock);
    }

    if (tty == slave && (!tty_is_current(slave) || slave->fg_group == 0)) {
        err = _ENOTTY;
        goto error_no_ctrl_tty;
    }
    *fg_group = slave->fg_group;
    STRACE("tty group = %d\n", slave->fg_group);

error_no_ctrl_tty:
    if (slave != tty)
        unlock(&slave->lock);
    return err;
}

// The speeds a terminal's flags name, in the order of their numbers: 0 to 15,
// then 0010001 and up.
static const dword_t tty_speeds[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400,
    57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000,
};

static dword_t tty_speed(dword_t flags, dword_t other) {
    flags &= CBAUD_;
    if (flags == BOTHER_)
        return other;
    unsigned n = flags & BOTHER_ ? (flags & ~BOTHER_) + 15 : flags;
    return n < sizeof(tty_speeds) / sizeof(tty_speeds[0]) ? tty_speeds[n] : 38400;
}

// Puts new settings in place. Input that is waiting changes with them, as on
// Linux: what was typed ahead of a program in raw mode is a line for the next
// one that reads lines, and a line that has not ended can be read in raw mode.
// Returns whether readers are to be told of input (tty_ioctl does).
static bool tty_set_termios(struct tty *tty, const struct termios_ *termios) {
    bool changed = (tty->termios.lflags ^ termios->lflags) & ICANON_;
    tty->termios = *termios;
    dword_t input = (termios->cflags >> IBSHIFT_) & CBAUD_;
    tty->output_speed = tty_speed(termios->cflags, tty->output_speed);
    tty->input_speed = input == 0 ? tty->output_speed : tty_speed(input, tty->input_speed);
    if (!changed)
        return false;
    tty->literal_next = false;
    memset(tty->buf_flag, false, tty->bufsize);
    if (tty->bufsize == 0)
        return false;
    if (termios->lflags & ICANON_)
        tty->buf_flag[tty->bufsize - 1] = true;
    return true;
}

static void tty_flush_input(struct tty *tty) {
    tty_emptied(tty);
    notify(&tty->consumed);
}

// These ioctls are separated out because they have to operate on the slave
// side of a pseudoterminal pair even if the master is specified
// *winch_group gets the group that TIOCSWINSZ must send SIGWINCH, and *readable
// whether the readers of the slave side must be woken. Neither is done here:
// in_tty is locked, and waking takes the locks of polls that wait for it.
static int tty_mode_ioctl(struct tty *in_tty, int cmd, void *arg, pid_t_ *winch_group, bool *readable) {
    int err = 0;
    struct tty *tty = in_tty;
    if (in_tty->driver == &pty_master) {
        tty = in_tty->pty.other;
        lock(&tty->lock);
    }

    switch (cmd) {
        case TCGETS_:
            *(struct termios_ *) arg = tty->termios;
            break;
        case TCSETSF_:
            tty_flush_input(tty);
            fallthrough;
        case TCSETSW_:
            // we have no output buffer currently
        case TCSETS_:
            *readable = tty_set_termios(tty, arg);
            break;

        // The same with the speeds as numbers.
        case TCGETS2_:
            *(struct termios2_ *) arg = (struct termios2_) {
                .termios = tty->termios, .input_speed = tty->input_speed, .output_speed = tty->output_speed,
            };
            break;
        case TCSETSF2_:
            tty_flush_input(tty);
            fallthrough;
        case TCSETSW2_:
        case TCSETS2_: {
            const struct termios2_ *new = arg;
            tty->input_speed = new->input_speed;
            tty->output_speed = new->output_speed;
            *readable = tty_set_termios(tty, &new->termios);
            break;
        }

        case TCGETA_: {
            struct termio_ old = {
                .iflags = tty->termios.iflags, .oflags = tty->termios.oflags,
                .cflags = tty->termios.cflags, .lflags = tty->termios.lflags,
                .line = tty->termios.line,
            };
            memcpy(old.cc, tty->termios.cc, sizeof(old.cc));
            *(struct termio_ *) arg = old;
            break;
        }
        case TCSETAF_:
            tty_flush_input(tty);
            fallthrough;
        case TCSETAW_:
        case TCSETA_: {
            // It has the low half of each word only.
            const struct termio_ *new = arg;
            struct termios_ changed = tty->termios, *termios = &changed;
            termios->iflags = (termios->iflags & 0xffff0000) | new->iflags;
            termios->oflags = (termios->oflags & 0xffff0000) | new->oflags;
            termios->cflags = (termios->cflags & 0xffff0000) | new->cflags;
            termios->lflags = (termios->lflags & 0xffff0000) | new->lflags;
            termios->line = new->line;
            memcpy(termios->cc, new->cc, sizeof(new->cc));
            *readable = tty_set_termios(tty, termios);
            break;
        }

        // Nothing waits to be sent, and there is no line to break.
        case TCSBRK_: case TCSBRKP_: case TIOCSBRK_: case TIOCCBRK_:
        case TIOCEXCL_: case TIOCNXCL_:
            break;
        case TCXONC_:
            if ((uintptr_t) arg > 3)
                err = _EINVAL;
            break;
        case TIOCOUTQ_:
            *(dword_t *) arg = 0;
            break;
        case TIOCGETD_:
            *(dword_t *) arg = 0; // N_TTY, the only line discipline
            break;
        case TIOCSETD_:
            if (*(dword_t *) arg != 0)
                err = _EINVAL;
            break;
        case TIOCGSID_:
            if (tty == in_tty && (!tty_is_current(tty) || tty->session == 0))
                err = _ENOTTY;
            else if (tty->session == 0)
                err = _ENOTTY;
            else
                *(dword_t *) arg = tty->session;
            break;

        case TIOCGWINSZ_:
            *(struct winsize_ *) arg = tty->winsize;
            break;
        case TIOCSWINSZ_:
            // tty_ioctl sends the SIGWINCH once the ttys are unlocked.
            *winch_group = tty_set_winsize(tty, *(struct winsize_ *) arg);
            break;

        default:
            err = _ENOTTY;
            break;
    }

    if (in_tty->driver == &pty_master)
        unlock(&tty->lock);
    return err;
}

static int tty_ioctl(struct fd *fd, int cmd, void *arg) {
    int err = 0;
    bool flushed = false, readable = false;
    pid_t_ winch_group = 0;
    struct tty *tty = fd->tty;
    // Changes to the terminal from a background group, as Linux checks
    // them: the settings and the foreground group on the terminal side of
    // a pty pair, the rest on the side named, which for a master is none.
    switch (cmd) {
        case TCSETS_: case TCSETSW_: case TCSETSF_: case TIOCSPGRP_:
        case TCSETA_: case TCSETAW_: case TCSETAF_:
        case TCSETS2_: case TCSETSW2_: case TCSETSF2_:
            err = tty_check_change(tty_terminal(tty));
            break;
        case TCSBRK_: case TCSBRKP_: case TIOCSBRK_: case TIOCCBRK_:
        case TIOCSETD_: case TCXONC_: case TCFLSH_:
            err = tty_check_change(tty);
            break;
    }
    if (err < 0)
        return cmd == TIOCSPGRP_ && err == _EIO ? _ENOTTY : err;
    // These take locks that come before the tty's.
    if (cmd == TIOCNOTTY_)
        return tiocnotty(tty);
    if (cmd == TIOCSCTTY_)
        return tiocsctty(tty_terminal(tty), (uintptr_t) arg, (fd->flags & O_ACCMODE_) != O_WRONLY_);
    if (cmd == TIOCSPGRP_)
        return tiocspgrp(tty_terminal(tty), *(pid_t_ *) arg);
    if (cmd == TIOCSIG_ && tty->driver == &pty_master)
        return tiocsig(tty, (int) (uintptr_t) arg);
    if (cmd == TIOCGPTPEER_)
        return tty->driver == &pty_master ? pty_open_peer(tty, (int) (uintptr_t) arg) : _ENOTTY;
    lock(&tty->lock);
    if (tty->hung_up) {
        unlock(&tty->lock);
        return _EIO;
    }

    switch (cmd) {
        case TCFLSH_:
            // only input flushing is currently useful
            switch ((uintptr_t) arg) {
                case TCIFLUSH_:
                case TCIOFLUSH_:
                    tty_flush_input(tty);
                    flushed = true;
                    break;
                case TCOFLUSH_:
                    break;
                default:
                    err = _EINVAL;
                    break;
            };
            break;

        case TIOCGPGRP_:
            err = tiocgpgrp(tty, (pid_t_ *) arg);
            break;

        case FIONREAD_:
            // In canonical mode, the lines that have ended, without the
            // marks of an end of file.
            *(dword_t *) arg = tty->bufsize;
            if (tty->termios.lflags & ICANON_) {
                size_t end = tty_line_start(tty);
                *(dword_t *) arg = end;
                for (size_t i = 0; i < end; i++)
                    if (tty->buf_flag[i] && tty->buf[i] == '\0')
                        --*(dword_t *) arg;
            }
            break;

        default:
            err = tty_mode_ioctl(tty, cmd, arg, &winch_group, &readable);
            if (err == _ENOTTY && tty->driver->ops->ioctl)
                err = tty->driver->ops->ioctl(tty, cmd, arg);
    }

    // SIGWINCH needs pids_lock, which is never taken with a tty locked.
    unlock(&tty->lock);
    if (winch_group != 0)
        send_group_signal(winch_group, SIGWINCH_, SIGINFO_NIL);
    if (flushed)
        tty_tell_writer(tty);
    if (readable) {
        // The master, which the caller has open, keeps the other side.
        struct tty *terminal = tty_terminal(tty);
        lock(&terminal->lock);
        tty_input_wakeup(terminal);
        unlock(&terminal->lock);
    }
    return err;
}

pid_t_ tty_set_winsize(struct tty *tty, struct winsize_ winsize) {
    if (memcmp(&tty->winsize, &winsize, sizeof(winsize)) == 0)
        return 0;
    tty->winsize = winsize;
    return tty->fg_group;
}

void tty_resize(struct tty *tty, struct winsize_ winsize) {
    lock(&tty->lock);
    pid_t_ fg_group = tty_set_winsize(tty, winsize);
    unlock(&tty->lock);
    if (fg_group != 0)
        send_group_signal(fg_group, SIGWINCH_, SIGINFO_NIL);
}

void tty_wake(struct tty *tty, int events) {
    notify(&tty->produced);
    tty_poll_wakeup(tty, events);
}

void tty_hangup(struct tty *tty) {
    tty->hung_up = true;
    // Wake up any threads blocked in tty_read via condvar.
    notify(&tty->produced);
    // Wake up poll waiters directly,
    // avoiding poll_wakeup which acquires fd->poll_lock and can deadlock
    // when called from [Terminal destroy] on the main thread during exit.
    unlock(&tty->lock);
    struct fd *fd;
    lock(&tty->fds_lock);
    list_for_each_entry(&tty->fds, fd, tty_other_fds) {
        // Use trylock to avoid blocking — if we can't get poll_lock,
        // the poll loop's 1-second timeout will pick up hung_up anyway.
        if (pthread_mutex_trylock(&fd->poll_lock.m) == 0) {
            struct poll_fd *poll_fd;
            list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
                struct poll *poll = poll_fd->poll;
                if (pthread_mutex_trylock(&poll->lock.m) == 0) {
                    poll_notify_locked(poll);
                    unlock(&poll->lock);
                }
            }
            unlock(&fd->poll_lock);
        }
    }
    unlock(&tty->fds_lock);
    lock(&tty->lock);
}

struct dev_ops tty_dev = {
    .open = tty_device_open,
    .fd.close = tty_close,
    .fd.read = tty_read,
    .fd.write = tty_write,
    .fd.poll = tty_poll,
    .fd.ioctl_size = tty_ioctl_size,
    .fd.ioctl = tty_ioctl,
};
