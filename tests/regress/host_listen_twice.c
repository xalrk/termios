// Host-linked: a socket that listen() runs on twice is linked once into the
// list of listening sockets, so taking it off at close leaves no stale entry.
// Before the fix the second link made the node point to itself; close then
// unlinked only that loop, the list head kept naming the freed socket, and
// the next listener was linked next to it. The sockets here live on the stack,
// so the check reads the list without touching freed memory.
#include <stdio.h>
#include <string.h>
#include "fs/fd.h"
#include "fs/sockrestart.h"

extern const struct fd_ops socket_fdops;

int main(void) {
    static struct fd a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.ops = b.ops = &socket_fdops;

    sockrestart_begin_listen(&a);
    sockrestart_begin_listen(&a);
    sockrestart_end_listen(&a);
    int a_unlinked = list_null(&a.sockrestart.listen);

    sockrestart_begin_listen(&b);
    // b must be the only entry: both of its neighbours are the list head.
    int b_alone = b.sockrestart.listen.next == b.sockrestart.listen.prev &&
        b.sockrestart.listen.next != &a.sockrestart.listen;
    sockrestart_end_listen(&b);

    printf("  %s  the twice-listened socket is off the list after close\n", a_unlinked ? "PASS" : "FAIL");
    printf("  %s  the next listener is the only entry\n", b_alone ? "PASS" : "FAIL");
    if (!a_unlinked || !b_alone)
        return 1;
    printf("listen-twice-ok\n");
    return 0;
}
