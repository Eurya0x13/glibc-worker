//! Validate the fixed startup record before the Guest can access the session.
const std = @import("std");

const magic = 0x47574a4e49424f54;
const version = 31;
const x86_64 = 2;
const native_unwind = 4;
const x86_bionic_ucontext_size = 816;
const x86_gnu_ucontext_size = 968;
const x86_mcontext_offset = 40;
const x86_kernel_mask_offset = 296;
const again = 11;
const protocol_error = 71;
const image_error = 80;

const Layout = extern struct {
    architecture: u32,
    features: u32,
    session: u32,
    bridge_offset: u32,
    context: u32,
    exchange: u32,
    bridge: u32,
    carrier: u32,
    rpc: u32,
    call: u32,
    contexts: u32,
    frames: u32,
    modules: u32,
    page_items: u32,
    siginfo: u32,
    ucontext: u32,
    sigmask: u32,
    mcontext: u32,
};

const Record = extern struct {
    magic: u64,
    version: u32,
    size: u32,
    identity: [32]u8,
    layout: Layout,
    jni_version: u32,
    reserved: u32,
    required: u64,
    session_address: u64,
    complete: c_int,
    failure: c_int,
    accepted: u64,
};

fn capabilities(kind: c_uint) callconv(.c) u64 {
    const adoption = 1;
    const stop_quiescent = 4;
    const base = adoption | stop_quiescent;
    return switch (kind) {
        1 => base,
        2 => base | 32 | 64,
        3 => base | 2 | 8 | 16,
        else => 0,
    };
}

fn protocolMatches(record: *const Record) bool {
    return record.magic == magic and record.version == version and
        record.size == @sizeOf(Record);
}

fn compatible(host: Layout, guest: Layout) bool {
    var host_layout = host;
    if (guest.architecture == x86_64 and guest.features & native_unwind == 0) {
        // Both libcs expose the kernel's 64-bit mask. They can differ in the
        // private floating-point storage following that frame prefix.
        if (host.ucontext < guest.sigmask + @sizeOf(u64)) return false;
        host_layout.ucontext = guest.ucontext;
    }

    if (guest.architecture == x86_64 and guest.features & native_unwind != 0 and
        host.ucontext == x86_bionic_ucontext_size and guest.ucontext == x86_gnu_ucontext_size and
        host.mcontext == x86_mcontext_offset and guest.mcontext == x86_mcontext_offset and
        host.sigmask == x86_kernel_mask_offset and guest.sigmask == x86_kernel_mask_offset)
    {
        // Only kernel-frame fields cross the bridge for this libc pair. A
        // saved getcontext/setcontext record stays with the capturing libc.
        host_layout.ucontext = guest.ucontext;
    }

    return std.meta.eql(host_layout, guest);
}

test "native unwind accepts only the reviewed x86 libc frame pair" {
    var guest = std.mem.zeroes(Layout);
    guest.architecture = x86_64;
    guest.features = native_unwind;
    guest.ucontext = x86_gnu_ucontext_size;
    guest.mcontext = x86_mcontext_offset;
    guest.sigmask = x86_kernel_mask_offset;
    var host = guest;
    host.ucontext = x86_bionic_ucontext_size;
    try std.testing.expect(compatible(host, guest));

    host.ucontext += 8;
    try std.testing.expect(!compatible(host, guest));
    host.ucontext = x86_bionic_ucontext_size;
    host.sigmask += 8;
    try std.testing.expect(!compatible(host, guest));
    host.sigmask = x86_kernel_mask_offset;
    host.session += 8;
    try std.testing.expect(!compatible(host, guest));
}

fn validate(record: *const Record, layout: *const Layout, identity: *const [32]u8, supported: u64) callconv(.c) c_int {
    if (!protocolMatches(record) or record.reserved != 0 or
        record.session_address == 0 or record.session_address % 8 != 0)
        return protocol_error;

    if (!std.mem.eql(u8, &record.identity, identity)) return image_error;
    if (!compatible(record.layout, layout.*) or record.required & ~supported != 0)
        return protocol_error;

    return 0;
}

fn publish(record: *Record, failure: c_int, supported: u64) callconv(.c) void {
    record.failure = failure;
    record.accepted = if (failure == 0) supported else 0;
    @atomicStore(c_int, &record.complete, 1, .release);
}

fn status(record: *const Record) callconv(.c) c_int {
    if (@atomicLoad(c_int, &record.complete, .acquire) != 1) return again;
    if (record.failure != 0) return record.failure;
    if (!protocolMatches(record) or record.required & ~record.accepted != 0)
        return protocol_error;
    return 0;
}

comptime {
    if (@sizeOf(Record) != 160 or @offsetOf(Record, "layout") != 48 or
        @offsetOf(Record, "complete") != 144 or @offsetOf(Record, "accepted") != 152)
        @compileError("fixed JNI startup wire record");
    @export(&capabilities, .{ .name = "gw_jni_boot_capabilities", .visibility = .hidden });
    @export(&validate, .{ .name = "gw_jni_boot_validate", .visibility = .hidden });
    @export(&publish, .{ .name = "gw_jni_boot_complete", .visibility = .hidden });
    @export(&status, .{ .name = "gw_jni_boot_status", .visibility = .hidden });
}
