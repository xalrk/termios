#ifndef KERNEL_XATTR_H
#define KERNEL_XATTR_H

#include <stdbool.h>

// Linux's limits on extended attributes: a name's bytes, a value's bytes, and
// the bytes of all the names of one file with their zero bytes.
#define XATTR_NAME_MAX_ 255
#define XATTR_SIZE_MAX_ 65536
#define XATTR_LIST_MAX_ 65536

// flags of setxattr
#define XATTR_CREATE_ 1  // EEXIST when the file has the attribute
#define XATTR_REPLACE_ 2 // ENODATA when it does not

// Whether listxattr tells the current task of this attribute: trusted.* is
// for root alone.
bool xattr_listed(const char *name);

#endif
