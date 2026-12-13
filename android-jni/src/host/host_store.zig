//! Single object root for private Host stores. No second libc or TLS runtime.
const std = @import("std");
pub const panic = std.debug.FullPanic(struct {
    fn call(message: []const u8, address: ?usize) noreturn {
        _ = message;
        _ = address;
        @trap();
    }
}.call);
comptime {
    _ = @import("binding_store.zig");
    _ = @import("borrowed_admission.zig");
    _ = @import("array_copy.zig");
    _ = @import("close_transaction.zig");
    _ = @import("command_frame.zig");
    _ = @import("code_origin.zig");
    _ = @import("direct_handoff.zig");
    if (!@import("store_options").vm_handles) {
        _ = @import("entry_references.zig");
        _ = @import("id_intern.zig");
    }
    _ = @import("forward_entry.zig");
    _ = @import("host_lifecycle.zig");
    _ = @import("load_transaction.zig");
    _ = @import("registration_store.zig");
    _ = @import("retirement.zig");
    @import("jni_layout").exportParser();
    _ = @import("bootstrap_wire");
    _ = @import("slot_store.zig");
}
