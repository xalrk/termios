#include "kernel/fs.h"
#include "debug.h"
#include "kernel/errno.h"
#include "fs/fake-db.h"
#include "fs/sqlutil.h"

// The value of the user_version pragma is used to decide what needs migrating.

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
static struct migration {
    const char *sql;
    void (*migrate)(struct fakefs_db *fs);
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
        "begin delete from bind_meta where inode = old.inode; end;"
    },
    // version 5: extended attributes, for the same reasons in a table of
    // their own with a trigger. A build from before this version leaves the
    // version number and the table alone. Its rebuild gives every file a new
    // inode number and deletes the old rows, attributes included; they are
    // lost then, but never found on another file.
    {
        FAKEFS_XATTRS_SQL
    },
};

int fakefs_migrate(struct fakefs_db *fs, int UNUSED(root_fd)) {
    sqlite3 *db = fs->db;
    int err;
    sqlite3_stmt *user_version = PREPARE("pragma user_version");
    STEP(user_version);
    int version = sqlite3_column_int(user_version, 0);
    FINALIZE(user_version);

    EXEC("begin");
    int versions = sizeof(migrations)/sizeof(migrations[0]);
    while (version < versions) {
        struct migration m = migrations[version];
        if (m.sql != NULL)
            EXEC(m.sql);
        if (m.migrate != NULL)
            m.migrate(fs);
        version++;
    }
    // for some reason placeholders aren't allowed in pragmas
    char *pragma_user_version = sqlite3_mprintf("pragma user_version = %d", version);
    EXEC(pragma_user_version);
    sqlite3_free(pragma_user_version);
    EXEC("commit");

    return 0;
}
