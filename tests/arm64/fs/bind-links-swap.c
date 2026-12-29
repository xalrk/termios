// Host side of the bind-links race: exchanges two names atomically
// (renameat2 RENAME_EXCHANGE) for the given number of seconds.
// Usage: bind-links-swap DIR NAME1 NAME2 SECONDS
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char **argv) {
    if (argc != 5)
        return 2;
    int dir = open(argv[1], O_RDONLY | O_DIRECTORY);
    if (dir < 0) { perror("open"); return 1; }
    time_t end = time(NULL) + atoi(argv[4]);
    unsigned long n = 0;
    while (time(NULL) < end) {
        if (renameat2(dir, argv[2], dir, argv[3], RENAME_EXCHANGE) < 0) { perror("renameat2"); return 1; }
        n++;
    }
    printf("swapped %lu times\n", n);
    return 0;
}
