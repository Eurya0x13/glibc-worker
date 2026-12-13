//! Build the native loader object for the embedding Host libc.
const std = @import("std");
const builtin = @import("builtin");

comptime {
    if (!std.mem.eql(u8, builtin.zig_version_string, "0.16.0"))
        @compileError("bionic-dlopen requires exactly Zig 0.16.0");
}

const Machine = enum { x86_64, aarch64 };

pub fn build(b: *std.Build) void {
    const requested = b.standardTargetOptions(.{});
    const cpu = requested.result.cpu.arch;
    if (requested.result.abi.isAndroid() and cpu != .aarch64)
        std.process.fatal("Android requires arm64-v8a", .{});
    var query = requested.query;
    if (cpu == .aarch64) {
        query.cpu_features_add.addFeature(@intFromEnum(std.Target.aarch64.Feature.reserve_x18));
    }

    const machine: Machine = b.option(Machine, "metadata-machine", "ELF machine for metadata-only tests") orelse switch (cpu) {
        .x86_64 => .x86_64,
        .aarch64 => .aarch64,
        else => @panic("Unsupported classifier target"),
    };
    if (requested.result.abi.isAndroid() and machine != .aarch64)
        std.process.fatal("Android requires AArch64 ELF metadata", .{});
    const options = b.addOptions();
    options.addOption(Machine, "metadata_machine", machine);
    const classifier_only = b.option(bool, "classifier-only", "Build only the metadata probe entry") orelse false;
    options.addOption(bool, "classifier_only", classifier_only);

    const root = b.createModule(.{
        .root_source_file = b.path("src/dlopen_host.zig"),
        .target = b.resolveTargetQuery(query),
        .optimize = .ReleaseSafe,
        .pic = true,
        .error_tracing = false,
        .stack_check = false,
        .stack_protector = false,
    });
    root.addOptions("route_options", options);
    const object = b.addObject(.{ .name = "elf_route", .root_module = root });
    object.bundle_compiler_rt = false;
    const install = b.addInstallFileWithDir(object.getEmittedBin(), .prefix, "elf_route.o");
    b.getInstallStep().dependOn(&install.step);
}
