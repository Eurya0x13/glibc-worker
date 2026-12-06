//! Validate one descriptor-relative ELF image without mapping the file.
const std = @import("std");
const elf = std.elf;
const linux = std.os.linux;
const arch = @import("builtin").target.cpu.arch;

pub const max_headers = 64;
pub const InvalidImage = error{InvalidImage};

pub const File = extern struct {
    fd: c_int,
    size: u64,
    device: u64,
    inode: u64,
    read_at: *const fn (c_int, [*]u8, usize, u64) callconv(.c) c_int,

    fn read(self: *const File, offset: u64, bytes: []u8) InvalidImage!void {
        if (!withinFile(offset, bytes.len, self.size) or
            self.read_at(self.fd, bytes.ptr, bytes.len, offset) == 0)
            return error.InvalidImage;
    }
};

pub const Image = extern struct {
    base: ?[*]u8,
    entry: ?[*]u8,
    size: usize,
    header: elf.Elf64.Ehdr,
    device: u64,
    inode: u64,
};

pub const Headers = struct {
    elf_header: elf.Elf64.Ehdr,
    programs: [max_headers]elf.Elf64.Phdr,

    pub fn segments(self: *const Headers) []const elf.Elf64.Phdr {
        return self.programs[0..self.elf_header.phnum];
    }
};

pub fn withinFile(offset: u64, length: u64, size: u64) bool {
    return offset <= size and length <= size - offset;
}

pub fn readHeaders(file: *const File) InvalidImage!Headers {
    const machine: elf.EM = switch (arch) {
        .aarch64 => .AARCH64,
        .x86_64 => .X86_64,
        else => @compileError("unsupported bootstrap architecture"),
    };

    var headers: Headers = undefined;
    const header = &headers.elf_header;
    try file.read(0, std.mem.asBytes(header));
    if (!std.mem.eql(u8, header.ident[0..4], "\x7fELF") or
        header.ident[elf.EI_CLASS] != elf.ELFCLASS64 or
        header.ident[elf.EI_DATA] != elf.ELFDATA2LSB or
        header.machine != machine or header.phentsize != @sizeOf(elf.Elf64.Phdr) or
        header.phnum == 0 or header.phnum > max_headers)
        return error.InvalidImage;

    try file.read(header.phoff, std.mem.sliceAsBytes(headers.programs[0..header.phnum]));
    return headers;
}

fn validateProgram(file: *const File) InvalidImage!void {
    const headers = try readHeaders(file);
    const header = headers.elf_header;
    if ((header.type != .DYN and header.type != .EXEC) or header.entry == 0)
        return error.InvalidImage;

    var interpreter = false;
    var executable_entry = false;
    for (headers.segments()) |segment| {
        interpreter = interpreter or segment.type == .INTERP;
        executable_entry = executable_entry or (segment.type == .LOAD and segment.flags.X and
            header.entry >= segment.vaddr and header.entry - segment.vaddr < segment.filesz);
    }
    if (!interpreter or !executable_entry) return error.InvalidImage;
}

const NoteError = InvalidImage || error{InvalidIdentity};
const Identity = struct {
    owner: [4]u8,
    note_type: u32,
    word: u32,
};

fn checkNotes(file: *const File, segment: elf.Elf64.Phdr, identity: Identity) NoteError!bool {
    if (!withinFile(segment.offset, segment.filesz, file.size)) return error.InvalidImage;

    const end = segment.offset + segment.filesz;
    var position = segment.offset;
    while (position < end) {
        var note: elf.Elf64_Nhdr = undefined;
        if (@sizeOf(@TypeOf(note)) > end - position) return error.InvalidImage;
        try file.read(position, std.mem.asBytes(&note));
        position += @sizeOf(@TypeOf(note));

        const name_size = std.mem.alignForward(u64, note.n_namesz, 4);
        const desc_size = std.mem.alignForward(u64, note.n_descsz, 4);
        const length = name_size + desc_size;
        if (length > end - position) return error.InvalidImage;
        if (note.n_type == identity.note_type and note.n_namesz == identity.owner.len and
            note.n_descsz == @sizeOf(@TypeOf(identity.word)))
        {
            var payload: [8]u8 = undefined;
            try file.read(position, &payload);
            if (std.mem.eql(u8, payload[0..4], &identity.owner)) {
                if (std.mem.readInt(u32, payload[4..8], .little) != identity.word)
                    return error.InvalidIdentity;
                return true;
            }
        }
        position += length;
    }
    return false;
}

fn validateNote(file: *const File, identity: Identity) NoteError!void {
    const headers = try readHeaders(file);
    if (headers.elf_header.type != .DYN and headers.elf_header.type != .EXEC)
        return error.InvalidImage;

    for (headers.segments()) |segment| {
        // The service identity uses four-byte notes. GNU property notes may
        // have eight-byte alignment and are outside this format.
        if (segment.type == .NOTE and segment.@"align" <= 4 and
            try checkNotes(file, segment, identity)) return;
    }
    return error.InvalidIdentity;
}

fn cProgram(file: *const File) callconv(.c) c_int {
    validateProgram(file) catch return @intFromEnum(linux.E.NOEXEC);
    return 0;
}

fn cNote(file: *const File, owner: *const [4]u8, note_type: u32, word: u32) callconv(.c) c_int {
    validateNote(file, .{ .owner = owner.*, .note_type = note_type, .word = word }) catch |err|
        return switch (err) {
            error.InvalidImage => @intFromEnum(linux.E.NOEXEC),
            error.InvalidIdentity => @intFromEnum(linux.E.LIBBAD),
        };
    return 0;
}

comptime {
    if (@sizeOf(Image) != 104 or @offsetOf(Image, "header") != 24 or
        @sizeOf(File) != 40 or @offsetOf(File, "read_at") != 32)
        @compileError("bootstrap ELF C ABI");
    @export(&cProgram, .{ .name = "gw_bootstrap_program", .visibility = .hidden });
    @export(&cNote, .{ .name = "gw_bootstrap_note", .visibility = .hidden });
}
