//! Compile the Core runtime without adding a second libc to a Host.
const std = @import("std");
const builtin = @import("builtin");

comptime {
    if (!std.mem.eql(u8, builtin.zig_version_string, "0.16.0"))
        @compileError("core requires exactly Zig 0.16.0");
}

pub fn build(b: *std.Build) void {
    var query = b.standardTargetOptions(.{}).query;
    if (b.resolveTargetQuery(query).result.cpu.arch == .aarch64) {
        query.cpu_features_add.addFeature(@intFromEnum(std.Target.aarch64.Feature.reserve_x18));
    }
    const root = b.createModule(.{
        .root_source_file = b.path("src/core_runtime.zig"),
        .target = b.resolveTargetQuery(query),
        .optimize = .ReleaseFast,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    const object = b.addObject(.{ .name = "core_runtime", .root_module = root });
    object.bundle_compiler_rt = false;
    const install = b.addInstallFileWithDir(object.getEmittedBin(), .prefix, "core_runtime.o");
    b.getInstallStep().dependOn(&install.step);
}
