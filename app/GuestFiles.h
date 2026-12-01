#ifndef GUEST_FILES_H
#define GUEST_FILES_H

// Guest commands that move files between iOS and the guest: termios-pick,
// termios-mounts, termios-export and termios-quicklook. Same handler contract
// as the commands in GuestCommandsSupport.h.

int guest_pick_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_mounts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_export_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_quicklook_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

#endif
