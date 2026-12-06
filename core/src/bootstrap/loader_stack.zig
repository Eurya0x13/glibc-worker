//! Plan and encode the synthetic LP64 SysV stack consumed by GNU ld.so.
const std = @import("std");
const elf = std.elf;
const linux = std.os.linux;
const Image = @import("loader_elf.zig").Image;

const max_args = 16;
const reserved = 4096;
const alignment = 16;
const aux_capacity = 24;
const entropy_size = 16;
const variables = [_][:0]const u8{ "LC_ALL=C", "GLIBC_TUNABLES=glibc.pthread.rseq=0" };
const platform = switch (@import("builtin").target.cpu.arch) {
    .aarch64 => "aarch64",
    .x86_64 => "x86_64",
    else => @compileError("unsupported bootstrap architecture"),
};

// Private keys read by the pinned glibc patch. See loader_auxv.h.
const loader_device = 0x47570001;
const loader_inode = 0x47570002;

const Values = extern struct {
    page_size: usize,
    uid: usize,
    euid: usize,
    gid: usize,
    egid: usize,
    hwcap: usize,
    hwcap2: usize,
    clock_ticks: usize,
    vdso: usize,
    entropy: [entropy_size]u8,
};

const InvalidStack = error{InvalidStack};

const Layout = struct {
    top: usize,
    program_headers: usize,
    argc: usize,
    arguments: [max_args][]const u8 = undefined,

    fn boundedText(text: [*]const u8, remaining: *usize) InvalidStack![]const u8 {
        // The C input need only be readable up to and including its NUL.
        var length: usize = 0;
        while (length < remaining.* and text[length] != 0) : (length += 1) {}
        if (length == remaining.*) return error.InvalidStack;
        remaining.* -= length + 1;
        return text[0 .. length + 1];
    }

    fn create(image: *const Image, stack: [*]u8, size: usize, arguments: [*]const ?[*]const u8, argc: usize) InvalidStack!Layout {
        if (argc == 0 or argc > max_args or image.entry == null) return error.InvalidStack;
        const base = image.base orelse return error.InvalidStack;
        const program_headers = std.math.add(usize, @intFromPtr(base), image.header.phoff) catch return error.InvalidStack;
        const top = std.math.add(usize, @intFromPtr(stack), size) catch return error.InvalidStack;

        const words = 1 + argc + 1 + variables.len + 1 + aux_capacity * 2;
        const frame_budget = words * @sizeOf(usize) + entropy_size + alignment - 1;
        if (size < reserved + frame_budget) return error.InvalidStack;

        var layout: Layout = .{ .top = top, .program_headers = program_headers, .argc = argc };
        var remaining = size - reserved - frame_budget;
        for (arguments[0..argc], layout.arguments[0..argc]) |arg, *text| {
            text.* = try boundedText(arg orelse return error.InvalidStack, &remaining);
        }
        for (variables) |text| {
            if (text.len + 1 > remaining) return error.InvalidStack;
            remaining -= text.len + 1;
        }
        if (platform.len + 1 > remaining) return error.InvalidStack;
        return layout;
    }
};

const Cursor = struct {
    position: usize,

    fn push(self: *Cursor, bytes: []const u8) usize {
        self.position -= bytes.len;
        const target: [*]u8 = @ptrFromInt(self.position);
        @memcpy(target[0..bytes.len], bytes);
        return self.position;
    }
};

fn encode(layout: *const Layout, image: *const Image, values: *const Values) *anyopaque {
    var cursor = Cursor{ .position = layout.top };
    var argv: [max_args]usize = undefined;
    for (layout.arguments[0..layout.argc], argv[0..layout.argc]) |text, *pointer| {
        pointer.* = cursor.push(text);
    }
    var envp: [variables.len]usize = undefined;
    for (variables, &envp) |text, *pointer| {
        pointer.* = cursor.push(text[0 .. text.len + 1]);
    }
    const platform_address = cursor.push(platform[0 .. platform.len + 1]);
    const random_address = cursor.push(&values.entropy);

    const aux = [_][2]usize{
        .{ elf.AT_PHDR, layout.program_headers },
        .{ elf.AT_PHENT, @sizeOf(elf.Elf64.Phdr) },
        .{ elf.AT_PHNUM, image.header.phnum },
        .{ elf.AT_ENTRY, @intFromPtr(image.entry.?) },
        .{ elf.AT_BASE, 0 },
        .{ elf.AT_PAGESZ, values.page_size },
        .{ elf.AT_UID, values.uid },
        .{ elf.AT_EUID, values.euid },
        .{ elf.AT_GID, values.gid },
        .{ elf.AT_EGID, values.egid },
        .{ elf.AT_SECURE, 0 },
        .{ elf.AT_HWCAP, values.hwcap },
        .{ elf.AT_HWCAP2, values.hwcap2 },
        .{ elf.AT_CLKTCK, values.clock_ticks },
        .{ elf.AT_SYSINFO_EHDR, values.vdso },
        .{ elf.AT_PLATFORM, platform_address },
        .{ elf.AT_RANDOM, random_address },
        .{ elf.AT_EXECFN, argv[0] },
        .{ loader_device, image.device },
        .{ loader_inode, image.inode },
        .{ elf.AT_NULL, 0 },
    };
    comptime std.debug.assert(aux.len <= aux_capacity);

    const words = 1 + layout.argc + 1 + envp.len + 1 + aux.len * 2;
    const address = std.mem.alignBackward(usize, cursor.position - words * @sizeOf(usize), alignment);
    const output: [*]usize = @ptrFromInt(address);
    output[0] = layout.argc;
    @memcpy(output[1 .. 1 + layout.argc], argv[0..layout.argc]);
    output[layout.argc + 1] = 0;
    @memcpy(output[layout.argc + 2 ..][0..envp.len], &envp);
    output[layout.argc + 2 + envp.len] = 0;
    @memcpy(std.mem.sliceAsBytes(output[layout.argc + 3 + envp.len .. words]), std.mem.asBytes(&aux));
    return @ptrFromInt(address);
}

const ReadValues = *const fn (*Values) callconv(.c) c_int;

fn cBuild(image: *const Image, stack: ?[*]u8, size: usize, arguments: ?[*]const ?[*]const u8, argc: usize, read_values: ReadValues, out: ?*?*anyopaque) callconv(.c) c_int {
    const invalid = @intFromEnum(linux.E.INVAL);
    const result = out orelse return invalid;
    const layout = Layout.create(image, stack orelse return invalid, size, arguments orelse return invalid, argc) catch return invalid;

    var values: Values = undefined;
    const status = read_values(&values);
    if (status != 0) return status;

    result.* = encode(&layout, image, &values);
    return 0;
}

comptime {
    if (@sizeOf(Values) != 88 or @offsetOf(Values, "entropy") != 72)
        @compileError("bootstrap stack C ABI");
    @export(&cBuild, .{ .name = "gw_bootstrap_build_stack", .visibility = .hidden });
}
