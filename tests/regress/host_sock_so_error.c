// Host-linked: getsockopt(SO_ERROR) on a socket whose host error is EBADF
// gives ECONNRESET. XNU leaves EBADF as the pending error of a connection
// iOS took from a suspended app, and the guest heard "Bad file descriptor"
// for a descriptor that was fine. Links with --wrap=getsockopt to give the
// host's answer; other errors pass through as they are.
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/sock.h"

int __real_getsockopt(int fd, int level, int name, void *value, socklen_t *len);

static int fake_error = -1;

int __wrap_getsockopt(int fd, int level, int name, void *value, socklen_t *len) {
    if (level == SOL_SOCKET && name == SO_ERROR && fake_error >= 0 && *len >= sizeof(int)) {
        *(int *) value = fake_error;
        *len = sizeof(int);
        return 0;
    }
    return __real_getsockopt(fd, level, name, value, len);
}

static int guest_so_error(fd_t sock, addr_t mem) {
    dword_t len = 4;
    assert(!user_write(mem + 8, &len, sizeof(len)));
    int_t err = sys_getsockopt(sock, SOL_SOCKET_, SO_ERROR_, mem, mem + 8);
    if (err < 0)
        return err;
    dword_t value;
    assert(!user_read(mem, &value, sizeof(value)));
    return (int) value;
}

int main(void) {
    alarm(30);
    char root[] = "/tmp/host-sock-so-error-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    addr_t mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    fd_t sock = sys_socket(AF_INET_, SOCK_STREAM_, 0);
    assert(sock >= 0);

    fake_error = EBADF;
    int defunct = guest_so_error(sock, mem);
    fake_error = ECONNREFUSED;
    int refused = guest_so_error(sock, mem);
    fake_error = -1;
    int none = guest_so_error(sock, mem);
    // Linux errno numbers, as the guest has them.
    printf("  SO_ERROR: host EBADF -> %d, ECONNREFUSED -> %d, none -> %d\n", defunct, refused, none);
    if (defunct != 104 || refused != 111 || none != 0) {
        printf("sock-so-error: FAILED\n");
        return 1;
    }
    printf("sock-so-error-ok\n");
    return 0;
}
