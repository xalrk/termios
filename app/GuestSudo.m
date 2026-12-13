// sudo: runs one command as root once the device owner approves it.
//
// /usr/local/bin/sudo is handled here, on the guest thread of the task that
// executed it. The approval is the admin capability of the guest permission
// policy: the consent prompt shows the exact command, then Face ID, Touch ID
// or the passcode. Only then does the kernel give this task the ids of root
// and execute the command in it (native_offload_handler_then_exec): there is
// no setuid helper and no message a guest program could forge, and a task
// that is traced never gets root. A failed or cancelled Face ID falls back to
// the device passcode in the system's sheet; a refusal there ends it. Only
// with admin Off does sudo hand over to doas, which asks for the Linux
// password, and only then does the doas rule exist: the app writes and
// removes /etc/doas.d/termios.conf as the setting changes
// (guest_sudo_sync_password_route). See docs/manual/linux.md and SECURITY.md.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import <Foundation/Foundation.h>
#include <stdatomic.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "GuestPure.h"
#include "LinuxUserCore.h"
#include "NativeProgram.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/native_offload.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/stat.h"
#include "fs/devices.h"
#include "fs/tty.h"
#include "GuestSudoChecks.h"
#include "GuestAppWrites.h"
#include "kernel/init.h"
#import "Terminal.h"
#import "TerminalSessions.h"
#import "SceneDelegate.h"

// The driver of Termios's own tabs (app/Terminal.m): a pseudo-terminal whose
// other end is a tab on the screen, not a program.
extern struct tty_driver ios_pty_driver;

#define SUDO_DOAS "/usr/bin/doas"

// Set while the doas rule could not be removed although the password route
// is closed: sudo refuses until a later sync removes it.
static atomic_bool password_rule_stuck;

static const char sudo_usage[] =
    "usage: sudo [-n] [-u root] COMMAND [ARG...]\n"
    "       sudo [-n] -i | -s [COMMAND [ARG...]]\n"
    "       sudo -h | -V | -l | -k\n";

static const char sudo_help[] =
    "Runs one command as root. Termios shows the command and asks for Face ID,\n"
    "Touch ID or the device passcode. Only with \"Administrator commands\" Off in\n"
    "Settings > Permissions does doas ask for your Linux password instead. In\n"
    "safe mode sudo refuses.\n"
    "\n"
    "  -i         root's login shell, in /root (with COMMAND: run it there)\n"
    "  -s         root's shell in this folder (with COMMAND: run it there)\n"
    "  -n         fail instead of asking\n"
    "  -u root    accepted; other users are not supported\n"
    "  -k         accepted: there are no lasting approvals, each command asks\n"
    "  -l         say what this user may run\n"
    "  -E -H -P -S  accepted and ignored: the environment is always reset\n";

// One field of the /etc/passwd line of the user with uid (by number) or of
// name, or nil.
static NSString *passwd_field(NSString *name, long uid, NSUInteger field) {
    NSData *data = guest_read_file("/etc/passwd", 1 << 20, NULL);
    NSString *text = data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@":"];
        if (fields.count < 7)
            continue;
        BOOL match = name != nil ? [fields[0] isEqualToString:name] :
            (fields[2].length > 0 && fields[2].longLongValue == uid);
        if (match)
            return fields[field];
    }
    return nil;
}

static NSString *root_shell(void) {
    NSString *shell = passwd_field(@"root", 0, 6);
    if (shell.length == 0 || ![shell hasPrefix:@"/"] || !guest_exists(shell.fileSystemRepresentation))
        shell = @"/bin/sh";
    return shell;
}

static bool executable(NSString *path) {
    struct statbuf stat;
    if (generic_statat(AT_PWD, path.fileSystemRepresentation, &stat, true) < 0)
        return false;
    return S_ISREG(stat.mode) && (stat.mode & 0111);
}

static NSString *guest_cwd(void) {
    char buffer[MAX_PATH];
    struct fd *pwd = NULL;
    if (current->fs != NULL) {
        lock(&current->fs->lock);
        if (current->fs->pwd != NULL)
            pwd = fd_retain(current->fs->pwd);
        unlock(&current->fs->lock);
    }
    if (pwd == NULL)
        return @"/";
    int err = generic_getpath(pwd, buffer);
    fd_close(pwd);
    NSString *path = err < 0 ? nil : @(buffer);
    return path ?: @"/";
}

