//! A launcher must supply a reviewed family and both exact image digests
//! before the adapter can publish a replacement profile.
const std = @import("std");
const Family = @import("families.zig").Family;

const version = 2;
const digest_length = 64;

const Header = extern struct {
    abi_version: u32,
    struct_size: u32,
};

const Profile = extern struct {
    header: Header,
    family: u32,
    name: [128]u8,
    libjava_sha256: [digest_length + 1]u8,
    libjvm_sha256: [digest_length + 1]u8,
};

const Update = enum(c_int) { stored, invalid, installed };
const ReviewError = error{ InvalidHeader, UnknownFamily, InvalidName, InvalidDigest };

extern const gw_jvm_default_profile: Profile;
extern fn gw_jvm_profile_lock() c_int;
extern fn gw_jvm_profile_unlock() void;

var replacement: ?Profile = null;

fn validateDigest(terminated: *const [digest_length + 1]u8) ReviewError!void {
    if (terminated[digest_length] != 0) return error.InvalidDigest;

    for (terminated[0..digest_length]) |byte| switch (byte) {
        '0'...'9', 'a'...'f' => {},
        else => return error.InvalidDigest,
    };
}

fn review(header: *const Header) ReviewError!Profile {
    // Old callers may have provided only the fixed prefix and a shorter
    // structure, so read the two shared fields before touching v2 fields.
    if (header.abi_version != version or header.struct_size != @sizeOf(Profile))
        return error.InvalidHeader;

    const input: *const Profile = @ptrCast(header);
    if (Family.fromCode(input.family) == null) return error.UnknownFamily;

    const end = std.mem.indexOfScalar(u8, &input.name, 0) orelse return error.InvalidName;
    if (end == 0) return error.InvalidName;
    try validateDigest(&input.libjava_sha256);
    try validateDigest(&input.libjvm_sha256);

    return input.*;
}

pub fn update(input: ?*const Header) callconv(.c) Update {
    const reviewed = review(input orelse return .invalid) catch return .invalid;

    const installed = gw_jvm_profile_lock();
    defer gw_jvm_profile_unlock();
    if (installed != 0) return .installed;

    replacement = reviewed;
    return .stored;
}

// The installer holds the adapter lock until its final read of this value.
pub fn current() callconv(.c) *const Profile {
    if (replacement) |*owned| return owned;
    return &gw_jvm_default_profile;
}

comptime {
    if (@sizeOf(Profile) != 272 or @offsetOf(Profile, "family") != 8 or
        @offsetOf(Profile, "libjvm_sha256") != 205)
        @compileError("Reviewed JVM profile C ABI");
}

test "check prefix before v2 storage and copy the reviewed bytes" {
    const short = Header{ .abi_version = version, .struct_size = @sizeOf(Header) };
    try std.testing.expectError(error.InvalidHeader, review(&short));

    var source: Profile = std.mem.zeroes(Profile);
    source.header = .{ .abi_version = version, .struct_size = @sizeOf(Profile) };
    source.family = @intFromEnum(Family.native_libraries_19);
    @memcpy(source.name[0..4], "name");
    @memset(source.libjava_sha256[0..digest_length], 'e');
    @memset(source.libjvm_sha256[0..digest_length], '1');

    const reviewed = try review(&source.header);
    source.name[0] = 'N';
    try std.testing.expectEqual(@as(u8, 'n'), reviewed.name[0]);

    source.libjvm_sha256[0] = 'A';
    try std.testing.expectError(error.InvalidDigest, review(&source.header));
    source.family = 0;
    try std.testing.expectError(error.UnknownFamily, review(&source.header));
}
