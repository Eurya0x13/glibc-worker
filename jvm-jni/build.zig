//! Build the private JVM adapter object with the Host ABI.
const std = @import("std");
const builtin = @import("builtin");

comptime {
    if (!std.mem.eql(u8, builtin.zig_version_string, "0.16.0"))
        @compileError("jvm-jni requires exactly Zig 0.16.0");
}

pub fn build(b: *std.Build) void {
    const requested = b.standardTargetOptions(.{});
    if (requested.result.os.tag != .linux or requested.result.abi.isAndroid())
        std.process.fatal("The JVM adapter is only available for Linux host tests", .{});
    var query = requested.query;
    if (requested.result.cpu.arch == .aarch64)
        query.cpu_features_add.addFeature(@intFromEnum(std.Target.aarch64.Feature.reserve_x18));

    const target = b.resolveTargetQuery(query);
    const root = b.createModule(.{
        .root_source_file = b.path("src/native/jvm_adapter.zig"),
        .target = target,
        .optimize = .ReleaseFast,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    const object = b.addObject(.{ .name = "jvm_adapter", .root_module = root });
    object.bundle_compiler_rt = false;
    const install = b.addInstallFileWithDir(object.getEmittedBin(), .prefix, "jvm_adapter.o");
    b.getInstallStep().dependOn(&install.step);

    const tests = b.addTest(.{
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/native/profiles.zig"),
            .target = target,
            .optimize = .Debug,
        }),
    });
    b.step("test", "Test JVM profile validation").dependOn(&b.addRunArtifact(tests).step);
}
