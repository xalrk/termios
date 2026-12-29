//
//  SessionStart.h
//
//  Whether a session that ended was a failed start, and the plain shell
//  offered after a second one. Plain C so it can be tested off device
//  (tests/terminal).
//

#ifndef SESSION_START_H
#define SESSION_START_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// Seconds within which a session that ends without an error had hardly started.
#define SESSION_START_SECONDS 3.0

// Whether the session ended by itself, so that a new one would most likely end
// the same way. A shell the user typed into was left on purpose. An error
// counts however long it took: start files can be slow before they fail, and
// after a long run it is still worth reading.
static inline bool session_ended_by_itself(double seconds, int code, bool typed) {
    return !typed && (code != 0 || seconds <= SESSION_START_SECONDS);
}

// Whether its screen stays until the user asks for a new session. One that
// ends without an error gets one more try. ended_before: how many in a row
// ended by themselves before this one.
static inline bool session_start_failed(double seconds, int code, bool typed, unsigned ended_before) {
    return session_ended_by_itself(seconds, code, typed) && (code != 0 || ended_before > 0);
}

// The exit code a shell would show for a wait status: 128 + N for signal N.
static inline int session_exit_code(int status) {
    int signal = status & 0x7f;
    return signal != 0 ? 128 + signal : (status >> 8) & 0xff;
}

// The user a session's launch command logs in as, or NULL when it cannot be
// told: then no other shell is offered, as it might be another user's.
static inline const char *session_login_user(size_t count, const char *const *command) {
    const char *user = NULL;
    if (count == 2 && strcmp(command[0], "/usr/local/libexec/termios/login-as") == 0)
        user = command[1];
    else if (count == 3 && strcmp(command[0], "/bin/login") == 0 && strcmp(command[1], "-f") == 0)
        user = command[2];
    // A name goes on a command line: letters, digits, '_', '-', and '.' only.
    if (user == NULL || user[0] == '\0' || user[0] == '-' || user[0] == '.')
        return NULL;
    for (const char *c = user; *c != '\0'; c++) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
                *c == '_' || *c == '-' || *c == '.'))
            return NULL;
    }
    return user;
}

#endif
