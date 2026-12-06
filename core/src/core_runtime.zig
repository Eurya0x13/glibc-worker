//! Private ABI adapters for owner admission and architecture state.
comptime {
    _ = @import("bootstrap/owner.zig");
    @import("domain/context.zig").exportHost();
}
