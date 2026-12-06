//! Bind a refresh to the admitted physical TP and the current owner lease.
fn matchLease(admitted_tp: usize, physical_tp: usize, held_ticket: u64, live_ticket: u64) callconv(.c) c_int {
    return @intFromBool(admitted_tp != 0 and physical_tp == admitted_tp and
        held_ticket != 0 and live_ticket == held_ticket);
}

fn matchEpoch(owner_epoch: u64, command_epoch: u64) callconv(.c) c_int {
    return @intFromBool(owner_epoch & 1 != 0 and command_epoch == owner_epoch);
}

test "refresh requires the same TP, live ticket and exclusive epoch" {
    const expect = @import("std").testing.expect;
    try expect(matchLease(100, 100, 7, 7) == 1);
    try expect(matchLease(100, 101, 7, 7) == 0);
    try expect(matchLease(100, 100, 7, 8) == 0);
    try expect(matchLease(100, 100, 0, 0) == 0);
    try expect(matchEpoch(3, 3) == 1);
    try expect(matchEpoch(0, 0) == 0);
    try expect(matchEpoch(4, 4) == 0);
    try expect(matchEpoch(5, 3) == 0);
}

comptime {
    @export(&matchLease, .{ .name = "gw_tls_match_lease", .visibility = .hidden });
    @export(&matchEpoch, .{ .name = "gw_tls_match_epoch", .visibility = .hidden });
}
