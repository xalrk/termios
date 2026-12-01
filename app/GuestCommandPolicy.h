#ifndef GUEST_COMMAND_POLICY_H
#define GUEST_COMMAND_POLICY_H

// Which capability each guest command, and each action of commands with
// actions, needs. The command dispatcher consults this table before it runs
// a handler and refuses a command or action that has no row, so a new
// command or action cannot run without a policy decision. Plain C; the unit
// test checks that every command in app/ has a row.

#include <stdbool.h>
#include <stddef.h>
#include "GuestPolicyCore.h"

enum guest_command_check {
    // No phone feature: version, help, permissions.
    GUEST_CHECK_NONE,
    // The capability does not depend on the arguments: the dispatcher asks
    // for it on every run that is not a usage request, with the command line
    // as the prompt's detail. Handlers may ask for more.
    GUEST_CHECK_DISPATCH,
    // The handler asks after parsing, with the values it acts on (host,
    // scheme, Shortcut name, action). With every_run, the dispatcher logs a
    // run that succeeds without asking.
    GUEST_CHECK_HANDLER,
};

struct guest_command_rule {
    const char *name; // subcommand name, as in "termios NAME"
    enum guest_command_check check;
    enum guest_capability capability; // for GUEST_CHECK_DISPATCH
    bool every_run;                   // for GUEST_CHECK_HANDLER
    // The command's actions (NULL-terminated) that are known to be checked;
    // the unit test fails for an action termios info lists that is missing.
    const char *const *actions;
};

// What the dispatcher asks for one invocation.
struct guest_command_plan {
    bool mapped;                      // false: refuse the invocation
    enum guest_capability capability; // GUEST_CAP_COUNT: nothing to ask
};

// The subcommand a registered command name stands for: "termios-open" and
// "xdg-open" give "open", "termios" gives "termios".
const char *guest_command_subcommand(const char *command, char *buffer, size_t size);
// The rule for a subcommand, or NULL when it has none.
const struct guest_command_rule *guest_command_rule_find(const char *subcommand);
// Fills plan for these arguments (argv[0] is the command). A usage request
// asks for nothing; a command without a rule is not mapped. Only -h and
// --help as the first argument count, as for every handler.
void guest_command_plan(const struct guest_command_rule *rule, int argc, char **argv,
        struct guest_command_plan *plan);
// True when the arguments only ask for usage: -h or --help first, exactly
// the test the handlers use (guest_wants_help).
bool guest_command_wants_help(int argc, char **argv);
// All rules, terminated by a row with a NULL name.
const struct guest_command_rule *guest_command_rules(void);

#endif
