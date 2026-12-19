//! Inspect file-backed ELF metadata without mapping or loading dependencies.
const std = @import("std");
const elf = std.elf;
const options = @import("route_options");

pub const panic = std.debug.FullPanic(struct {
    fn trap(_: []const u8, _: ?usize) noreturn {
        @trap();
    }
}.trap);

const Limits = struct {
    const program_headers = 128;
    const dynamic_entries = 512;
    const name_bytes = 256;
    const version_groups = 64;
    const group_versions = 256;
};

const Failure = error{
    PathRequired,
    OpenFailed,
    NotRegular,
    UnreadableMetadata,
    InvalidHeader,
    TooManyHeaders,
    InvalidDynamicTable,
    TooManyDynamicEntries,
    MissingDynamicTerminator,
    UnmappedMetadata,
    InvalidStringIndex,
    NameTooLong,
    UnterminatedName,
    MissingVersionTable,
    TooManyVersionGroups,
    TooManyVersions,
    InvalidVersionGroup,
    ExtraVersionGroups,
    InvalidVersionGroupLink,
    ExtraVersions,
    InvalidVersionLink,
};

const Route = enum(c_int) { invalid = -1, platform = 0, glibc = 1 };
const Diagnostic = extern struct {
    code: c_int = 0,
    message: [512]u8 = @splat(0),
};
const ErrorCode = enum(c_int) { argument = 1, image = 3, capacity = 5 };

extern fn open([*:0]const u8, c_int, ...) c_int;
extern fn close(c_int) c_int;
extern fn pread(c_int, [*]u8, usize, i64) isize;
extern fn gw_elf_interrupted() c_int;
extern fn gw_elf_regular_size(c_int, *u64) c_int;

const machine: elf.EM = switch (options.metadata_machine) {
    .x86_64 => .X86_64,
    .aarch64 => .AARCH64,
};
const loader_name = switch (options.metadata_machine) {
    .x86_64 => "ld-linux-x86-64.so.2",
    .aarch64 => "ld-linux-aarch64.so.1",
};

const glibc_names = std.StaticStringMap(void).initComptime(.{
    .{"libc.so.6"},
    .{"libdl.so.2"},
    .{"libm.so.6"},
    .{"libpthread.so.0"},
    .{"librt.so.1"},
    .{"libmvec.so.1"},
    .{"libresolv.so.2"},
    .{"libutil.so.1"},
    .{"libanl.so.1"},
    .{"libBrokenLocale.so.1"},
    .{"libthread_db.so.1"},
    .{"libnss_compat.so.2"},
    .{"libnss_db.so.2"},
    .{"libnss_dns.so.2"},
    .{"libnss_files.so.2"},
    .{"libnss_hesiod.so.2"},
    .{"libnsl.so.1"},
    .{"libstdc++.so.6"},
    .{loader_name},
});

const File = struct {
    fd: c_int,
    size: u64,

    fn read(self: File, offset: u64, bytes: []u8) Failure!void {
        _ = try self.readAtLeast(offset, bytes, bytes.len);
    }

    // A short read is progress. Only the required prefix must be readable.
    fn readAtLeast(self: File, offset: u64, bytes: []u8, required: usize) Failure!usize {
        if (offset > self.size or required > self.size - offset)
            return error.UnreadableMetadata;
        const limit = @min(bytes.len, self.size - offset);
        var done: usize = 0;
        while (done < required) {
            const position = std.math.cast(i64, offset + done) orelse return error.UnreadableMetadata;
            const n = pread(self.fd, bytes.ptr + done, limit - done, position);
            if (n < 0 and gw_elf_interrupted() != 0) continue;
            if (n <= 0) return error.UnreadableMetadata;
            done += @intCast(n);
        }
        return done;
    }

    fn programHeaders(self: File, storage: *[Limits.program_headers]elf.Elf64.Phdr) Failure![]const elf.Elf64.Phdr {
        var header: elf.Elf64.Ehdr = undefined;
        try self.read(0, std.mem.asBytes(&header));
        if (!std.mem.eql(u8, header.ident[0..4], "\x7fELF") or
            header.ident[elf.EI.CLASS] != @intFromEnum(elf.CLASS.@"64") or
            header.ident[elf.EI.DATA] != @intFromEnum(elf.DATA.@"2LSB") or
            header.ident[elf.EI.VERSION] != 1 or header.version != 1 or
            header.type != .DYN or header.machine != machine or
            header.ehsize != @sizeOf(elf.Elf64.Ehdr) or
            header.phentsize != @sizeOf(elf.Elf64.Phdr) or header.phnum == 0)
        {
            return error.InvalidHeader;
        }
        if (header.phnum > storage.len) return error.TooManyHeaders;
        const headers = storage[0..header.phnum];
        try self.read(header.phoff, std.mem.sliceAsBytes(headers));
        return headers;
    }
};

