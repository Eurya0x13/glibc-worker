//! Private POD shared with full_protocol.h. The same-carrier handoff never
//! publishes the three atomic mailbox words.
pub const Frame = extern struct {
    depth: c_int,
    request: c_int,
    response: c_int,
    active: c_int,
    module: u64,
    api: c_int,
    failure: c_int,
    arguments: [8]u64,
    result: u64,
};

comptime {
    if (@sizeOf(Frame) != 104 or @alignOf(Frame) != 8 or
        @offsetOf(Frame, "module") != 16 or @offsetOf(Frame, "arguments") != 32)
        @compileError("JNI handoff frame layout does not match C");
}
