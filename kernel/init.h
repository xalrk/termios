#ifndef KERNEL_INIT_H
#define KERNEL_INIT_H

#include "fs/tty.h"

// Incredibly sloppy. Please do not reference as an example of good API design.
int mount_root(const struct fs_ops *fs, const char *source);
void set_console_device(int major, int minor);
int become_first_process(void);
int become_new_init_child(void);
int create_stdio(const char *file, int major, int minor);
// What udev and the init scripts make in /dev besides device nodes: the links
// fd, stdin, stdout and stderr, and the directory shm. Names that exist stay.
void create_dev_links(void);
int create_piped_stdio(void);

#endif
