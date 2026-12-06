//! Borrowed carriers cannot use the GNU thread's general C++ destructor list.
//! Check loaded ELF metadata on the GNU owner before handing a DSO to JNI.
const std = @import("std");
const elf = std.elf;
const linux = std.os.linux;

const Segment = elf.Elf64_Phdr;
const Invalid = error{InvalidElf};

const Image = struct {
    bias: usize,
    segments: []const Segment,

    fn bytesAt(self: Image, address: usize) ?[]const u8 {
        for (self.segments) |ph| {
            if (ph.p_type != elf.PT_LOAD or ph.p_flags & elf.PF_R == 0) continue;
            const low = std.math.add(usize, self.bias, ph.p_vaddr) catch return null;
            const end = std.math.add(usize, low, ph.p_memsz) catch return null;
            if (low <= address and address < end)
                return @as([*]const u8, @ptrFromInt(address))[0 .. end - address];
        }
        return null;
    }

    fn relocated(self: Image, value: usize) Invalid![]const u8 {
        // GNU ld can adjust the pointers in PT_DYNAMIC in place.
        if (self.bytesAt(value)) |span| return span;
        const relative = std.math.add(usize, self.bias, value) catch return error.InvalidElf;
        return self.bytesAt(relative) orelse error.InvalidElf;
    }

    fn dynamic(self: Image) Invalid!?[]const u8 {
        for (self.segments) |ph| {
            if (ph.p_type != elf.PT_DYNAMIC) continue;
            const address = std.math.add(usize, self.bias, ph.p_vaddr) catch return error.InvalidElf;
            const span = self.bytesAt(address) orelse return error.InvalidElf;
            if (ph.p_memsz > span.len) return error.InvalidElf;
            return span[0..ph.p_memsz];
        }
        return null;
    }
};

fn read(comptime T: type, bytes: []const u8, offset: usize) Invalid!T {
    if (offset > bytes.len or @sizeOf(T) > bytes.len - offset)
        return error.InvalidElf;
    return std.mem.bytesToValue(T, bytes[offset..][0..@sizeOf(T)]);
}

// GNU hash omits the initial unhashable symbols. The final bucket's chain
// bounds the searchable suffix, even when there are no section headers.
fn gnuCount(bytes: []const u8, limit: usize) Invalid!usize {
    if (bytes.len < 16) return error.InvalidElf;
    const buckets: usize = try read(u32, bytes, 0);
    const first: usize = try read(u32, bytes, 4);
    const bloom: usize = try read(u32, bytes, 8);
    if (first > limit or bloom > (bytes.len -| 16) / 8)
        return error.InvalidElf;

    const table = 16 + bloom * 8;
    if (buckets > (bytes.len - table) / 4) return error.InvalidElf;
    var last: usize = 0;
    for (0..buckets) |i| last = @max(last, try read(u32, bytes, table + i * 4));
    if (last == 0) return first;
    if (last < first or last >= limit) return error.InvalidElf;

    const chains = bytes[table + buckets * 4 ..];
    var index = last - first;
    while (index < chains.len / 4 and index < limit - first) : (index += 1) {
        if ((try read(u32, chains, index * 4)) & 1 != 0) return first + index + 1;
    }
    return error.InvalidElf;
}

fn unsupported(image: Image, facade: bool) Invalid!bool {
    const dynamic = try image.dynamic() orelse return false;
    var symbols: ?[]const u8 = null;
    var names: ?[]const u8 = null;
    var hash: ?[]const u8 = null;
    var gnu_hash: ?[]const u8 = null;
    var str_size: usize = 0;
    var symbol_size: usize = 0;
    var soname: ?usize = null;

    var offset: usize = 0;
    while (true) : (offset += 16) {
        const tag = try read(i64, dynamic, offset);
        if (tag == elf.DT_NULL) break;
        const value = try read(u64, dynamic, offset + 8);
        switch (tag) {
            elf.DT_SYMTAB => symbols = try image.relocated(value),
            elf.DT_STRTAB => names = try image.relocated(value),
            elf.DT_HASH => hash = try image.relocated(value),
            elf.DT_GNU_HASH => gnu_hash = try image.relocated(value),
            elf.DT_STRSZ => str_size = value,
            elf.DT_SYMENT => symbol_size = value,
            elf.DT_SONAME => soname = value,
            else => {},
        }
    }

    const sym = symbols orelse return error.InvalidElf;
    const strings = names orelse return error.InvalidElf;
    if (str_size > strings.len or symbol_size != @sizeOf(elf.Elf64_Sym))
        return error.InvalidElf;

    const limit = sym.len / symbol_size;
    const count = if (hash) |table|
        try read(u32, table, 4)
    else if (gnu_hash) |table|
        try gnuCount(table, limit)
    else
        return error.InvalidElf;
    if (count > limit) return error.InvalidElf;

    const stdcxx = facade and soname != null and
        std.mem.eql(u8, try stringAt(strings[0..str_size], soname.?), "libstdc++.so.6");
    for (0..count) |i| {
        const symbol = try read(elf.Elf64_Sym, sym, i * symbol_size);
        if (symbol.st_shndx != elf.SHN_UNDEF or symbol.st_name == 0) continue;
        const name = try stringAt(strings[0..str_size], symbol.st_name);
        if (std.mem.eql(u8, name, "__cxa_thread_atexit")) return true;
        if (!stdcxx and std.mem.eql(u8, name, "__cxa_thread_atexit_impl")) return true;
    }
    return false;
}

fn stringAt(strings: []const u8, index: usize) Invalid![]const u8 {
    if (index >= strings.len) return error.InvalidElf;
    const rest = strings[index..];
    const end = std.mem.indexOfScalar(u8, rest, 0) orelse return error.InvalidElf;
    return rest[0..end];
}

fn admit(bias: usize, phdr: [*]const Segment, count: usize, facade: c_int) callconv(.c) c_int {
    const image = Image{ .bias = bias, .segments = phdr[0..count] };
    const reject = unsupported(image, facade != 0) catch return @intFromEnum(linux.E.NOEXEC);
    return if (reject) @intFromEnum(linux.E.OPNOTSUPP) else 0;
}

comptime {
    @export(&admit, .{ .name = "gw_tls_admit_elf", .visibility = .hidden });
}
