// Host-linked, with platform_fd_get_path wrapped: the checks of
// host_bind_owner on a host that tells no path for an open file of a mounted
// folder, as some file providers do.
#include <errno.h>
#include <stddef.h>
#include <string.h>

int __real_platform_fd_get_path(int fd, char *out, size_t out_size);

int __wrap_platform_fd_get_path(int fd, char *out, size_t out_size) {
    int err = __real_platform_fd_get_path(fd, out, out_size);
    if (err >= 0 && strstr(out, "/host-bind-owner-") != NULL && strstr(out, "/data") == NULL) {
        errno = ENOENT;
        return -1;
    }
    return err;
}

#include "host_bind_owner.c"
