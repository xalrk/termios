// race DIR TARGET SECONDS: as long as it runs (at most SECONDS), swaps the
// folder DIR/a for a link to TARGET and back, as fast as it can: a user
// steering a root program that walks DIR by path. Run as the user.
#include "common.h"
#include <time.h>

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    char a[512], real[512];
    snprintf(a, sizeof(a), "%s/a", argv[1]);
    snprintf(real, sizeof(real), "%s/a.real", argv[1]);
    time_t end = time(NULL) + atoi(argv[3]);
    unsigned long swaps = 0;
    while (time(NULL) < end) {
        if (rename(a, real) < 0)
            continue;
        symlink(argv[2], a);
        unlink(a);
        rename(real, a);
        swaps++;
    }
    printf("race: %lu swaps\n", swaps);
    return 0;
}
