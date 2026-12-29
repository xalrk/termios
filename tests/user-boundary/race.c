// race DIR TARGET STOP-FILE: until STOP-FILE exists, swaps the folder DIR/a
// for a link to TARGET and back, holding each for a moment: a user steering
// a root program that walks DIR by path (it opens DIR/a while it is the
// folder, then changes DIR/a/NAME while it is the link). Run as the user.
#include "common.h"
#include <time.h>

static void hold(void) {
    struct timespec moment = {0, 300 * 1000};
    nanosleep(&moment, NULL);
}

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    char a[512], real[512];
    snprintf(a, sizeof(a), "%s/a", argv[1]);
    snprintf(real, sizeof(real), "%s/a.real", argv[1]);
    unsigned long swaps = 0;
    time_t end = time(NULL) + 600;
    while (access(argv[3], F_OK) != 0 && time(NULL) < end) {
        if (rename(a, real) < 0)
            continue;
        if (symlink(argv[2], a) == 0) {
            hold();
            unlink(a);
        }
        rename(real, a);
        hold();
        swaps++;
    }
    printf("race: %lu swaps\n", swaps);
    return 0;
}