// The absolute path of the program a command names: a name with a slash as
// it is (relative to the working folder), any other name in the secure path
// only, never in the caller's PATH.
static NSString *resolve_command(const char *name, NSString *cwd) {
    if (name[0] == '\0')
        return nil;
    if (strchr(name, '/') != NULL) {
        NSString *path = name[0] == '/' ? @(name) : [NSString stringWithFormat:@"%@/%s",
                [cwd isEqualToString:@"/"] ? @"" : cwd, name];
        return executable(path) ? path : nil;
    }
    for (NSString *dir in [@SUDO_SECURE_PATH componentsSeparatedByString:@":"]) {
        NSString *path = [NSString stringWithFormat:@"%@/%s", dir, name];
        if (executable(path))
            return path;
    }
    return nil;
}

// Quotes an argument for sh -c.
static NSString *shell_quote(NSString *argument) {
    return [NSString stringWithFormat:@"'%@'", [argument stringByReplacingOccurrencesOfString:@"'"
            withString:@"'\\''"]];
}

// The environment of a command run as root: the caller's terminal and
// language settings, nothing else of it.
static NSArray<NSString *> *root_environment(NSString *shell, NSString *user, long uid, long gid,
        NSString *display) {
    static const char *const names[] = {
        "TERM", "COLORTERM", "COLORFGBG", "LANG", "LANGUAGE", "TZ", "COLUMNS", "LINES", "DISPLAY",
        "TERM_PROGRAM", "TERM_PROGRAM_VERSION", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "LC_COLLATE",
        "LC_NUMERIC", "LC_TIME", "LC_MONETARY",
    };
    NSMutableArray<NSString *> *environment = [NSMutableArray array];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = native_offload_handler_getenv(names[i]);
        if (value == NULL)
            continue;
        NSString *variable = [NSString stringWithFormat:@"%s=%s", names[i], value];
        if (sudo_env_kept(variable.UTF8String))
            [environment addObject:variable];
    }
    [environment addObjectsFromArray:@[
        @"HOME=/root", @"USER=root", @"LOGNAME=root", @"PATH=" SUDO_SECURE_PATH,
        [@"SHELL=" stringByAppendingString:shell],
        [@"SUDO_USER=" stringByAppendingString:user],
        [NSString stringWithFormat:@"SUDO_UID=%ld", uid],
        [NSString stringWithFormat:@"SUDO_GID=%ld", gid],
        [@"SUDO_COMMAND=" stringByAppendingString:display],
    ]];
    return environment;
}

// The caller's environment for doas, which resets it itself.
static NSArray<NSString *> *caller_environment(void) {
    static const char *const names[] = {
        "TERM", "COLORTERM", "LANG", "LC_ALL", "LC_CTYPE", "TZ", "PATH", "HOME", "USER", "LOGNAME", "SHELL",
    };
    NSMutableArray<NSString *> *environment = [NSMutableArray array];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = native_offload_handler_getenv(names[i]);
        if (value != NULL)
            [environment addObject:[NSString stringWithFormat:@"%s=%s", names[i], value]];
    }
    return environment;
}

// Hands the task to path once the handler returns. Returns the handler's
// status.
static int then_exec(NSString *path, NSArray<NSString *> *argv, NSArray<NSString *> *envp, bool as_root,
        int stderr_fd) {
    const char *args[argv.count + 1];
    for (NSUInteger i = 0; i < argv.count; i++)
        args[i] = argv[i].UTF8String;
    args[argv.count] = NULL;
    const char *env[envp.count + 1];
    for (NSUInteger i = 0; i < envp.count; i++)
        env[i] = envp[i].UTF8String;
    env[envp.count] = NULL;
    if (native_offload_handler_then_exec(path.fileSystemRepresentation, args, env, as_root) != 0) {
        guest_printf(stderr_fd, "sudo: cannot start %s\n", path.UTF8String);
        return 1;
    }
    return 0;
}

