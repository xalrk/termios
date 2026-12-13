#ifndef LINUX_USER_CORE_H
#define LINUX_USER_CORE_H

// Pure parts of the first-launch setup and of sudo: user name checks, the
// password hash written to /etc/shadow, sudo's arguments and the environment
// of a command run as root. Plain C with no platform calls, so it builds and
// is tested on any host (tests/setup-flow).

#include <stdbool.h>
#include <stddef.h>

// --- User names ---

#define LINUX_USER_NAME_MAX 32

// Why name cannot be the new user, or NULL when it can: 1 to 32 characters,
// a lower-case letter or _ first, then lower-case letters, digits, _ or -;
// not root, not a name the system keeps for itself, not a user or group in
// existing (a NULL-ended list, or NULL).
const char *linux_user_name_problem(const char *name, const char *const *existing);

// --- Password ---

#define LINUX_PASSWORD_MIN 8
#define LINUX_PASSWORD_MAX_BYTES 200

// Why password (UTF-8) cannot be the new user's, or NULL when it can: at
// least 8 characters, at most 200 bytes, no line breaks. It guards the
// login, and with "Administrator commands" Off it is what makes the user
// root through doas.
const char *linux_user_password_problem(const char *password);

// --- Password hash ---

// SHA-512 crypt ($6$), the format of Alpine's /etc/shadow. salt: up to 16
// characters of ./0-9A-Za-z (more are ignored); rounds 0 for the default
// (5000, then not written into the hash). Returns out, or NULL when out is
// too small (LINUX_CRYPT_MAX bytes always suffice) or the salt is unusable.
#define LINUX_CRYPT_MAX 128
char *linux_sha512_crypt(const char *password, const char *salt, unsigned rounds, char *out, size_t size);

// SHA-512 of data (64 bytes to digest).
void linux_sha512(const void *data, size_t length, unsigned char digest[64]);

// Sixteen salt characters from 12 random bytes.
void linux_crypt_salt(const unsigned char random[12], char salt[17]);

// --- sudo ---

enum sudo_mode {
    SUDO_COMMAND,   // sudo [options] COMMAND [ARG...]
    SUDO_LOGIN,     // sudo -i [COMMAND...]: root's login shell
    SUDO_SHELL,     // sudo -s [COMMAND...]: root's shell here
    SUDO_HELP,      // -h, --help
    SUDO_VERSION,   // -V, --version
    SUDO_LIST,      // -l
    SUDO_NOTHING,   // -k, -K, -v: no stored approval to drop or refresh
    SUDO_USAGE,     // a usage error: error says what
};

struct sudo_args {
    enum sudo_mode mode;
    int command;          // index of the command in argv, or argc when none
    bool non_interactive; // -n: fail instead of asking
    bool drop_grant;      // -k or -K: end the stored approval first, also before a command
    const char *error;    // for SUDO_USAGE
};

// Reads sudo's options. Accepted and ignored: -E, -H, -P, -S (the password
// never comes from standard input here), -u root, -u 0, -u #0. Another -u
// user is a usage error.
struct sudo_args sudo_parse(int argc, char *const *argv);

#define SUDO_SECURE_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

// Whether a variable of the caller's environment is passed to a command run
// as root (terminal, language and time zone settings only).
bool sudo_env_kept(const char *variable);

// The command line as shown in the prompt: arguments separated by spaces,
// each quoted when it holds a space, a quote or a shell character, control
// characters as \xNN. Cut to size with "..." at the end. Returns out.
char *sudo_display_command(int argc, char *const *argv, char *out, size_t size);

// The same, but false (and out empty) when the command does not fit in
// size: a prompt never shows part of a command for approval.
bool sudo_display_command_whole(int argc, char *const *argv, char *out, size_t size);

#endif
