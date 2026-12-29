# termios setup profile
# name: sqlite
# summary: SQLite command-line shell
# packages: sqlite

profile_test() {
    sqlite3 :memory: "create table t(x); insert into t values (1), (2), (39); select 'sqlite ' || sqlite_version() || ' ' || sum(x) from t;" || return 1
}
