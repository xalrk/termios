// sudo: runs one command as root once the device owner approves it.
//
// /usr/local/bin/sudo is handled here, on the guest thread of the task that
// executed it. The approval is the admin capability of the guest permission
// policy: the consent prompt shows the exact command, then Face ID, Touch ID
// or the passcode. Only then does the kernel give this task the ids of root
// and execute the command in it (native_offload_handler_then_exec): there is
// no setuid helper and no message a guest program could forge, and a task
// that is traced never gets root. With admin off, or when the prompt was
// cancelled, sudo hands over to doas, which asks for the Linux password.
// See docs/manual/linux.md and SECURITY.md.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import <Foundation/Foundation.h>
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

#define SUDO_DOAS "/usr/bin/doas"

static const char sudo_usage[] =
    "usage: sudo [-n] [-u root] COMMAND [ARG...]\n"
    "       sudo [-n] -i | -s [COMMAND [ARG...]]\n"
    "       sudo -h | -V | -l | -k\n";

static const char sudo_help[] =
    "Runs one command as root. Termios shows the command and asks for Face ID,\n"
    "Touch ID or the passcode; with \"Administrator commands\" off in Settings >\n"
    "Permissions, or when the prompt is cancelled, doas asks for your password.\n"
    "\n"
    "  -i         root's login shell, in /root (with COMMAND: run it there)\n"
    "  -s         root's shell in this folder (with COMMAND: run it there)\n"
    "  -n         fail instead of asking\n"
    "  -u root    accepted; other users are not supported\n"
    "  -k         end an \"Ask once per session\" approval\n"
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
// terminal, as "claude (pid 812, parent bash, /dev/pts/1)". The names are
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
            guest_printf(stdout_fd, "Termios sudo 1 (approval on the device, doas for the password)\n");
            return 0;
        case SUDO_USAGE:
            guest_printf(stderr_fd, "sudo: %s\n%s", args.error, sudo_usage);
            return 1;
        case SUDO_NOTHING:
            // -k ends an "Ask once per session" approval; -v has none to
            // refresh: each command asks.
            guest_policy_end_session_grants();
            return 0;
        case SUDO_LIST:
            guest_printf(stdout_fd, "%s may run any command as root with sudo, each approved on this device "
                    "(or with the password through doas).\n",
                    (passwd_field(nil, (long) current->uid, 0) ?: @"This user").UTF8String);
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
        // sudo -k COMMAND: the approval for this session ends first, so the
        // command is asked for again.
        if (args.drop_grant)
            guest_policy_end_session_grants();

        // Root already: nothing to approve.
        if (current->euid == 0)
            return then_exec(path, command, root_environment(shell, user, uid, gid, displayed), false, stderr_fd);
        if (current->ptrace.traced || current->no_new_privs) {
            guest_printf(stderr_fd, "sudo: refused: this program is traced or may not raise its ids\n");
            return 1;
        }

        enum guest_level level = guest_policy_level_now(GUEST_CAP_ADMIN);
        bool asked = false;
        int status = GUEST_EXIT_DENIED;
        if (level != GUEST_LEVEL_OFF) {
            if (args.non_interactive && !guest_policy_allowed_now(GUEST_CAP_ADMIN, "")) {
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
            NSString *rows = [NSString stringWithFormat:@"Run as administrator: %@" GUEST_POLICY_ROW
                    "In folder: %@" GUEST_POLICY_ROW "As user: %@" GUEST_POLICY_ROW "Asked by: %@",
                    guest_clean_line(displayed, 0), guest_clean_line(where, 200), guest_clean_line(user, 64),
                    guest_clean_line(sudo_asked_by(), 160)];
            status = guest_policy_check_rows(-1, "sudo", GUEST_CAP_ADMIN, "", rows.UTF8String);
            asked = true;
            if (status == 0)
                return then_exec(path, command, root_environment(shell, user, uid, gid, displayed), true,
                        stderr_fd);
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
            default:
                break;
            }
        }

        // The password route.
        if (args.non_interactive) {
            guest_printf(stderr_fd, "sudo: a password is required\n");
            return 1;
        }
        if (!executable(@SUDO_DOAS)) {
            guest_printf(stderr_fd, "sudo: %s; asking for the password needs doas, which is not installed yet "
                    "(it installs at the next session start with network)\n",
                    asked ? "not approved" : "approval on this device is off in Settings > Permissions");
            return 1;
        }
        if (asked)
            guest_printf(stderr_fd, "sudo: not approved on the screen; asking for the password instead\n");
        // argv[0] of the command gives way to its path.
        NSMutableArray<NSString *> *doas = [NSMutableArray arrayWithObjects:@"doas", @"--", path, nil];
        [doas addObjectsFromArray:[command subarrayWithRange:NSMakeRange(1, command.count - 1)]];
        return then_exec(@SUDO_DOAS, doas, caller_environment(), false, stderr_fd);
    }
}

void guest_sudo_init(void);
void guest_sudo_init(void) {
    if (native_offload_add_context_handler("sudo", sudo_main, NULL,
            NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN | NATIVE_HANDLER_GUEST_ARGS) != 0) {
        NSLog(@"guest command: cannot register sudo");
        return;
    }
    native_command_install_stub("sudo");
}

#endif
