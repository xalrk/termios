#include <fcntl.h>
#include "kernel/calls.h"
#include "platform/platform.h"

int get_random(char *buf, size_t len) {
    return platform_get_random_bytes(buf, len);
}

#define GRND_NONBLOCK_ 1
#define GRND_RANDOM_ 2
#define GRND_INSECURE_ 4

static dword_t random_to_user(addr_t buf_addr, dword_t len);

dword_t sys_getrandom(addr_t buf_addr, dword_t len, dword_t flags) {
    if (flags & ~(GRND_NONBLOCK_ | GRND_RANDOM_ | GRND_INSECURE_))
        return _EINVAL;
    if ((flags & (GRND_RANDOM_ | GRND_INSECURE_)) == (GRND_RANDOM_ | GRND_INSECURE_))
        return _EINVAL;
    // As much at once as Linux gives.
    if (len > 0x1ffffff)
        len = 0x1ffffff;
    dword_t done = 0;
    do {
        dword_t chunk = len - done < 1 << 20 ? len - done : 1 << 20;
        dword_t res = random_to_user(buf_addr + done, chunk);
        if ((int_t) res < 0)
            return done > 0 ? done : res;
        done += chunk;
    } while (done < len);
    return done;
}

static dword_t random_to_user(addr_t buf_addr, dword_t len) {
    char *buf = malloc(len ? len : 1);
    if (buf == NULL)
        return _ENOMEM;
    if (get_random(buf, len) != 0) {
        free(buf);
        return _EIO;
    }
    if (user_write(buf_addr, buf, len)) {
        free(buf);
        return _EFAULT;
    }
    free(buf);
    return len;
}
