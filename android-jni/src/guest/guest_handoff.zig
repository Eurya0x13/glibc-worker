//! The GNU service links this object with its own libc and platform adapters.
pub const invoke = @import("direct_handoff.zig").invoke;

comptime {
    _ = @import("direct_handoff.zig");
    _ = @import("elf_executor.zig");
    _ = @import("guest_image_registry.zig");
    _ = @import("tls_lease.zig");
    _ = @import("tls_admission.zig");
    _ = @import("profile_state.zig");
    _ = @import("jni_layout");
    _ = @import("bootstrap_wire");
    @import("borrowed_carrier").exportRetirement();
    @import("domain_context").exportControlReader();
}