// The longest row a prompt shows whole (CONSENT_DETAIL_CHARS in
// GuestConsent.m), in characters once escaped.
enum { kSudoShownMax = 400 };

// Whether the prompt shows this row whole: rows longer than the prompt's
// limit once escaped lose their middle there.
static bool sudo_shown_whole(NSString *row) {
    char *cut = guest_display_escape(row.UTF8String, kSudoShownMax);
    char *whole = guest_display_escape(row.UTF8String, SIZE_MAX / 2);
    bool same = cut != NULL && whole != NULL && strcmp(cut, whole) == 0;
    free(cut);
    free(whole);
    return same;
}

// Which program asks: its name, process id, its parent's name and its
// terminal, as "node (pid 812, parent bash, /dev/pts/1)". The names are
// what the programs call themselves (a program may set its own).
static NSString *sudo_asked_by(void) {
    char comm[17] = "", parent[17] = "";
    pid_t_ pid;
    int major = -1, num = -1;
    lock(&pids_lock);
    pid = current->tgid;
    memcpy(comm, current->comm, 16);
    struct task *leader = current->group->leader;
    if (leader != NULL && leader->parent != NULL)
        memcpy(parent, leader->parent->comm, 16);
    lock(&current->group->lock);
    if (current->group->tty != NULL) {
        major = current->group->tty->driver->major;
        num = current->group->tty->num;
    }
    unlock(&current->group->lock);
    unlock(&pids_lock);
    comm[16] = parent[16] = '\0';
    NSString *terminal = @"no terminal";
    if (major == TTY_PSEUDO_SLAVE_MAJOR)
        terminal = [NSString stringWithFormat:@"/dev/pts/%d", num];
    else if (major >= 0)
        terminal = [NSString stringWithFormat:@"tty %d:%d", major, num];
    NSString *name = [[NSString alloc] initWithBytes:comm length:strlen(comm) encoding:NSUTF8StringEncoding] ?: @"?";
    NSString *parentName = [[NSString alloc] initWithBytes:parent length:strlen(parent)
            encoding:NSUTF8StringEncoding] ?: @"?";
    return [NSString stringWithFormat:@"%@ (pid %d, parent %@, %@)", name, (int) pid,
            parentName.length > 0 ? parentName : @"none", terminal];
}

// The terminal a request comes from, as the kernel knows it: no program can
// name itself into another one. A request typed in a Termios tab comes from
// that tab's foreground process group; one from another pseudo-terminal
// (tmux, ssh, script) or from the background was not necessarily typed by the
// owner.
struct sudo_terminal {
    bool has_tty;      // the process has a controlling terminal
    bool app_tab;      // and it is one of Termios's tabs
    bool foreground;   // and the process is in its foreground group
    int major, num;
    pid_t_ sid;
    __strong Terminal *terminal; // the tab's terminal, for app_tab
};

static struct sudo_terminal sudo_terminal_now(void) {
    struct sudo_terminal t = {.major = -1, .num = -1};
    lock(&pids_lock);
    lock(&current->group->lock);
    pid_t_ pgid = current->group->pgid;
    t.sid = current->group->sid;
    struct tty *tty = current->group->tty;
    if (tty != NULL) {
        lock(&ttys_lock);
        lock(&tty->lock);
        t.has_tty = true;
        t.major = tty->driver->major;
        t.num = tty->num;
        t.foreground = tty->fg_group == pgid && tty->session == t.sid && !tty->hung_up;
        t.app_tab = tty->driver == &ios_pty_driver && tty->data != NULL;
        if (t.app_tab)
            t.terminal = (__bridge Terminal *) tty->data;
        unlock(&tty->lock);
        unlock(&ttys_lock);
    }
    unlock(&current->group->lock);
    unlock(&pids_lock);
    return t;
}

