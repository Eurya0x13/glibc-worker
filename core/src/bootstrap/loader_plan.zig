//! Plan the fixed, file-backed load segments of the pinned GNU interpreter.
//! The Host adapter owns the descriptor, address reservation and protections.
const std = @import("std");
const elf = std.elf;
const linux = std.os.linux;

const max_headers = 64;
const segment_limit = 16 * 1024 * 1024;

const Segment = extern struct {
    page_offset: usize,
    page_size: usize,
    image_offset: usize,
    file_size: usize,
    file_offset: u64,
    protection: c_int,
};

const Plan = extern struct {
    mapped_size: usize,
    count: usize,
    segments: [max_headers]Segment,
};

const InvalidImage = error{InvalidImage};

fn withinFile(offset: u64, length: u64, size: u64) bool {
    return offset <= size and length <= size - offset;
}

fn planSegment(header: elf.Elf64.Phdr, file_size: u64, page_size: usize) InvalidImage!Segment {
    const flags = header.flags;
    if (header.filesz > header.memsz or !withinFile(header.offset, header.filesz, file_size) or
        header.vaddr >= segment_limit or header.memsz >= segment_limit or (flags.W and flags.X))
        return error.InvalidImage;

    const image_offset: usize = @intCast(header.vaddr);
    const end = std.math.add(usize, image_offset, @intCast(header.memsz)) catch return error.InvalidImage;
    const page_offset = std.mem.alignBackward(usize, image_offset, page_size);
    const rounded_end = std.math.add(usize, end, page_size - 1) catch return error.InvalidImage;
    const page_end = std.mem.alignBackward(usize, rounded_end, page_size);

    const protection: linux.PROT = .{ .READ = flags.R, .WRITE = flags.W, .EXEC = flags.X };
    return .{
        .page_offset = page_offset,
        .page_size = page_end - page_offset,
        .image_offset = image_offset,
        .file_size = @intCast(header.filesz),
        .file_offset = header.offset,
        .protection = @bitCast(protection),
    };
}

fn planLoader(header: *const elf.Elf64.Ehdr, headers: [*]const elf.Elf64.Phdr, file_size: u64, page_size: usize) InvalidImage!Plan {
    if (header.type != .DYN or header.phnum == 0 or header.phnum > max_headers or
        page_size == 0 or !std.math.isPowerOfTwo(page_size))
        return error.InvalidImage;

    const header_bytes = @as(u64, header.phnum) * @sizeOf(elf.Elf64.Phdr);
    if (!withinFile(header.phoff, header_bytes, file_size)) return error.InvalidImage;
    const headers_end = header.phoff + header_bytes;

    var plan: Plan = .{ .mapped_size = 0, .count = 0, .segments = undefined };
    var entry_mapped = false;
    var headers_mapped = false;
    for (headers[0..header.phnum]) |segment| {
        if (segment.type != .LOAD or segment.memsz == 0) continue;

        const mapping = try planSegment(segment, file_size, page_size);
        if (mapping.page_offset < plan.mapped_size) return error.InvalidImage;
        plan.mapped_size = mapping.page_offset + mapping.page_size;
        plan.segments[plan.count] = mapping;
        plan.count += 1;

        if (segment.flags.X and header.entry >= segment.vaddr and
            header.entry - segment.vaddr < segment.memsz)
            entry_mapped = true;
        if (segment.vaddr == 0 and segment.offset == 0 and segment.filesz >= headers_end)
            headers_mapped = true;
    }
    if (plan.count == 0 or !entry_mapped or !headers_mapped) return error.InvalidImage;
    return plan;
}

fn cPlan(header: *const elf.Elf64.Ehdr, headers: [*]const elf.Elf64.Phdr, file_size: u64, page_size: usize, out: *Plan) callconv(.c) c_int {
    out.* = planLoader(header, headers, file_size, page_size) catch return @intFromEnum(linux.E.NOEXEC);
    return 0;
}

comptime {
    if (@sizeOf(Segment) != 48 or @offsetOf(Plan, "segments") != 16)
        @compileError("bootstrap planner C ABI");
    @export(&cPlan, .{ .name = "gw_bootstrap_plan", .visibility = .hidden });
}
