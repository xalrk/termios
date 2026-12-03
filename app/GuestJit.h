#ifndef GUEST_JIT_H
#define GUEST_JIT_H

// termios jit-exec: runs a JIT lane job (docs/JIT_LANE.md) in a hidden web
// view and writes the response file.
int guest_jit_exec_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

#endif