// The tab's place in its window's strip ("tab 2 of 3"), or nil. Tab titles
// are left out: a program can set them. on_screen: whether it is the tab
// shown now, which only the app knows and no guest program can change.
static NSString *sudo_tab_place(Terminal *terminal, bool *on_screen) {
    *on_screen = false;
    NSUUID *uuid = terminal.uuid;
    if (uuid == nil)
        return nil;
    __block NSString *place = nil;
    __block bool shown = false;
    void (^find)(void) = ^{
        shown = [currentTerminalViewController.terminal.uuid isEqual:uuid];
        NSArray<TerminalSession *> *group = [TerminalSessionRegistry groupContainingTerminalUUID:uuid];
        for (NSUInteger i = 0; i < group.count; i++) {
            if ([group[i].terminal.uuid isEqual:uuid])
                place = [NSString stringWithFormat:@"tab %lu of %lu", (unsigned long) i + 1,
                        (unsigned long) group.count];
        }
    };
    if (NSThread.isMainThread)
        find();
    else
        dispatch_sync(dispatch_get_main_queue(), find);
    *on_screen = shown;
    return place;
}

// The prompt's "Typed in" row. on_screen: whether the request comes from the
// tab shown now (false for anything that is not a tab).
static NSString *sudo_typed_in(const struct sudo_terminal *t, bool stdin_tty, bool *on_screen) {
    *on_screen = false;
    NSString *where;
    NSString *device = t->major == TTY_PSEUDO_SLAVE_MAJOR ? [NSString stringWithFormat:@"/dev/pts/%d", t->num] :
            [NSString stringWithFormat:@"tty %d:%d", t->major, t->num];
    if (!t->has_tty) {
        where = @"NOT a Termios tab: a program with no terminal";
    } else if (!t->app_tab) {
        where = [NSString stringWithFormat:@"NOT a Termios tab: %@ belongs to another program (tmux, ssh, script)",
                device];
    } else {
        NSString *place = sudo_tab_place(t->terminal, on_screen) ?: @"a Termios tab";
        where = t->foreground ? [NSString stringWithFormat:@"%@ (%@), its foreground program", place, device] :
                [NSString stringWithFormat:@"%@ (%@), but by a program in the BACKGROUND", place, device];
    }
    if (!stdin_tty)
        where = [where stringByAppendingString:@"; its input is not the keyboard"];
    return where;
}

// The scope a lasting approval would have: one Termios tab and its session,
// for its foreground program only; nil: none. The admin capability has no
// "once per session" level (GuestPolicyCore.c), so no approval lasts; the
// scope stays as a second lock.
static NSString *sudo_scope(const struct sudo_terminal *t) {
    if (!t->app_tab || !t->foreground)
        return nil;
    return [NSString stringWithFormat:@"tab %d:%d sid %d", t->major, t->num, (int) t->sid];
}

static bool sudo_changeable(NSString *path) {
    return guest_sudo_path_changeable(path.fileSystemRepresentation);
}

static bool sudo_same_file(NSString *path, const struct statbuf *before) {
    struct statbuf now;
    return generic_statat(AT_PWD, path.fileSystemRepresentation, &now, true) == 0 && now.dev == before->dev &&
            now.inode == before->inode;
}