// Version records and their names are interleaved reads from two different
// tables. Keep both windows local to one classification, keyed by file offset.
const Window = struct {
    data: [512]u8 = undefined,
    start: u64 = 0,
    end: u64 = 0,

    fn copy(self: *Window, file: File, offset: u64, remaining: u64, out: []u8) Failure!void {
        if (offset < self.start or offset > self.end or out.len > self.end - offset) {
            const buf = self.data[0..@min(self.data.len, remaining)];
            const n = try file.readAtLeast(offset, buf, out.len);
            self.start = offset;
            self.end = offset + n;
        }
        const index: usize = @intCast(offset - self.start);
        @memcpy(out, self.data[index..][0..out.len]);
    }
};

const Image = struct {
    file: File,
    segments: []const elf.Elf64.Phdr,

    records: *Window,
    names: *Window,

    fn readVirtual(self: Image, address: u64, bytes: []u8, window: *Window) Failure!void {
        for (self.segments) |segment| {
            if (segment.type != .LOAD or address < segment.vaddr) continue;
            const relative = address - segment.vaddr;
            if (relative > segment.filesz or bytes.len > segment.filesz - relative) continue;
            const offset = std.math.add(u64, segment.offset, relative) catch continue;
            return window.copy(self.file, offset, segment.filesz - relative, bytes);
        }
        return error.UnmappedMetadata;
    }

    fn readRecord(self: Image, comptime T: type, address: u64) Failure!T {
        var record: T = undefined;
        try self.readVirtual(address, std.mem.asBytes(&record), self.records);
        return record;
    }
};

const Strings = struct {
    address: u64 = 0,
    size: u64 = 0,

    fn get(self: Strings, image: Image, index: u64, scratch: *[Limits.name_bytes]u8) Failure![]const u8 {
        if (self.address == 0 or index >= self.size) return error.InvalidStringIndex;
        const start = std.math.add(u64, self.address, index) catch return error.InvalidStringIndex;
        const available = self.size - index;
        const window = scratch[0..@min(available, scratch.len)];
        try image.readVirtual(start, window, image.names);
        if (std.mem.indexOfScalar(u8, window, 0)) |end| return window[0..end];
        return if (available > window.len) error.NameTooLong else error.UnterminatedName;
    }
};

const Dynamic = struct {
    entries: []const elf.Elf64_Dyn = &.{},
    strings: Strings = .{},
    versions: Versions = .{},

    fn load(image: Image, storage: *[Limits.dynamic_entries]elf.Elf64_Dyn) Failure!Dynamic {
        var entries: ?[]const elf.Elf64_Dyn = null;
        for (image.segments) |segment| {
            if (segment.type != .DYNAMIC) continue;
            const record_size = @sizeOf(elf.Elf64_Dyn);
            if (entries != null or segment.filesz == 0 or segment.filesz % record_size != 0)
                return error.InvalidDynamicTable;
            const count = segment.filesz / record_size;
            if (count > storage.len) return error.TooManyDynamicEntries;
            const table = storage[0..count];
            try image.file.read(segment.offset, std.mem.sliceAsBytes(table));
            entries = table;
        }

        const table = entries orelse return .{};
        var dynamic: Dynamic = .{};
        for (table, 0..) |entry, index| {
            switch (entry.d_tag) {
                elf.DT_NULL => {
                    dynamic.entries = table[0..index];
                    return dynamic;
                },
                elf.DT_STRTAB => dynamic.strings.address = entry.d_val,
                elf.DT_STRSZ => dynamic.strings.size = entry.d_val,
                elf.DT_VERNEED => dynamic.versions.address = entry.d_val,
                elf.DT_VERNEEDNUM => dynamic.versions.count = entry.d_val,
                else => {},
            }
        }
        return error.MissingDynamicTerminator;
    }

    fn route(self: Dynamic, image: Image) Failure!Route {
        var scratch: [Limits.name_bytes]u8 = undefined;
        var marker = false;
        // Even after finding a GNU name, validate the remaining metadata.
        for (self.entries) |entry| {
            if (entry.d_tag != elf.DT_NEEDED) continue;
            const name = try self.strings.get(image, entry.d_val, &scratch);
            marker = marker or glibc_names.has(name);
        }
        if (try self.versions.hasGlibc(image, self.strings, &scratch)) marker = true;
        return if (marker) .glibc else .platform;
    }
};

