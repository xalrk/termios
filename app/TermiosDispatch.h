// The guest file /usr/local/bin/termios. The app runs its own subcommands
// natively (termios_accept in GuestCommands.m); every other invocation runs
// this script as an ordinary guest process: help, the self-test, termios diff
// (which runs git, then the app's viewer termios-diff), termios dev (the
// app's termios-dev, but for termios dev diff, which runs the guest's diff on
// the bundled copy termios-dev prints), and,
// git-style, "termios SUB ARGS..." as the program termios-SUB from PATH.
// That program gets no native privilege: it is the same exec a user typing
// termios-SUB would make.
//
// Plain C with no app dependencies, so tests/selftest-script can build the
// script on Linux and run it under busybox.

#ifndef TERMIOS_DISPATCH_H
#define TERMIOS_DISPATCH_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct termios_dispatch_entry {
    const char *name;     // letters, digits and '-' only
    const char *summary;  // one line
};

static const char termios_dispatch_head[] =
    "#!/bin/sh\n"
    "# Termios-managed: the termios command. The app runs its own subcommands\n"
    "# itself; this script lists them, starts the self-test and runs any other\n"
    "# subcommand SUB as the program termios-SUB from PATH. Termios rewrites\n"
    "# this file at startup.\n";

static const char termios_dispatch_body[] =
    "\n"
    "# The programs termios-SUB on PATH that are not app subcommands.\n"
    "external() {\n"
    "    saved_ifs=$IFS\n"
    "    seen=\" $native selftest doctor help \"\n"
    "    set -f\n"
    "    IFS=:\n"
    "    for dir in ${PATH:-/usr/local/bin:/usr/bin:/bin}; do\n"
    "        IFS=$saved_ifs\n"
    "        set +f\n"
    "        for file in \"${dir:-.}\"/termios-*; do\n"
    "            [ -f \"$file\" ] && [ -x \"$file\" ] || continue\n"
    "            sub=${file##*/termios-}\n"
    "            case $sub in ''|-*|*[!A-Za-z0-9._-]*) continue ;; esac\n"
    "            case $seen in *\" $sub \"*) continue ;; esac\n"
    "            seen=\"$seen$sub \"\n"
    "            printf '  %-12s %s\\n' \"$sub\" \"$file\"\n"
    "        done\n"
    "    done\n"
    "    IFS=$saved_ifs\n"
    "    set +f\n"
    "}\n"
    "\n"
    "usage() {\n"
    "    echo 'usage: termios SUBCOMMAND [ARGUMENTS]'\n"
    "    echo\n"
    "    native_help\n"
    "    printf '  %-12s %s\\n' selftest 'check what works on this device and write a report (also doctor)'\n"
    "    printf '  %-12s %s\\n' help 'print this list'\n"
    "    installed=$(external)\n"
    "    if [ -n \"$installed\" ]; then\n"
    "        echo\n"
    "        echo 'Installed programs, run as termios SUBCOMMAND:'\n"
    "        printf '%s\\n' \"$installed\"\n"
    "    fi\n"
    "    echo\n"
    "    echo 'termios SUBCOMMAND -h shows the options of a subcommand.'\n"
    "}\n"
    "\n"
    "# termios diff: git diff runs here, as the user's own program; the app's\n"
    "# viewer, termios-diff, gets only its output.\n"
    "diff_view() {\n"
    "    if [ $# -eq 1 ] && [ \"$1\" = - ]; then\n"
    "        exec termios-diff\n"
    "    fi\n"
    "    case ${1-} in -h|--help) exec termios-diff --help ;; esac\n"
    "    if ! command -v git > /dev/null 2>&1; then\n"
    "        echo 'termios diff: git is not installed (apk add git); termios diff - reads a diff from stdin' >&2\n"
    "        exit 127\n"
    "    fi\n"
    "    diff_file=$(mktemp \"${TMPDIR:-/tmp}/termios-diff.XXXXXX\") || exit 1\n"
    "    # The file goes however the command ends, Ctrl-C included.\n"
    "    trap 'rm -f \"$diff_file\"' EXIT\n"
    "    trap 'exit 130' INT\n"
    "    trap 'exit 143' TERM\n"
    "    trap 'exit 129' HUP\n"
    "    git --no-pager diff --no-color --no-ext-diff \"$@\" > \"$diff_file\"\n"
    "    git_status=$?\n"
    "    # 1 is git diff --exit-code finding differences.\n"
    "    if [ \"$git_status\" -le 1 ]; then\n"
    "        termios-diff < \"$diff_file\"\n"
    "        view_status=$?\n"
    "        [ \"$view_status\" -eq 0 ] || git_status=$view_status\n"
    "    fi\n"
    "    exit \"$git_status\"\n"
    "}\n"
    "\n"
    "# termios dev (developer mode) is the app's termios-dev, except termios dev\n"
    "# diff FILE: the guest's diff between the bundled copy and the file.\n"
    "dev_command() {\n"
    "    if [ \"${1-}\" != diff ]; then\n"
    "        exec termios-dev \"$@\"\n"
    "    fi\n"
    "    shift\n"
    "    if [ $# -ne 1 ]; then\n"
    "        echo 'usage: termios dev diff FILE' >&2\n"
    "        exit 2\n"
    "    fi\n"
    "    target=$(termios-dev path \"$1\") || exit\n"
    "    bundled=$(mktemp \"${TMPDIR:-/tmp}/termios-dev.XXXXXX\") || exit 1\n"
    "    trap 'rm -f \"$bundled\"' EXIT\n"
    "    trap 'exit 130' INT\n"
    "    trap 'exit 143' TERM\n"
    "    trap 'exit 129' HUP\n"
    "    termios-dev bundled \"$1\" > \"$bundled\" || exit\n"
    "    current=$target\n"
    "    [ -e \"$current\" ] || current=/dev/null\n"
    "    diff -u -L \"$target (bundled)\" -L \"$target\" \"$bundled\" \"$current\"\n"
    "    exit\n"
    "}\n"
    "\n"
    "case ${1-} in\n"
    "'') usage >&2; exit 2 ;;\n"
    "help|-h|--help) usage; exit 0 ;;\n"
    "selftest|doctor) shift; exec /bin/sh /usr/local/share/termios/selftest.sh \"$@\" ;;\n"
    "diff) shift; diff_view \"$@\" ;;\n"
    "dev) shift; dev_command \"$@\" ;;\n"
    "-*|*/*) printf \"termios: '%s' is not a subcommand name\\n\" \"$1\" >&2; exit 2 ;;\n"
    "esac\n"
    "# An app subcommand reaches this script only when the app cannot run it.\n"
    "case \" $native \" in\n"
    "*\" $1 \"*) echo 'termios: the command provided by the app is unavailable' >&2; exit 127 ;;\n"
    "esac\n"
    "sub=$1\n"
    "shift\n"
    "# The first executable termios-SUB on PATH, as the shell would find it\n"
    "# (busybox's command -v also reports files that cannot run).\n"
    "saved_ifs=$IFS\n"
    "set -f\n"
    "IFS=:\n"
    "for dir in ${PATH:-/usr/local/bin:/usr/bin:/bin}; do\n"
    "    IFS=$saved_ifs\n"
    "    set +f\n"
    "    program=${dir:-.}/termios-$sub\n"
    "    if [ -f \"$program\" ] && [ -x \"$program\" ]; then\n"
    "        exec \"$program\" \"$@\"\n"
    "    fi\n"
    "done\n"
    "IFS=$saved_ifs\n"
    "set +f\n"
    "printf \"termios: unknown subcommand '%s'; termios help lists them\\n\" \"$sub\" >&2\n"
    "exit 2\n";