static int sudo_main(void *context, const char *guest_file, int argc, char **argv, int stdin_fd, int stdout_fd,
        int stderr_fd) {
    (void) context;
    (void) guest_file;
    (void) stdin_fd;
    @autoreleasepool {
        struct sudo_args args = sudo_parse(argc, argv);
        switch (args.mode) {
        case SUDO_HELP:
            guest_printf(stdout_fd, "%s\n%s", sudo_usage, sudo_help);
            return 0;
        case SUDO_VERSION:
            guest_printf(stdout_fd, "Termios sudo 1 (approval on the device; doas for the password when approval is Off)\n");
            return 0;
        case SUDO_USAGE:
            guest_printf(stderr_fd, "sudo: %s\n%s", args.error, sudo_usage);
            return 1;
        case SUDO_NOTHING:
            // -k and -v: there is no lasting approval to end or refresh;
            // each command asks.
            guest_policy_end_session_grants();
            return 0;
        case SUDO_LIST:
            guest_printf(stdout_fd, "%s may run any command as root with sudo, %s.\n",
                    (passwd_field(nil, (long) current->uid, 0) ?: @"This user").UTF8String,
                    guest_policy_password_route_now() ?
                            "with the password through doas (approval on this device is Off)" :
                            "each approved on this device");
            return 0;
        default:
            break;
        }

        // Arguments become NSStrings below: text that is not UTF-8 is refused
        // here rather than lost there.
        for (int i = 0; i < argc; i++) {
            if (argv[i] == NULL || @(argv[i]) == nil) {
                guest_printf(stderr_fd, "sudo: arguments must be UTF-8 text\n");
                return 1;
            }
        }
        long uid = (long) current->uid, gid = (long) current->gid;
        NSString *user = passwd_field(nil, uid, 0) ?: [NSString stringWithFormat:@"%ld", uid];
        NSString *cwd = guest_cwd();
        NSString *shell = root_shell();
        NSString *path;
        NSMutableArray<NSString *> *command = [NSMutableArray array];
        NSMutableArray<NSString *> *extra = [NSMutableArray array];
        for (int i = args.command; i < argc; i++)
            [extra addObject:@(argv[i])];
        if (args.mode == SUDO_COMMAND) {
            path = resolve_command(argv[args.command], cwd);
            if (path == nil) {
                guest_printf(stderr_fd, "sudo: %s: command not found\n", argv[args.command]);
                return 1;
            }
            [command addObjectsFromArray:extra];
        } else {
            // root's shell; -i starts in root's home as a login shell, and a
            // command is run by that shell, as sudo does.
            path = shell;
            NSMutableArray<NSString *> *quoted = [NSMutableArray array];
            for (NSString *word in extra)
                [quoted addObject:shell_quote(word)];
            if (args.mode == SUDO_LOGIN) {
                [command addObjectsFromArray:@[shell, @"-c", @"cd || exit 1; exec \"$0\" -l \"$@\"", shell]];
                if (quoted.count > 0)
                    [command addObjectsFromArray:@[@"-c", [quoted componentsJoinedByString:@" "]]];
            } else {
                [command addObject:shell];
                if (quoted.count > 0)
                    [command addObjectsFromArray:@[@"-c", [quoted componentsJoinedByString:@" "]]];
            }
        }
        // What the prompt shows: the command as typed for a program, the
        // shell and its command otherwise. The prompt shows it whole or not
        // at all (whole says which).
        char display[4096];
        bool whole = true;
        int shown_count = (int) (args.mode == SUDO_COMMAND ? argc - args.command : extra.count);
        if (args.mode == SUDO_COMMAND || shown_count > 0) {
            whole = sudo_display_command_whole(shown_count, argv + args.command, display, kSudoShownMax + 1);
            if (!whole)
                sudo_display_command(shown_count, argv + args.command, display, sizeof(display));
        } else {
            snprintf(display, sizeof(display), "%s (%s)", shell.UTF8String,
                    args.mode == SUDO_LOGIN ? "root login shell" : "root shell");
        }
        NSString *displayed = @(display);
        // sudo -k COMMAND: accepted; no approval lasts, so the command is
        // asked for anyway.
        if (args.drop_grant)
            guest_policy_end_session_grants();

        // Root already: nothing to approve.
        if (current->euid == 0)
            return then_exec(path, command, root_environment(shell, user, uid, gid, displayed), false, stderr_fd);
        if (current->ptrace.traced || current->no_new_privs) {
            guest_printf(stderr_fd, "sudo: refused: this program is traced or may not raise its ids\n");
            return 1;
        }

        // Safe mode turns every capability off, but never opens the
        // password route: sudo refuses.
        if (guest_policy_safe_mode()) {
            guest_printf(stderr_fd, "sudo: refused: Termios is in safe mode (Settings > Permissions)\n");
            return 1;
        }
        if (atomic_load(&password_rule_stuck)) {
            guest_printf(stderr_fd, "sudo: refused: the doas rule (%s) could not be removed while approval on this "
                    "device is on\n", GUEST_DOAS_RULE);
            return 1;
        }
        bool password_route = guest_policy_password_route_now();
        int status = GUEST_EXIT_DENIED;
        struct sudo_terminal terminal = sudo_terminal_now();
        if (!password_route) {
            guest_policy_set_scope(sudo_scope(&terminal).UTF8String);
            bool allowed_now = guest_policy_allowed_now(GUEST_CAP_ADMIN, "");
            guest_policy_set_scope(NULL);
            if (args.non_interactive && !allowed_now) {
                guest_printf(stderr_fd, "sudo: a password is required\n");
                return 1;
            }
            // Approval is for the command shown: one too long to show in
            // full is refused, never shown in part.
            NSString *first = [@"Run as administrator: " stringByAppendingString:guest_clean_line(displayed, 0)];
            if (!whole || !sudo_shown_whole(first)) {
                guest_printf(stderr_fd, "sudo: the command is too long to show for approval (the limit is about "
                        "%d characters); put it in a script and run that\n", kSudoShownMax);
                return 1;
            }
            NSString *where = args.mode == SUDO_LOGIN ? @"/root" : cwd;
            // The folder it runs in, the program, and every argument that
            // names an existing file or folder ("sudo make install", "sudo
            // python3 -m pkg", "sudo pip install .", "sudo bash -o errexit
            // x.sh", "sudo env A=1 ./x"): if a process of the caller can
            // change what runs or what it reads, the prompt says so, and the
            // owner approves whatever it will contain.
            NSMutableArray<NSString *> *changeable = [NSMutableArray array];
            if (args.mode != SUDO_LOGIN && guest_sudo_path_changeable(cwd.fileSystemRepresentation))
                [changeable addObject:[NSString stringWithFormat:@"the folder it runs in (%@)", cwd]];
            if (sudo_changeable(path))
                [changeable addObject:path];
            if (args.mode == SUDO_COMMAND) {
                for (int i = args.command + 1; i < argc; i++) {
                    if (guest_sudo_argument_changeable(cwd.fileSystemRepresentation, argv[i]))
                        [changeable addObject:@(argv[i])];
                }
            }
            bool on_screen = false;
            NSString *typed_in = sudo_typed_in(&terminal, native_offload_handler_isatty(0), &on_screen);
            NSMutableString *rows = [NSMutableString stringWithFormat:@"Run as administrator: %@" GUEST_POLICY_ROW
                    "In folder: %@" GUEST_POLICY_ROW "As user: %@" GUEST_POLICY_ROW "Typed in: %@" GUEST_POLICY_ROW
                    "Its tab on screen: %@" GUEST_POLICY_ROW "Asked by: %@",
                    guest_clean_line(displayed, 0), guest_clean_line(where, 200), guest_clean_line(user, 64),
                    guest_clean_line(typed_in, 200),
                    on_screen ? @"yes, the tab shown behind this prompt" : @"NO",
                    guest_clean_line(sudo_asked_by(), 160)];
            if (changeable.count > 0)
                [rows appendFormat:@GUEST_POLICY_ROW "%@ can change: %@", guest_clean_line(user, 64),
                        guest_clean_line([changeable componentsJoinedByString:@", "], 200)];
            struct statbuf program;
            if (generic_statat(AT_PWD, path.fileSystemRepresentation, &program, true) < 0) {
                guest_printf(stderr_fd, "sudo: %s: command not found\n", path.UTF8String);
                return 1;
            }
            guest_policy_set_scope(sudo_scope(&terminal).UTF8String);
            status = guest_policy_check_rows(-1, "sudo", GUEST_CAP_ADMIN, "", rows.UTF8String);
            guest_policy_set_scope(NULL);
            if (status == 0) {
                // What runs is what was shown: the working folder (this
                // task's own since the handler started, so only a rename
                // can move it) and the program file.
                if (args.mode != SUDO_LOGIN && ![guest_cwd() isEqualToString:cwd]) {
                    guest_printf(stderr_fd, "sudo: refused: the folder was moved while asking\n");
                    return 1;
                }
                if (!sudo_same_file(path, &program)) {
                    guest_printf(stderr_fd, "sudo: refused: %s was replaced while asking\n", path.UTF8String);
                    return 1;
                }
                return then_exec(path, command, root_environment(shell, user, uid, gid, displayed), true,
                        stderr_fd);
            }
            switch (status) {
            case GUEST_EXIT_BACKGROUND:
                guest_printf(stderr_fd, "sudo: Termios is not in front, so it cannot ask\n");
                return 1;
            case GUEST_EXIT_TIMEOUT:
                guest_printf(stderr_fd, "sudo: nobody answered\n");
                return 1;
            case GUEST_EXIT_BUSY:
                guest_printf(stderr_fd, "sudo: another prompt is open; try again\n");
                return 1;
            case GUEST_EXIT_LATER:
                guest_printf(stderr_fd, "sudo: asked too often; try again shortly\n");
                return 1;
            default: {
                // Say why, so a refusal without a prompt is not a mystery.
                // The texts are the reason texts of GuestPolicyCore.c.
                const char *why = guest_policy_last_denial();
                if (strstr(why, "denied for now") != NULL)
                    guest_printf(stderr_fd, "sudo: not approved: \"Deny for Now\" was chosen, so sudo is refused "
                            "without asking until Termios leaves the screen (switch to another app and back) or "
                            "15 minutes pass with no sudo\n");
                else if (strstr(why, "denied moments ago") != NULL)
                    guest_printf(stderr_fd, "sudo: not approved: refused moments ago; it asks again 30 seconds "
                            "after the last refusal\n");
                else if (strstr(why, "too many dialogs") != NULL || strstr(why, "too many permission prompts") != NULL)
                    guest_printf(stderr_fd, "sudo: not approved: too many prompts were refused or cancelled; "
                            "try again in a minute\n");
                else
                    guest_printf(stderr_fd, "sudo: not approved\n");
                return 1;
            }
            }
        }

        // The password route: only with approval on the device Off.
        if (args.non_interactive) {
            guest_printf(stderr_fd, "sudo: a password is required\n");
            return 1;
        }
        if (!executable(@SUDO_DOAS)) {
            guest_printf(stderr_fd, "sudo: approval on this device is off in Settings > Permissions; asking for "
                    "the password needs doas, which is not installed yet (it installs at the next session start "
                    "with network)\n");
            return 1;
        }
        // argv[0] of the command gives way to its path.
        NSMutableArray<NSString *> *doas = [NSMutableArray arrayWithObjects:@"doas", @"--", path, nil];
        [doas addObjectsFromArray:[command subarrayWithRange:NSMakeRange(1, command.count - 1)]];
        return then_exec(@SUDO_DOAS, doas, caller_environment(), false, stderr_fd);
    }
}

