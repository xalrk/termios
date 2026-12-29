// Host-linked: setsockopt(SO_BINDTODEVICE) with the netlink stub on copies
// the option value into a heap buffer, and every return must free it. The
// returns for a name that is too long, an unknown interface and a host
// refusal kept it. Links with --wrap=malloc and --wrap=free to count live
// buffers of an unusual size.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/sock.h"

#define LOOPS 200
#define SHORT_LEN 13 // within IF_NAMESIZE: reaches the host call
#define LONG_LEN 23  // past IF_NAMESIZE: refused at once

void *__real_malloc(size_t size);
void __real_free(void *ptr);

static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;
static void *live[2 * LOOPS + 16];
static unsigned live_count, live_overflow;

void *__wrap_malloc(size_t size) {
    void *ptr = __real_malloc(size);
    if (ptr != NULL && (size == SHORT_LEN || size == LONG_LEN)) {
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

static unsigned live_buffers(void) {
    pthread_mutex_lock(&live_lock);
    unsigned n = live_count + live_overflow;
    pthread_mutex_unlock(&live_lock);
    return n;
}

int main(void) {
    alarm(30);
    setenv("ISH_NETLINK_STUB", "1", 1);
    char root[] = "/tmp/host-setsockopt-leak-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    addr_t mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    char name[LONG_LEN + 1] = "nosuchiface0";
    memset(name + strlen(name) + 1, 'x', sizeof(name) - strlen(name) - 1);
    assert(!user_write(mem, name, sizeof(name)));
    fd_t sock = sys_socket(AF_INET_, SOCK_STREAM_, 0);
    assert(sock >= 0);

    unsigned before = live_buffers();
    int short_err = 0, long_err = 0;
    for (int i = 0; i < LOOPS; i++) {
        short_err = sys_setsockopt(sock, SOL_SOCKET_, 25, mem, SHORT_LEN);
        long_err = sys_setsockopt(sock, SOL_SOCKET_, 25, mem, LONG_LEN);
    }
    unsigned after = live_buffers();
    printf("  SO_BINDTODEVICE: %d calls each, an unknown name gave %d, a long one %d; %u buffer(s) left\n",
        LOOPS, short_err, long_err, after - before);
    if (short_err >= 0 || long_err >= 0 || after != before) {
        printf("setsockopt-leak: FAILED\n");
        return 1;
    }
    printf("setsockopt-leak-ok\n");
    return 0;
}
