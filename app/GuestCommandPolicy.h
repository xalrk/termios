#ifndef GUEST_COMMAND_POLICY_H
#define GUEST_COMMAND_POLICY_H

// Which capability each guest command needs. The command dispatcher consults
// this table before it runs a handler and refuses a command that has no row,
// so a new command cannot run without a policy decision. Plain C; the unit
// test checks that every command in app/GuestCommands.m has a row.

#include <stdbool.h>
#include "GuestPolicyCore.h"

enum guest_command_check {
    // No phone feature: version, help, permissions.
    GUEST_CHECK_NONE,
    // The dispatcher asks for the capability before the handler runs, with
    // the command line as the prompt's detail.
    GUEST_CHECK_DISPATCH,
    // The handler asks itself, with a target (host, scheme, Shortcut name)
    // that only it knows; the dispatcher logs a handler that succeeds
    // without asking.
    GUEST_CHECK_HANDLER,
    // The handler asks for the actions that need a capability; others, such
    // as status, need none.
    GUEST_CHECK_ACTIONS,
};

struct guest_command_rule {
    const char *name; // subcommand name, as in "termios NAME"
    enum guest_command_check check;
    enum guest_capability capability; // for GUEST_CHECK_DISPATCH
};

// The subcommand a registered command name stands for: "termios-open" and
// "xdg-open" give "open", "termios" gives "termios".
const char *guest_command_subcommand(const char *command, char *buffer, size_t size);
// The rule for a subcommand, or NULL when it has none.
const struct guest_command_rule *guest_command_rule_find(const char *subcommand);
// The capability a dispatcher-checked command needs for these arguments
// (argv[0] is the command): for example "files --in-place" needs files.mount.
enum guest_capability guest_command_capability(const struct guest_command_rule *rule, int argc, char **argv);
// True when the arguments only ask for usage (-h or --help).
bool guest_command_wants_help(int argc, char **argv);
// All rules, terminated by a row with a NULL name.
const struct guest_command_rule *guest_command_rules(void);

#endif
