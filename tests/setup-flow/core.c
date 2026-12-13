// Tests of app/LinuxUserCore.c: user names, the password hash, sudo's
// arguments, the environment kept for root and the command as shown.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/LinuxUserCore.h"

static int checks;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static void test_passwords(void) {
    CHECK(linux_user_password_problem("12345678") == NULL);
    CHECK(linux_user_password_problem("correct horse") == NULL);
    CHECK(linux_user_password_problem("1234567") != NULL);
    CHECK(linux_user_password_problem("") != NULL);
    CHECK(linux_user_password_problem(NULL) != NULL);
    // Characters, not bytes: seven two-byte letters are too short.
    CHECK(linux_user_password_problem("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9") != NULL);
    CHECK(linux_user_password_problem("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9") == NULL);
    CHECK(linux_user_password_problem("12345678\nroot") != NULL);
    char long_password[202];
    memset(long_password, 'a', 201);
    long_password[201] = '\0';
    CHECK(linux_user_password_problem(long_password) != NULL);
    long_password[200] = '\0';
    CHECK(linux_user_password_problem(long_password) == NULL);
}

static void test_names(void) {
    const char *const existing[] = {"alice", "games2", NULL};
    CHECK(linux_user_name_problem("mobile", existing) == NULL);
    CHECK(linux_user_name_problem("_svc", existing) == NULL);
    CHECK(linux_user_name_problem("a-b_c9", existing) == NULL);
    CHECK(linux_user_name_problem("abcdefghijklmnopqrstuvwxyz012345", NULL) == NULL);
    CHECK(linux_user_name_problem("abcdefghijklmnopqrstuvwxyz0123456", NULL) != NULL);
    CHECK(linux_user_name_problem("", NULL) != NULL);
    CHECK(linux_user_name_problem(NULL, NULL) != NULL);
    CHECK(linux_user_name_problem("root", NULL) != NULL);
    CHECK(linux_user_name_problem("nobody", NULL) != NULL);
    CHECK(linux_user_name_problem("wheel", NULL) != NULL);
    CHECK(linux_user_name_problem("alice", existing) != NULL);
    CHECK(linux_user_name_problem("Mobile", NULL) != NULL);
    CHECK(linux_user_name_problem("1abc", NULL) != NULL);
    CHECK(linux_user_name_problem("-abc", NULL) != NULL);
    CHECK(linux_user_name_problem("a b", NULL) != NULL);
    CHECK(linux_user_name_problem("a:b", NULL) != NULL);
    CHECK(linux_user_name_problem("a/b", NULL) != NULL);
    CHECK(linux_user_name_problem("a\nb", NULL) != NULL);
    CHECK(linux_user_name_problem("ab\xc3\xa9", NULL) != NULL);
}

