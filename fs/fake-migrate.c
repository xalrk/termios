#include "kernel/fs.h"
#include "debug.h"
#include "kernel/errno.h"
#include "fs/fake-db.h"
#include "fs/sqlutil.h"

// The value of the user_version pragma is used to decide what needs migrating.

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
static struct migration {
    const char *sql;
    // Only adds what the rest works without. When there is no space for it, the
    // file system is mounted as it is, and the next mount tries again.
    bool optional;
} migrations[] = {
    // version 1: add another index
    {
        "create index inode_to_path on paths (inode, path);"
    },
    // version 2: add foreign key constraint on paths, create trigger to automatically cleanup stats
    {
        "create table paths_new (path blob primary key, inode integer references stats(inode));"
        "insert into paths_new select * from paths where exists (select 1 from stats where inode = paths.inode);"
        "drop table paths; alter table paths_new rename to paths;"
        "create index inode_to_path on paths (inode, path);"
        "delete from stats where not exists (select 1 from paths where inode = stats.inode);"
        "create trigger delete_path after delete on paths "
        "when not exists (select 1 from paths where inode = old.inode) "
        "begin "
            "delete from stats where not exists (select 1 from paths where inode = old.inode) and inode = old.inode; "
        "end;"
    },
    // version 3: the trigger was a mistake
    {
        "drop trigger delete_path"
    },
    // version 4: what files under bind mounts looked like on the host when
    // their guest metadata was last confirmed (see fs/fake.c). A table of its
    // own rather than columns of stats: code from before this version copies
    // stats with "select *" and ignores tables it does not know. The trigger
    // lives in the database, so it also keeps the table clean under such code.
    {
        "create table if not exists bind_meta (inode integer primary key, host_dev integer, "
            "host_ino integer, size integer, mtime_ns integer, birth_ns integer);"
        "create index if not exists bind_meta_host on bind_meta (host_dev, host_ino);"
        "create trigger if not exists bind_meta_cleanup after delete on stats "
        "begin delete from bind_meta where inode = old.inode; end;",
        .optional = true,
    },
    // version 5: extended attributes, for the same reasons in a table of
    // their own with a trigger. A build from before this version leaves the
    // version number and the table alone. Its rebuild gives every file a new
    // inode number and deletes the old rows, attributes included; they are
    // lost then, but never found on another file.
    {
        FAKEFS_XATTRS_SQL,
        .optional = true,
    },
    // version 6: the bind mount points whose owner is decided (see
    // bind_point_own in fs/fake.c). By path, so that a rebuild, which gives
    // every file a new inode number, does not forget them.
    {
        "create table if not exists bind_points (path text primary key);",
        .optional = true,
    },
};

int fakefs_migrate(struct fakefs_db *fs, int UNUSED(root_fd)) {
    sqlite3 *db = fs->db;
    int err;
    int version = 0;
    char *set_version = NULL;
    sqlite3_stmt *user_version = PREPARE("pragma user_version");
    STEP(user_version);
    version = sqlite3_column_int(user_version, 0);
    FINALIZE(user_version);

    // Each version is a transaction of its own: one that does not fit leaves
    // those before it.
    int versions = sizeof(migrations)/sizeof(migrations[0]);
    for (; version < versions; version++) {
        // for some reason placeholders aren't allowed in pragmas
        set_version = sqlite3_mprintf("pragma user_version = %d", version + 1);
        if (set_version == NULL)
            return _ENOMEM;
        EXEC("begin");
        EXEC(migrations[version].sql);
        EXEC(set_version);
        EXEC("commit");
        sqlite3_free(set_version);
        set_version = NULL;
    }
    return 0;

sql_error:
    err = fake_db_error(fs, "upgrade");
    sqlite3_free(set_version);
    fake_db_undo(fs);
    if (err == _ENOSPC && version < versions && migrations[version].optional) {
        printk("fakefs: no space to upgrade the database from version %d, going on without\n", version);
        return 0;
    }
    return err;
}
