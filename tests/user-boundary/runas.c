// runas UID GID[,GROUP...] PROGRAM [ARG...]: run a program as that user.
#include "common.h"

int main(int argc, char **argv) {
    if (argc < 4)
        return 2;
    gid_t groups[16];
    int n = 0;
    char *p = argv[2];
    while (n < 16 && *p) {
        groups[n++] = (gid_t) strtoul(p, &p, 10);
        if (*p == ',')
            p++;
    }
    become((uid_t) strtoul(argv[1], NULL, 10), groups[0], n, groups);
    execvp(argv[3], argv + 3);
    perror(argv[3]);
    return 127;
}
