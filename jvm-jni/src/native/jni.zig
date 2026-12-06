//! Opaque JVM handles and calls through the installed JNI table.
pub const Env = opaque {};
pub const Object = opaque {};
pub const Reference = ?*Object;
pub const Field = opaque {};
pub const Method = opaque {};
pub const Path = [*:0]const u8;
pub const Value = extern union { reference: Reference, long: i64 };

pub extern fn gw_jvm_capture_exception(*Env) Reference;
pub extern fn gw_jvm_has_exception(*Env) c_int;
pub extern fn gw_jvm_clear_exception(*Env) void;
pub extern fn gw_jvm_rethrow(*Env, *Object) void;
pub extern fn gw_jvm_drop_local(*Env, *Object) void;
pub extern fn gw_jvm_static_object(*Env, *Object, *Method, [*]const Value) Reference;
pub extern fn gw_jvm_static_void(*Env, *Object, *Method, [*]const Value) void;
pub extern fn gw_jvm_object_field(*Env, Reference, *Field) Reference;
pub extern fn gw_jvm_long_field(*Env, Reference, *Field) i64;
pub extern fn gw_jvm_store_library(*Env, Reference, *Field, *Field, ?*Field, i64, c_int) void;
pub extern fn gw_jvm_new_bytes(*Env, Path) Reference;
pub extern fn gw_jvm_read_path(*Env, *Object, [*]u8, usize) c_int;
pub extern fn gw_jvm_utf_chars(*Env, Reference) ?Path;
pub extern fn gw_jvm_release_utf(*Env, Reference, Path) void;

pub fn hasException(env: *Env) bool {
    return gw_jvm_has_exception(env) != 0;
}

pub fn clearException(env: *Env) void {
    if (hasException(env)) gw_jvm_clear_exception(env);
}

pub fn restoreException(env: *Env, cause: Reference) void {
    if (cause) |exception| {
        clearException(env);
        gw_jvm_rethrow(env, exception);
    }
}
