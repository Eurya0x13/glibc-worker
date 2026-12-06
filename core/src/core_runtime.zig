//! Private ABI adapters for owner admission and architecture state.
comptime {
    _ = @import("bootstrap/owner.zig");
    _ = @import("bootstrap/borrowed_carrier.zig");
    _ = @import("domain/signal_contract.zig");
    @import("domain/context.zig").exportHost();
}
