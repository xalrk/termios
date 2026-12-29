// Host-linked: uname with a host name longer than the 65-byte field. The
// name comes from the host or from the user's setting, and it was copied
// with strcpy: a long one overflowed the field (a fortified build aborts).
#include <stdio.h>
#include <string.h>
#include "kernel/calls.h"

extern const char *uname_hostname_override;

int main(void) {
    static char name[300];
    memset(name, 'h', sizeof(name) - 1);
    uname_hostname_override = name;
    struct {
        struct uname uts;
        char guard[16];
    } box;
    memset(box.guard, 0x5a, sizeof(box.guard));
    do_uname(&box.uts);
    for (unsigned i = 0; i < sizeof(box.guard); i++)
        if (box.guard[i] != 0x5a) {
            printf("FAIL: uname wrote past its structure\n");
            return 1;
        }
    if (strlen(box.uts.hostname) != UNAME_LENGTH - 1 || box.uts.hostname[0] != 'h') {
        printf("FAIL: host name is %zu characters, expected %d\n", strlen(box.uts.hostname), UNAME_LENGTH - 1);
        return 1;
    }
    if (strcmp(box.uts.system, "Linux") != 0 || strcmp(box.uts.arch, "aarch64") != 0) {
        printf("FAIL: other fields changed\n");
        return 1;
    }
    printf("uname-long-ok\n");
    return 0;
}
