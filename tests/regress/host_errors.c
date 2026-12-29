// Host-linked: whatever error number the host gives, the guest gets one that its
// C library knows as an error, -4095 to -1. Numbers without a counterpart were
// beyond those, and a call that failed with one looked like one that succeeded.
#include <errno.h>
#include <stdio.h>
#include "kernel/errno.h"

int main(void) {
    int failures = 0;
    for (int host = 1; host < 200; host++) {
        int guest = err_map(host);
        if (guest >= 0 || guest < -4095) {
            printf("  FAIL  error %d of the host is %d\n", host, guest);
            failures++;
        }
    }
#ifdef __APPLE__
    if (err_map(ENOATTR) != _ENODATA || err_map(EFTYPE) != _EINVAL) {
        printf("  FAIL  the errors that only Darwin has\n");
        failures++;
    }
#endif
    if (failures != 0)
        return 1;
    printf("errors-ok\n");
    return 0;
}