const Versions = struct {
    address: u64 = 0,
    count: u64 = 0,

    fn hasGlibc(self: Versions, image: Image, strings: Strings, scratch: *[Limits.name_bytes]u8) Failure!bool {
        if (self.address == 0 and self.count == 0) return false;
        if (self.count > Limits.version_groups) return error.TooManyVersionGroups;
        if (self.address == 0 or self.count == 0) return error.MissingVersionTable;

        var marker = false;
        var address = self.address;
        for (0..self.count) |index| {
            const group = try image.readRecord(elf.Elf64_Verneed, address);
            if (try groupHasGlibc(image, strings, address, group, scratch)) marker = true;
            if (index + 1 == self.count) {
                if (group.vn_next != 0) return error.ExtraVersionGroups;
            } else {
                address = nextAddress(address, group.vn_next, @sizeOf(elf.Elf64_Verneed)) orelse
                    return error.InvalidVersionGroupLink;
            }
        }
        return marker;
    }

    fn groupHasGlibc(image: Image, strings: Strings, address: u64, group: elf.Elf64_Verneed, scratch: *[Limits.name_bytes]u8) Failure!bool {
        if (group.vn_cnt > Limits.group_versions) return error.TooManyVersions;
        if (group.vn_version != 1 or group.vn_cnt == 0) return error.InvalidVersionGroup;
        var auxiliary = nextAddress(address, group.vn_aux, @sizeOf(elf.Elf64_Verneed)) orelse
            return error.InvalidVersionGroup;
        _ = try strings.get(image, group.vn_file, scratch);

        var marker = false;
        for (0..group.vn_cnt) |index| {
            const version = try image.readRecord(elf.Vernaux, auxiliary);
            const name = try strings.get(image, version.name, scratch);
            marker = marker or std.mem.startsWith(u8, name, "GLIBC_");
            if (index + 1 == group.vn_cnt) {
                if (version.next != 0) return error.ExtraVersions;
            } else {
                auxiliary = nextAddress(auxiliary, version.next, @sizeOf(elf.Vernaux)) orelse
                    return error.InvalidVersionLink;
            }
        }
        return marker;
    }

    fn nextAddress(address: u64, distance: u32, minimum: u32) ?u64 {
        if (distance < minimum) return null;
        return std.math.add(u64, address, distance) catch null;
    }
};

fn classify(optional_path: ?[*:0]const u8) Failure!Route {
    const path = optional_path orelse return error.PathRequired;
    // A FIFO with no writer would block before fstat can reject it.
    const flags: std.os.linux.O = .{ .CLOEXEC = true, .NONBLOCK = true };
    const fd = while (true) {
        const result = open(path, @as(c_int, @bitCast(flags)));
        if (result >= 0) break result;
        if (gw_elf_interrupted() == 0) return error.OpenFailed;
    };
    defer _ = close(fd);

    var size: u64 = undefined;
    if (gw_elf_regular_size(fd, &size) == 0) return error.NotRegular;
    const file: File = .{ .fd = fd, .size = size };
    var headers: [Limits.program_headers]elf.Elf64.Phdr = undefined;
    var records: Window = .{};
    var names: Window = .{};
    const image: Image = .{
        .file = file,
        .segments = try file.programHeaders(&headers),
        .records = &records,
        .names = &names,
    };

    var entries: [Limits.dynamic_entries]elf.Elf64_Dyn = undefined;
    const dynamic = try Dynamic.load(image, &entries);
    return dynamic.route(image);
}

fn diagnostic(failure: Failure) Diagnostic {
    const code: ErrorCode = switch (failure) {
        error.PathRequired => .argument,
        error.TooManyHeaders, error.TooManyDynamicEntries, error.NameTooLong, error.TooManyVersionGroups, error.TooManyVersions => .capacity,
        else => .image,
    };
    const message: []const u8 = switch (failure) {
        error.PathRequired => "ELF image path required",
        error.OpenFailed => "Cannot open ELF image for classification",
        error.NotRegular => "ELF image is not a readable regular file",
        error.UnreadableMetadata => "ELF metadata is truncated or unreadable",
        error.InvalidHeader => "Unsupported or invalid ELF header",
        error.TooManyHeaders => "ELF program headers exceed classifier limit",
        error.InvalidDynamicTable => "Invalid or duplicate ELF dynamic table",
        error.TooManyDynamicEntries => "ELF dynamic table exceeds classifier limit",
        error.MissingDynamicTerminator => "ELF dynamic table has no terminator",
        error.UnmappedMetadata => "ELF metadata address is outside file-backed segments",
        error.InvalidStringIndex => "Invalid ELF string table index",
        error.NameTooLong => "ELF metadata name exceeds classifier limit",
        error.UnterminatedName => "ELF metadata name is not terminated",
        error.MissingVersionTable => "ELF version table has no address or count",
        error.TooManyVersionGroups => "ELF version table exceeds classifier limit",
        error.TooManyVersions => "ELF version group exceeds classifier limit",
        error.InvalidVersionGroup => "Invalid ELF version group",
        error.ExtraVersionGroups => "ELF version table exceeds declared count",
        error.InvalidVersionGroupLink => "Invalid ELF version table chain",
        error.ExtraVersions => "ELF version chain exceeds declared count",
        error.InvalidVersionLink => "Invalid ELF version chain",
    };
    var result: Diagnostic = .{ .code = @intFromEnum(code) };
    @memcpy(result.message[0..message.len], message);
    return result;
}

export fn gw_elf_classify(path: ?[*:0]const u8, out: ?*Diagnostic) Route {
    if (out) |value| value.* = .{};
    return classify(path) catch |failure| {
        if (out) |value| value.* = diagnostic(failure);
        return .invalid;
    };
}
