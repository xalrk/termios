const std = @import("std");

pub fn main() void {
    var sum: u64 = 0;
    var i: u64 = 1;
    while (i <= 1000) : (i += 1) sum += i;
    std.debug.print("hello from Zig, sum {d}\n", .{sum});
}
