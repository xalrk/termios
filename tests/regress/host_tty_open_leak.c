// Host-linked: opening a pty slave that has no master fails in the driver's
// init, and the tty allocated for it must be freed. It was kept, so each
// failed open of /dev/pts/N grew the emulator's memory. Links with
// --wrap=malloc and --wrap=free to count live allocations of struct tty.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/tty.h"

#define LOOPS 1000

void *__real_malloc(size_t size);
void __real_free(void *ptr);

static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;
static void *live[LOOPS + 16];
static unsigned live_count, live_overflow;

void *__wrap_malloc(size_t size) {
    void *ptr = __real_malloc(size);
    if (ptr != NULL && size == sizeof(struct tty)) {
        pthread_mutex_lock(&live_lock);
        if (live_count < sizeof(live) / sizeof(live[0]))
            live[live_count++] = ptr;
        else
            live_overflow++;
        pthread_mutex_unlock(&live_lock);
    }
    return ptr;
}

void __wrap_free(void *ptr) {
    if (ptr != NULL) {
        pthread_mutex_lock(&live_lock);
        for (unsigned i = 0; i < live_count; i++) {
            if (live[i] == ptr) {
                live[i] = live[--live_count];
                break;
            }
        }
        pthread_mutex_unlock(&live_lock);
    }
    __real_free(ptr);
}

static unsigned live_ttys(void) {
    pthread_mutex_lock(&live_lock);
    unsigned n = live_count + live_overflow;
    pthread_mutex_unlock(&live_lock);
    return n;
}

int main(void) {
    alarm(30);
    assert(!mount_root(&realfs, "/") && !become_first_process());
    unsigned before = live_ttys();
    int bad = 0, last = 0;
    for (int i = 0; i < LOOPS; i++) {
        struct fd fd;
        memset(&fd, 0, sizeof(fd));
        // pty 7 was never opened through /dev/ptmx: the slave's init fails.
        last = dev_open(TTY_PSEUDO_SLAVE_MAJOR, 7, DEV_CHAR, &fd);
        if (last >= 0)
            bad++;
    }
    unsigned after = live_ttys();
    printf("  %d failed opens of a pty slave without a master (last error %d), %u tty(s) still allocated\n",
        LOOPS - bad, last, after - before);
    if (bad != 0 || after != before) {
        printf("tty-open-leak: FAILED\n");
        return 1;
    }
    puts("tty-open-leak-ok");
    return 0;
}
