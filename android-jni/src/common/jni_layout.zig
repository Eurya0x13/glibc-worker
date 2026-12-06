//! Parse Java method descriptors once at the boundary. The plan describes
//! the JNI ABI and contains no VM or libc pointers.
const max_args = 255;
const max_bytes = 65535;
pub const max_registration = 65535;
const valid = 0;
const invalid = 1;
const capacity = 2;

pub const Plan = extern struct {
    hash: u32 = 0,
    count: u16 = 0,
    result: u8 = 0,
    types: [max_args]u8 = @splat(0),
};

const DescriptorError = error{ Invalid, Capacity };

fn field(text: []const u8, cursor: *usize) DescriptorError!u8 {
    var pos = cursor.*;
    const start = pos;
    while (pos < text.len and text[pos] == '[') : (pos += 1) {
        if (pos - start == max_args) return error.Capacity;
    }
    if (pos == text.len) return error.Invalid;
    const kind = text[pos];
    pos += 1;
    switch (kind) {
        'Z', 'B', 'C', 'S', 'I', 'J', 'F', 'D' => {},
        'L' => {
            var component = pos;
            while (pos < text.len and text[pos] != ';') : (pos += 1) {
                switch (text[pos]) {
                    '.', '[' => return error.Invalid,
                    '/' => {
                        if (pos == component) return error.Invalid;
                        component = pos + 1;
                    },
                    else => {},
                }
            }
            if (pos == text.len or pos == component) return error.Invalid;
            pos += 1;
        },
        else => return error.Invalid,
    }
    cursor.* = pos;
    return if (text[start] == '[') 'L' else kind;
}

fn status(err: DescriptorError) c_int {
    return switch (err) {
        error.Invalid => invalid,
        error.Capacity => capacity,
    };
}

fn parse(source: ?[*:0]const u8, plan: *Plan) callconv(.c) c_int {
    const input = source orelse return invalid;
    var length: usize = 0;
    while (length <= max_bytes and input[length] != 0) : (length += 1) {}
    if (length > max_bytes) return capacity;

    const text = input[0..length];
    if (text.len < 3 or text[0] != '(') return invalid;
    plan.* = .{};
    var pos: usize = 1;
    var slots: usize = 0;
    while (pos < text.len and text[pos] != ')') {
        const kind = field(text, &pos) catch |err| return status(err);
        slots += if (kind == 'J' or kind == 'D') @as(usize, 2) else 1;
        if (slots > max_args) return capacity;
        plan.types[plan.count] = kind;
        plan.count += 1;
        plan.hash = plan.hash *% 31 +% kind;
    }
    if (pos + 1 >= text.len) return invalid;

    pos += 1;
    plan.result = if (text[pos] == 'V') result: {
        pos += 1;
        break :result 'V';
    } else field(text, &pos) catch |err| return status(err);
    if (pos != text.len) return invalid;
    plan.hash = plan.hash *% 31 +% plan.result;
    return valid;
}

pub fn exportParser() void {
    @export(&parse, .{ .name = "gw_jni_parse", .visibility = .hidden });
}

comptime {
    if (@sizeOf(Plan) != 264 or @offsetOf(Plan, "types") != 7)
        @compileError("JNI descriptor plan ABI");
}
