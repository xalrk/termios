# termios setup profile
# name: zig
# summary: Zig compiler from Alpine (includes its LLVM libraries)
# packages: zig

profile_test() {
    zig version || return 1
    _d=$(mktemp -d) || return 1
    printf 'const std = @import("std");\npub fn main() void {\n    std.debug.print("hello from Zig\\n", .{});\n}\n' > "$_d/hello.zig"
    (cd "$_d" && ZIG_GLOBAL_CACHE_DIR="$_d/cache" zig run hello.zig)
    _rc=$?
    rm -rf "$_d"
    return $_rc
}
