#ifndef FS_NETIF_H
#define FS_NETIF_H
#include <sys/types.h>

// The interface requests (SIOCGIF...) of a socket, as netdevice(7) has them.
// The size of the argument, or -1 when cmd is not one of them.
ssize_t netif_ioctl_size(int cmd);
int netif_ioctl(int cmd, void *arg);

#endif
