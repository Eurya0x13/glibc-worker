//! Reviewed JVM method recipes. The JNI calls themselves use their exact
//! foreign prototypes in proxies.c.
const std = @import("std");

const JniPointer = ?*anyopaque;
const JBoolean = u8;
const JLong = i64;

extern fn gw_jvm_proxy_load8(JniPointer, JniPointer, JniPointer, JBoolean) void;
extern fn gw_jvm_proxy_load10(JniPointer, JniPointer, JniPointer, JBoolean) JBoolean;
extern fn gw_jvm_proxy_load10_throw(JniPointer, JniPointer, JniPointer, JBoolean, JBoolean) JBoolean;
extern fn gw_jvm_proxy_load15(JniPointer, JniPointer, JniPointer, JniPointer, JBoolean, JBoolean) JBoolean;
extern fn gw_jvm_proxy_load18(JniPointer, JniPointer, JniPointer, JniPointer, JBoolean, JBoolean, JBoolean) JBoolean;
extern fn gw_jvm_proxy_load19(JniPointer, JniPointer, JniPointer, JniPointer, JBoolean, JBoolean) JBoolean;
extern fn gw_jvm_proxy_unload8(JniPointer, JniPointer, JniPointer, JBoolean) void;
extern fn gw_jvm_proxy_unload10(JniPointer, JniPointer, JniPointer, JBoolean, JLong) void;
extern fn gw_jvm_proxy_unload15(JniPointer, JniPointer, JniPointer, JBoolean, JBoolean, JLong) void;
extern fn gw_jvm_proxy_find8(JniPointer, JniPointer, JniPointer) JLong;
extern fn gw_jvm_proxy_find15(JniPointer, JniPointer, JniPointer, JniPointer) JLong;
extern fn gw_jvm_proxy_find19(JniPointer, JniPointer, JLong, JniPointer) JLong;

const Name = [:0]const u8;
const Receiver = enum(c_int) { instance, static };

const Hook = extern struct {
    owner: [*:0]const u8,
    name: [*:0]const u8,
    descriptor: [*:0]const u8,
    symbol: [*:0]const u8,
    receiver: Receiver,
    proxy: *const anyopaque,
};

const Shape = extern struct {
    implementation: [*:0]const u8,
    has_loaded_field: c_int,
    hooks: [3]Hook,
};

const Owner = struct {
    class: Name,
    symbol_prefix: Name,

    fn method(comptime self: Owner, comptime name: Name, comptime descriptor: Name, receiver: Receiver, proxy: anytype) Hook {
        return .{
            .owner = self.class,
            .name = name,
            .descriptor = descriptor,
            .symbol = self.symbol_prefix ++ name,
            .receiver = receiver,
            .proxy = @ptrCast(proxy),
        };
    }
};

const classloader = Owner{
    .class = "java/lang/ClassLoader$NativeLibrary",
    .symbol_prefix = "Java_java_lang_ClassLoader_00024NativeLibrary_",
};
const libraries = Owner{
    .class = "jdk/internal/loader/NativeLibraries",
    .symbol_prefix = "Java_jdk_internal_loader_NativeLibraries_",
};
const library = Owner{
    .class = "jdk/internal/loader/NativeLibrary",
    .symbol_prefix = "Java_jdk_internal_loader_NativeLibrary_",
};
const library_impl = libraries.class ++ "$NativeLibraryImpl";
const library_load = "(L" ++ library_impl ++ ";Ljava/lang/String;";
const static_unload = "(Ljava/lang/String;ZJ)V";
const classloader_unload = classloader.method("unload", static_unload, .static, &gw_jvm_proxy_unload10);
const classloader_find = classloader.method("findEntry", "(Ljava/lang/String;)J", .instance, &gw_jvm_proxy_find8);
const libraries_unload = libraries.method("unload", "(Ljava/lang/String;ZZJ)V", .static, &gw_jvm_proxy_unload15);
const libraries_find = libraries.method("findEntry0", library_load ++ ")J", .static, &gw_jvm_proxy_find15);

fn recipe(implementation: Name, has_loaded_field: bool, load: Hook, unload: Hook, find: Hook) Shape {
    return .{
        .implementation = implementation,
        .has_loaded_field = @intFromBool(has_loaded_field),
        .hooks = .{ load, unload, find },
    };
}

pub const Family = enum(u32) {
    classloader_8 = 1,
    classloader_10 = 2,
    classloader_10_throw = 3,
    native_libraries_15 = 4,
    native_libraries_18 = 5,
    native_libraries_19 = 6,

    pub fn fromCode(code: u32) ?Family {
        return std.enums.fromInt(Family, code);
    }

    fn shape(self: Family) *const Shape {
        return switch (self) {
            .classloader_8 => &comptime recipe(
                classloader.class,
                true,
                classloader.method("load", "(Ljava/lang/String;Z)V", .instance, &gw_jvm_proxy_load8),
                classloader.method("unload", "(Ljava/lang/String;Z)V", .instance, &gw_jvm_proxy_unload8),
                classloader.method("find", "(Ljava/lang/String;)J", .instance, &gw_jvm_proxy_find8),
            ),
            .classloader_10 => &comptime recipe(
                classloader.class,
                false,
                classloader.method("load0", "(Ljava/lang/String;Z)Z", .instance, &gw_jvm_proxy_load10),
                classloader_unload,
                classloader_find,
            ),
            .classloader_10_throw => &comptime recipe(
                classloader.class,
                false,
                classloader.method("load0", "(Ljava/lang/String;ZZ)Z", .instance, &gw_jvm_proxy_load10_throw),
                classloader_unload,
                classloader_find,
            ),
            .native_libraries_15 => &comptime recipe(
                library_impl,
                false,
                libraries.method("load", library_load ++ "ZZ)Z", .static, &gw_jvm_proxy_load15),
                libraries_unload,
                libraries_find,
            ),
            .native_libraries_18 => &comptime recipe(
                library_impl,
                false,
                libraries.method("load", library_load ++ "ZZZ)Z", .static, &gw_jvm_proxy_load18),
                libraries_unload,
                libraries_find,
            ),
            .native_libraries_19 => &comptime recipe(
                library_impl,
                false,
                libraries.method("load", library_load ++ "ZZ)Z", .static, &gw_jvm_proxy_load19),
                libraries.method("unload", static_unload, .static, &gw_jvm_proxy_unload10),
                library.method("findEntry0", "(JLjava/lang/String;)J", .static, &gw_jvm_proxy_find19),
            ),
        };
    }
};

pub fn lookup(code: u32) callconv(.c) ?*const Shape {
    return (Family.fromCode(code) orelse return null).shape();
}

comptime {
    if (@sizeOf(Hook) != 48 or @sizeOf(Shape) != 160 or @offsetOf(Shape, "hooks") != 16)
        @compileError("JVM hook recipe C ABI");
}
