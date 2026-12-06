//! Shared Host object for ELF classification and module admission.
const route = @import("elf_route.zig");

pub const panic = route.panic;

comptime {
    _ = route;
    if (!@import("route_options").classifier_only) {
        _ = @import("module_registry.zig");
        _ = @import("backend_lifecycle.zig");
    }
}
