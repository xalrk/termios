#ifndef KERNEL_PIDFD_H
#define KERNEL_PIDFD_H
#include <stdbool.h>
#include "misc.h"

// The process a pidfd names, or an error. *nonblock is its O_NONBLOCK.
pid_t_ pidfd_get_pid(fd_t f, bool *nonblock);

#endif