// Appends to out (which may be NULL when only measuring) and returns the new
// length, which may exceed size.
static size_t termios_dispatch_put(char *out, size_t size, size_t used, const char *text) {
    size_t length = strlen(text);
    if (out != NULL && used < size)
        memcpy(out + used, text, length < size - used ? length : size - used);
    return used + length;
}

// The text in single quotes for the shell.
static size_t termios_dispatch_quote(char *out, size_t size, size_t used, const char *text) {
    used = termios_dispatch_put(out, size, used, "'");
    for (const char *p = text; *p != '\0'; p++) {
        char one[2] = {*p, '\0'};
        used = termios_dispatch_put(out, size, used, *p == '\'' ? "'\\''" : one);
    }
    return termios_dispatch_put(out, size, used, "'");
}

static size_t termios_dispatch_build(char *out, size_t size, const struct termios_dispatch_entry *entries,
        size_t count) {
    size_t used = termios_dispatch_put(out, size, 0, termios_dispatch_head);
    used = termios_dispatch_put(out, size, used, "native='");
    for (size_t i = 0; i < count; i++) {
        if (i > 0)
            used = termios_dispatch_put(out, size, used, " ");
        used = termios_dispatch_put(out, size, used, entries[i].name);
    }
    used = termios_dispatch_put(out, size, used, "'\n\nnative_help() {\n");
    for (size_t i = 0; i < count; i++) {
        used = termios_dispatch_put(out, size, used, "    printf '  %-12s %s\\n' ");
        used = termios_dispatch_quote(out, size, used, entries[i].name);
        used = termios_dispatch_put(out, size, used, " ");
        used = termios_dispatch_quote(out, size, used, entries[i].summary);
        used = termios_dispatch_put(out, size, used, "\n");
    }
    used = termios_dispatch_put(out, size, used, "}\n");
    return termios_dispatch_put(out, size, used, termios_dispatch_body);
}

// The script for these app subcommands, NUL-terminated, or NULL when out of
// memory. The caller frees it.
static char *termios_dispatch_script(const struct termios_dispatch_entry *entries, size_t count, size_t *length) {
    size_t needed = termios_dispatch_build(NULL, 0, entries, count);
    char *script = malloc(needed + 1);
    if (script == NULL)
        return NULL;
    termios_dispatch_build(script, needed, entries, count);
    script[needed] = '\0';
    if (length != NULL)
        *length = needed;
    return script;
}

#endif