// The doas rule follows "Administrator commands" (GuestAppWrites.h): written
// while it is Off (and not in safe mode), removed otherwise. Run in a task
// of the app's own, a child of init acting as root: at launch before any
// guest program runs, then on a queue of its own as the setting changes, so
// the latest setting wins.
static void sync_password_route_now(void) {
    lock(&pids_lock);
    bool running = pid_get_task(1) != NULL;
    unlock(&pids_lock);
    if (!running)
        return;
    struct task *saved = current;
    if (become_new_init_child() < 0) {
        current = saved;
        return;
    }
    struct task *task = current;
    bool off = guest_policy_password_route_now();
    bool synced = guest_doas_rule_sync(off);
    // A rule that could not be removed: sudo refuses (and doas has lost
    // its set-user-ID bit, guest_doas_rule_sync) until a sync succeeds.
    atomic_store(&password_rule_stuck, !off && !synced);
    if (!synced)
        NSLog(@"sudo: the doas rule could not be %s", off ? "written" : "removed");
    task_discard_unstarted(task);
    current = saved;
}

void guest_sudo_sync_password_route(bool now);
void guest_sudo_sync_password_route(bool now) {
    if (now) {
        sync_password_route_now();
        return;
    }
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("sudo.password-route", DISPATCH_QUEUE_SERIAL);
    });
    dispatch_async(queue, ^{
        sync_password_route_now();
    });
}

void guest_sudo_init(void);
void guest_sudo_init(void) {
    if (native_offload_add_context_handler("sudo", sudo_main, NULL,
            NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN | NATIVE_HANDLER_GUEST_ARGS) != 0) {
        NSLog(@"guest command: cannot register sudo");
        return;
    }
    native_command_install_stub("sudo");
    [NSNotificationCenter.defaultCenter addObserverForName:GuestPolicyChangedNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        (void) note;
        guest_sudo_sync_password_route(false);
    }];
}

#endif
