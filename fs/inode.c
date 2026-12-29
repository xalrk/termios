#include <stdio.h>
#include <stdlib.h>
#include "util/list.h"
#include "kernel/fs.h"
#include "fs/inode.h"
#include "kernel/fsnotify.h"
#include "debug.h"

lock_t inodes_lock = LOCK_INITIALIZER;
#define INODES_HASH_SIZE (1 << 10)
static struct list inodes_hash[INODES_HASH_SIZE];

int current_pid(void);

static struct inode_data *inode_get_data(struct mount *mount, ino_t ino) {
    int index = ino % INODES_HASH_SIZE;
    if (list_null(&inodes_hash[index]))
        list_init(&inodes_hash[index]);
    struct inode_data *inode;
    list_for_each_entry(&inodes_hash[index], inode, chain) {
        if (inode->mount == mount && inode->number == ino)
            return inode;
    }
    return NULL;
}

struct inode_data *inode_get_unlocked(struct mount *mount, ino_t ino) {
    struct inode_data *inode = inode_get_data(mount, ino);
    if (inode == NULL) {
        inode = malloc(sizeof(struct inode_data));
        if (inode == NULL)
            return NULL;
        inode->refcount = 0;
        inode->orphan_pending = false;
        inode->number = ino;
        mount_retain(mount);
        inode->mount = mount;
        inode->socket_id = 0;
        inode->executing = inode->writers = 0;
        atomic_init(&inode->readers, 0);
        atomic_init(&inode->leased, 0);
        list_init(&inode->leases);
        inode->gone = NULL;
        cond_init(&inode->posix_unlock);
        list_init(&inode->posix_locks);
        list_init(&inode->chain);
        lock_init(&inode->lock);
        list_add(&inodes_hash[ino % INODES_HASH_SIZE], &inode->chain);
    }

    inode_retain(inode);
    return inode;
}

struct inode_data *inode_get(struct mount *mount, ino_t ino) {
    lock(&inodes_lock);
    struct inode_data *data = inode_get_unlocked(mount, ino);
    unlock(&inodes_lock);
    return data;
}

void inode_check_orphaned(struct mount *mount, ino_t ino) {
    lock(&inodes_lock);
    struct inode_data *inode = inode_get_data(mount, ino);
    if (inode == NULL)
        mount->fs->inode_orphaned(mount, ino);
    else
        inode->orphan_pending = true;
    unlock(&inodes_lock);
}

bool inode_in_use(struct mount *mount, ino_t ino) {
    lock(&inodes_lock);
    bool in_use = inode_get_data(mount, ino) != NULL;
    unlock(&inodes_lock);
    return in_use;
}

void inode_name_gone(struct mount *mount, ino_t ino, ino_t dir, const char *name) {
    struct gone_name *gone = malloc(sizeof(*gone));
    if (gone == NULL)
        return;
    gone->dir = dir;
    snprintf(gone->name, sizeof(gone->name), "%s", name);
    lock(&inodes_lock);
    struct inode_data *inode = inode_get_data(mount, ino);
    if (inode != NULL) {
        struct gone_name *old = inode->gone;
        inode->gone = gone;
        gone = old;
    }
    unlock(&inodes_lock);
    free(gone);
}

bool inode_gone_name(struct inode_data *inode, struct gone_name *out) {
    lock(&inodes_lock);
    bool found = inode->gone != NULL;
    if (found)
        *out = *inode->gone;
    unlock(&inodes_lock);
    return found;
}

void inode_executing_add(struct inode_data *inode, int delta) {
    lock(&inodes_lock);
    inode->executing += delta;
    unlock(&inodes_lock);
}

bool inode_is_executing(struct mount *mount, ino_t ino) {
    lock(&inodes_lock);
    struct inode_data *inode = inode_get_data(mount, ino);
    bool executing = inode != NULL && inode->executing != 0;
    unlock(&inodes_lock);
    return executing;
}

void inode_retain(struct inode_data *inode) {
    lock(&inode->lock);
    inode->refcount++;
    unlock(&inode->lock);
}

void inode_release(struct inode_data *inode) {
    lock(&inodes_lock);
    lock(&inode->lock);
    if (--inode->refcount == 0) {
        unlock(&inode->lock);
        list_remove(&inode->chain);
        if (inode->orphan_pending && inode->mount->fs->inode_orphaned)
            inode->mount->fs->inode_orphaned(inode->mount, inode->number);
        unlock(&inodes_lock);
        if (fsnotify_active())
            fsnotify_inode_released(inode->mount, inode->number);
        mount_release(inode->mount);
        free(inode->gone);
        free(inode);
    } else {
        unlock(&inode->lock);
        unlock(&inodes_lock);
    }
}
