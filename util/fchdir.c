#include <fcntl.h>
#include <unistd.h>
#include "util/sync.h"

static lock_t fchdir_lock = LOCK_INITIALIZER;
static int fchdir_saved = -1;

// The working directory is the process's: it is put back on unlock, so
// that nothing else sees it moved (native programs, relative host paths).
void lock_fchdir(int dirfd) {
    lock(&fchdir_lock);
    fchdir_saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fchdir(dirfd) < 0) {
        // Nothing moved.
    }
}

void unlock_fchdir() {
    if (fchdir_saved >= 0) {
        if (fchdir(fchdir_saved) < 0) {
            // The old directory is gone; stay where we are.
        }
        close(fchdir_saved);
        fchdir_saved = -1;
    }
    unlock(&fchdir_lock);
}
