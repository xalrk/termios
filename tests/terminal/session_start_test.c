// Tests for app/SessionStart.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include "SessionStart.h"

static int failures = 0;

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static bool user_is(const char *user, size_t count, const char *const *command) {
    const char *found = session_login_user(count, command);
    return user == NULL ? found == NULL : found != NULL && strcmp(found, user) == 0;
}

int main(void) {
    // An error at once, with nothing typed.
    CHECK(session_start_failed(0.2, 127, false, 0));
    CHECK(session_start_failed(3.0, 1, false, 5));
    // exit typed quickly, also after a command that failed.
    CHECK(!session_start_failed(1.5, 0, true, 0));
    CHECK(!session_start_failed(1.5, 1, true, 3));
    // An error counts after any time, as long as nothing was typed.
    CHECK(session_start_failed(3.1, 1, false, 0));
    CHECK(session_start_failed(20, 1, false, 0));
    CHECK(session_start_failed(7200, 1, false, 0));
    CHECK(!session_start_failed(20, 1, true, 2));
    // A later end without an error is ordinary.
    CHECK(!session_start_failed(3.1, 0, false, 2));
    // What the count of ends in a row goes by.
    CHECK(session_ended_by_itself(20, 1, false));
    CHECK(session_ended_by_itself(0.2, 0, false));
    CHECK(!session_ended_by_itself(3.1, 0, false));
    CHECK(!session_ended_by_itself(0.2, 1, true));
    // Without an error: once more, then no further.
    CHECK(!session_start_failed(0.2, 0, false, 0));
    CHECK(session_start_failed(0.2, 0, false, 1));

    CHECK(session_exit_code(0) == 0);
    CHECK(session_exit_code(127 << 8) == 127);
    CHECK(session_exit_code(9) == 137);
    CHECK(session_exit_code(11 | 0x80) == 139);

    const char *setup[] = {"/usr/local/libexec/termios/login-as", "mobile"};
    const char *login[] = {"/bin/login", "-f", "root"};
    const char *plain[] = {"/bin/login", "-f"};
    const char *other[] = {"/bin/su", "mobile"};
    const char *option[] = {"/usr/local/libexec/termios/login-as", "-x"};
    const char *odd[] = {"/bin/login", "-f", "a b;c"};
    CHECK(user_is("mobile", 2, setup));
    CHECK(user_is("root", 3, login));
    CHECK(user_is(NULL, 2, plain));
    CHECK(user_is(NULL, 2, other));
    CHECK(user_is(NULL, 2, option));
    CHECK(user_is(NULL, 3, odd));
    CHECK(user_is(NULL, 0, NULL));

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("session_start_test: all passed\n");
    return 0;
}
