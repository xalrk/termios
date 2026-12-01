#ifndef GUEST_FILES_H
#define GUEST_FILES_H

// Subcommands of termios that move files between iOS and the guest: files,
// mounts, export and quicklook. Same handler contract as the commands in
// GuestCommandsSupport.h.

int guest_files_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_mounts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_export_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
int guest_quicklook_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

#endif
