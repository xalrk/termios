// Prints the guest script /usr/local/bin/termios from app/TermiosDispatch.h,
// for a few app subcommands, so dispatch.sh can run it outside Termios.
//
//   cc -Iapp tests/selftest-script/dispatch-script.c -o dispatch-script
#include "TermiosDispatch.h"

int main(void) {
    static const struct termios_dispatch_entry entries[] = {
        {"version", "print the Termios version and build"},
        {"keepalive", "keep Termios running in the background"},
        {"facts", "print the app's signature, entitlements, memory and permission states"},
        {"diff", "show git diff, or a diff on stdin, in a view made for the phone"},
        {"dev", "list, compare, reset or export edits to the app's guest files (developer mode)"},
        {"sessions", "list terminal sessions, kept programs, jobs and busy work"},
    };
    size_t length = 0;
    char *script = termios_dispatch_script(entries, sizeof(entries) / sizeof(entries[0]), &length);
    if (script == NULL || fwrite(script, 1, length, stdout) != length)
        return 1;
    free(script);
    return 0;
}