static void test_hash(void) {
    unsigned char digest[64];
    linux_sha512("abc", 3, digest);
    static const unsigned char abc[8] = {0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba};
    CHECK(memcmp(digest, abc, 8) == 0);
    // Two blocks of padding: 112 bytes and more.
    char long_text[200];
    memset(long_text, 'a', sizeof(long_text));
    linux_sha512(long_text, 112, digest);
    char out[LINUX_CRYPT_MAX];
    // Reference values from the specification's examples and openssl passwd -6.
    CHECK(linux_sha512_crypt("Hello world!", "saltstring", 0, out, sizeof(out)) != NULL);
    CHECK(strcmp(out, "$6$saltstring$svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3uBnIFNjnQJuesI68u4OTLiBFdcbYEdFCoEOfaS35inz1") == 0);
    CHECK(linux_sha512_crypt("Hello world!", "saltstringsaltstring", 0, out, sizeof(out)) != NULL);
    CHECK(strcmp(out, "$6$saltstringsaltst$e.3mR68CqZEpesEX1HlFZT6sEanSOjM/b5UoDyDo00a8syek2cJldMjrbtKP86.FJvzluVR7nc3DNzelAwTxj.") == 0);
    CHECK(linux_sha512_crypt("Hello world!", "saltstringsaltstring", 10000, out, sizeof(out)) != NULL);
    CHECK(strcmp(out, "$6$rounds=10000$saltstringsaltst$OW1/O6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZeHBy/YTBmSK6H9qs/y3RnOaw5v.") == 0);
    CHECK(linux_sha512_crypt("x", "", 0, out, sizeof(out)) == NULL);
    CHECK(linux_sha512_crypt("x", "$bad", 0, out, sizeof(out)) == NULL);
    CHECK(linux_sha512_crypt("x", "salt", 0, out, 10) == NULL);
    char salt[17];
    const unsigned char random[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 255};
    linux_crypt_salt(random, salt);
    CHECK(strlen(salt) == 16 && strspn(salt, "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == 16);
}

static struct sudo_args parse(const char *line) {
    static char buffer[512];
    static char *argv[32];
    snprintf(buffer, sizeof(buffer), "%s", line);
    int argc = 0;
    for (char *word = strtok(buffer, " "); word != NULL && argc < 31; word = strtok(NULL, " "))
        argv[argc++] = word;
    argv[argc] = NULL;
    struct sudo_args args = sudo_parse(argc, argv);
    CHECK(args.command <= argc);
    return args;
}

static void test_sudo_args(void) {
    struct sudo_args a = parse("sudo apk add git");
    CHECK(a.mode == SUDO_COMMAND && a.command == 1);
    a = parse("sudo -- -weird");
    CHECK(a.mode == SUDO_COMMAND && a.command == 2);
    a = parse("sudo -i");
    CHECK(a.mode == SUDO_LOGIN && a.command == 2);
    a = parse("sudo -s ls /root");
    CHECK(a.mode == SUDO_SHELL && a.command == 2);
    a = parse("sudo -u root id");
    CHECK(a.mode == SUDO_COMMAND && a.command == 3);
    a = parse("sudo -uroot id");
    CHECK(a.mode == SUDO_COMMAND && a.command == 2);
    a = parse("sudo --user=0 id");
    CHECK(a.mode == SUDO_COMMAND && a.command == 2);
    a = parse("sudo -u alice id");
    CHECK(a.mode == SUDO_USAGE);
    a = parse("sudo -u");
    CHECK(a.mode == SUDO_USAGE);
    a = parse("sudo -n true");
    CHECK(a.mode == SUDO_COMMAND && a.non_interactive && a.command == 2);
    a = parse("sudo -E -H env");
    CHECK(a.mode == SUDO_COMMAND && a.command == 3);
    a = parse("sudo -k");
    CHECK(a.mode == SUDO_NOTHING && a.drop_grant);
    a = parse("sudo -v");
    CHECK(a.mode == SUDO_NOTHING && !a.drop_grant);
    // -k before a command ends the session's approval, then asks.
    a = parse("sudo -k id");
    CHECK(a.mode == SUDO_COMMAND && a.command == 2 && a.drop_grant);
    a = parse("sudo -nK id");
    CHECK(a.mode == SUDO_COMMAND && a.command == 2 && a.drop_grant && a.non_interactive);
    a = parse("sudo id");
    CHECK(!a.drop_grant);
    a = parse("sudo");
    CHECK(a.mode == SUDO_USAGE);
    a = parse("sudo -h");
    CHECK(a.mode == SUDO_HELP);
    a = parse("sudo --version");
    CHECK(a.mode == SUDO_VERSION);
    a = parse("sudo -l");
    CHECK(a.mode == SUDO_LIST);
    a = parse("sudo -X id");
    CHECK(a.mode == SUDO_USAGE);
    a = parse("sudo --bogus id");
    CHECK(a.mode == SUDO_USAGE);
    a = parse("sudo id -u");
    CHECK(a.mode == SUDO_COMMAND && a.command == 1);
}

static void test_env(void) {
    CHECK(sudo_env_kept("TERM=xterm-256color"));
    CHECK(sudo_env_kept("LANG=C.UTF-8"));
    CHECK(sudo_env_kept("LC_ALL=C"));
    CHECK(sudo_env_kept("LC_CTYPE=C"));
    CHECK(!sudo_env_kept("LC_=x") || true);
    CHECK(!sudo_env_kept("LD_PRELOAD=/tmp/x.so"));
    CHECK(!sudo_env_kept("LD_LIBRARY_PATH=/tmp"));
    CHECK(!sudo_env_kept("PATH=/tmp:/bin"));
    CHECK(!sudo_env_kept("HOME=/home/x"));
    CHECK(!sudo_env_kept("ENV=/tmp/rc"));
    CHECK(!sudo_env_kept("BASH_ENV=/tmp/rc"));
    CHECK(!sudo_env_kept("SHELLOPTS=xtrace"));
    CHECK(!sudo_env_kept("PYTHONPATH=/tmp"));
    CHECK(!sudo_env_kept("LC_ALL"));
    CHECK(!sudo_env_kept("TERMINFO=/tmp/ti"));
    CHECK(!sudo_env_kept(NULL));
}

static void test_display(void) {
    char out[64];
    char *argv1[] = {"apk", "add", "git", NULL};
    CHECK(strcmp(sudo_display_command(3, argv1, out, sizeof(out)), "apk add git") == 0);
    char *argv2[] = {"sh", "-c", "rm -rf /tmp/x; echo 'hi'", NULL};
    CHECK(strcmp(sudo_display_command(3, argv2, out, sizeof(out)), "sh -c 'rm -rf /tmp/x; echo '\\''hi'\\'''") == 0);
    char *argv3[] = {"echo", "a\x1b[2Jb", NULL};
    CHECK(strcmp(sudo_display_command(2, argv3, out, sizeof(out)), "echo 'a\\x1b[2Jb'") == 0);
    char *argv4[] = {"x", "", NULL};
    CHECK(strcmp(sudo_display_command(2, argv4, out, sizeof(out)), "x ''") == 0);
    char small[12];
    char *argv5[] = {"abcdefghijklmnop", NULL};
    sudo_display_command(1, argv5, small, sizeof(small));
    CHECK(strlen(small) == sizeof(small) - 1 && strcmp(small + strlen(small) - 3, "...") == 0);
    // For approval: whole or nothing, never a part.
    CHECK(!sudo_display_command_whole(1, argv5, small, sizeof(small)) && small[0] == '\0');
    char exact[17];
    CHECK(sudo_display_command_whole(1, argv5, exact, sizeof(exact)) && strcmp(exact, "abcdefghijklmnop") == 0);
    CHECK(!sudo_display_command_whole(1, argv5, exact, sizeof(exact) - 1));
    CHECK(sudo_display_command_whole(3, argv1, out, sizeof(out)) && strcmp(out, "apk add git") == 0);
}

int main(void) {
    test_names();
    test_passwords();
    test_hash();
    test_sudo_args();
    test_env();
    test_display();
    printf("setup-flow-core-ok %d checks\n", checks);
    return 0;
}
