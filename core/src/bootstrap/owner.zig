//! Own the GNU supervisor admission and the validated image across clone.
const builtin = @import("builtin");
const std = @import("std");
const linux = std.os.linux;

const Config = extern struct {
    loader: ?[*:0]const u8,
    libraries: ?[*:0]const u8,
    program: ?[*:0]const u8,
    args: ?[*]const ?[*:0]const u8,
    count: usize,
};
const Note = extern struct { name: [4]u8, kind: u32, version: u32 };
const Proof = extern struct { tid: c_int = 0, fd: c_int = -1 };
const Image = extern struct {
    base: *anyopaque,
    entry: *anyopaque,
    size: usize,
    elf_header: [64]u8,
    device: u64,
    inode: u64,
};

extern fn gw_bootstrap_check_program([*:0]const u8) c_int;
extern fn gw_bootstrap_open_note([*:0]const u8, *const [4]u8, u32, u32, *c_int) c_int;
extern fn gw_bootstrap_map_checked([*:0]const u8, *Image) c_int;
extern fn gw_bootstrap_stack_checked(Image, *anyopaque, usize, [*]const [*:0]const u8, usize, **anyopaque) c_int;
extern fn launch_guest(c_ulong, *anyopaque, *anyopaque) c_long;
extern fn getpagesize() c_int;
extern fn mmap(?*anyopaque, usize, c_int, c_int, c_int, i64) ?*anyopaque;
extern fn mprotect(*anyopaque, usize, c_int) c_int;
extern fn munmap(?*anyopaque, usize) c_int;
extern fn close(c_int) c_int;
extern fn __errno() *c_int;
extern fn __errno_location() *c_int;
extern fn _exit(c_int) noreturn;

const State = enum(u8) { fresh, starting, started };
var state: State = .fresh;

fn lastError() c_int {
    return switch (builtin.abi) {
        .android => __errno().*,
        else => __errno_location().*,
    };
}

fn setMask(mask: *const u64, old: ?*u64) c_int {
    const result = linux.syscall4(.rt_sigprocmask, 2, @intFromPtr(mask), @intFromPtr(old), 8);
    return if (result > std.math.maxInt(isize)) @intCast(0 -% result) else 0;
}

fn launch(config: *const Config, note: ?*const Note, starting_mask: ?*u64, proof: *Proof) c_int {
    const loader = config.loader orelse return @intFromEnum(linux.E.INVAL);
    const libraries = config.libraries orelse return @intFromEnum(linux.E.INVAL);
    const program = config.program orelse return @intFromEnum(linux.E.INVAL);
    if (loader[0] == 0 or libraries[0] == 0 or program[0] == 0 or config.count > 12)
        return @intFromEnum(linux.E.INVAL);

    var argv: [16][*:0]const u8 = undefined;
    argv[0..4].* = .{ loader, "--library-path", libraries, program };
    if (config.count != 0) {
        const arguments = config.args orelse return @intFromEnum(linux.E.INVAL);
        for (arguments[0..config.count], argv[4..][0..config.count]) |arg, *output| {
            output.* = arg orelse return @intFromEnum(linux.E.INVAL);
        }
    }

    // This state is shared by both SDK entrypoints. Once the kernel creates
    // a thread, its runtime and stack remain process-pinned on all outcomes.
    if (@cmpxchgStrong(State, &state, .fresh, .starting, .acq_rel, .acquire)) |prior|
        return @intFromEnum(if (prior == .started) linux.E.ALREADY else linux.E.BUSY);
    var launched = false;
    defer @atomicStore(State, &state, if (launched) .started else .fresh, .release);

    var fd: c_int = -1;
    defer if (!launched and fd >= 0) {
        _ = close(fd);
    };
    var fd_path: [32]u8 = undefined;
    if (note) |marker| {
        const error_code = gw_bootstrap_open_note(program, &marker.name, marker.kind, marker.version, &fd);
        if (error_code != 0) return error_code;
        argv[3] = std.fmt.bufPrintZ(&fd_path, "/proc/self/fd/{d}", .{fd}) catch return @intFromEnum(linux.E.INVAL);
    } else {
        const error_code = gw_bootstrap_check_program(program);
        if (error_code != 0) return error_code;
    }

    var image: Image = undefined;
    const map_error = gw_bootstrap_map_checked(loader, &image);
    if (map_error != 0) return map_error;
    defer if (!launched) {
        _ = munmap(image.base, image.size);
    };

    const bytes = 2 * 1024 * 1024;
    const page: usize = @intCast(getpagesize());
    const mapping_size = bytes + 2 * page;
    const map_flags: u32 = @bitCast(linux.MAP{ .TYPE = .PRIVATE, .ANONYMOUS = true });
    const mapping = mmap(null, mapping_size, 0, @bitCast(map_flags), -1, 0);
    if (@intFromPtr(mapping) == std.math.maxInt(usize)) return lastError();
    defer if (!launched) {
        _ = munmap(mapping, mapping_size);
    };
    const stack: *anyopaque = @ptrFromInt(@intFromPtr(mapping) + page);
    const writable: u32 = @bitCast(linux.PROT{ .READ = true, .WRITE = true });
    if (mprotect(stack, bytes, @bitCast(writable)) != 0) return lastError();

    var sp: *anyopaque = undefined;
    const stack_error = gw_bootstrap_stack_checked(image, stack, bytes, &argv, config.count + 4, &sp);
    if (stack_error != 0) return stack_error;

    if (starting_mask) |mask| {
        const all: u64 = std.math.maxInt(u64);
        const mask_error = setMask(&all, mask);
        if (mask_error != 0) return mask_error;
    }
    const clone_flags = linux.CLONE.VM | linux.CLONE.FS | linux.CLONE.FILES |
        linux.CLONE.SIGHAND | linux.CLONE.THREAD | linux.CLONE.SYSVSEM;
    const child = launch_guest(clone_flags, sp, image.entry);
    if (starting_mask) |mask| {
        if (setMask(mask, null) != 0) _exit(125);
    }
    if (child <= 0) return if (child < 0) @intCast(-child) else @intFromEnum(linux.E.AGAIN);

    proof.* = .{ .tid = @intCast(child), .fd = fd };
    launched = true;
    return 0;
}

fn startChecked(config: *const Config, note: *const Note, mask: *u64, proof: *Proof) callconv(.c) c_int {
    return launch(config, note, mask, proof);
}

fn releaseProof(proof: *Proof) callconv(.c) void {
    const fd = proof.fd;
    proof.fd = -1;
    if (fd >= 0) _ = close(fd);
}

fn startBorrowed(config: ?*const Config, tid: ?*c_int) callconv(.c) c_int {
    var proof = Proof{};
    const result = launch(config orelse return @intFromEnum(linux.E.INVAL), null, null, &proof);
    if (result == 0) {
        if (tid) |out| out.* = proof.tid;
    }
    return result;
}

comptime {
    if (@sizeOf(Image) != 104 or @sizeOf(Config) != 40)
        @compileError("GNU owner bootstrap C ABI");
    @export(&startBorrowed, .{ .name = "gw_borrowed_owner_start" });
    @export(&startChecked, .{ .name = "gw_owner_start_checked", .visibility = .hidden });
    @export(&releaseProof, .{ .name = "gw_owner_release_proof", .visibility = .hidden });
}
