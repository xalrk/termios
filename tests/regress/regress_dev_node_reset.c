// The device nodes the runtime makes at start-up (/dev/full here) get their
// mode and owner back at the next start after a guest program changed them,
// as /dev on Linux is made anew at every boot. "change" changes them; a
// "verify" run started afterwards checks them and puts them back itself.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NODE "/dev/full"

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int failures = 0;
    struct stat st;
    if (argc < 2 || stat(NODE, &st) != 0 || !S_ISCHR(st.st_mode)) {
        printf("  FAIL  usage: change|verify, with " NODE " a character device\n");
        return 1;
    }
    if (strcmp(argv[1], "change") == 0) {
        if (chmod(NODE, 0600) != 0 || chown(NODE, 1, 1) != 0) {
            printf("  FAIL  chmod or chown of " NODE "\n");
            failures++;
        }
    } else {
        int ok = (st.st_mode & 07777) == 0666 && st.st_uid == 0 && st.st_gid == 0;
        printf("  %s  " NODE " is 0666 and owned by 0:0 again (mode %o, owner %u:%u)\n", ok ? "PASS" : "FAIL",
            (unsigned) (st.st_mode & 07777), (unsigned) st.st_uid, (unsigned) st.st_gid);
        if (!ok)
            failures++;
        if (chmod(NODE, 0666) != 0 || chown(NODE, 0, 0) != 0)
            printf("  note: could not put " NODE " back\n");
    }
    printf("dev-node-reset: %d failure(s)\n", failures);
    return failures != 0;
}
