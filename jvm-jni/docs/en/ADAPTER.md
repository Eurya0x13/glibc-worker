# HotSpot loading adapter

[English](../en/ADAPTER.md) | [简体中文](../zh/ADAPTER.md)

This optional layer redirects HotSpot's private load/find/unload boundaries to android-jni's versioned API. It is not core or the public JNI bridge.

## Artifacts and build inputs

Both configuration methods require an explicit interface family and reviewed libjava/libjvm SHA256 values:

1. Set GW_JRE_ADAPTER_HEADER to a header defining GW_JVM_PROFILE_NAME, GW_JVM_LIBJAVA_SHA256, GW_JVM_LIBJVM_SHA256 and GW_JVM_PROFILE_FAMILY.
2. Call gw_jvm_jni_set_profile before installation. It copies the v2 structure, retains no caller pointer and returns BUSY while installed.

```c
struct gw_jvm_profile_v2 profile = {
    .abi_version = GW_JVM_PROFILE_ABI_V2,
    .struct_size = sizeof profile,
    .family = GW_JVM_NATIVE_LIBRARIES_19,
    .name = "reviewed-build-name",
    .libjava_sha256 = "<64 lowercase hex digits for reviewed libjava>",
    .libjvm_sha256 = "<64 lowercase hex digits for reviewed libjvm>"};
/* Check GW_OK before starting the public bridge. */
int result = gw_jvm_jni_set_profile(&profile, &error);
```

Hashes above are placeholders, not usable configuration. Products select profiles from their reviewed artifact inventories. The API supplies no extra trust list and never treats a current file's hash as proof of compatibility. Hash matches alone do not identify parameter semantics; select the correct family.

| Enum | Exact boundary |
| --- | --- |
| GW_JVM_CLASSLOADER_8 | 8–9 shape: instance load/find/unload; success sets loaded |
| GW_JVM_CLASSLOADER_10 | 10–14 GA shape: two-argument load0 |
| GW_JVM_CLASSLOADER_10_THROW | 11u backport: load0 adds throwExceptionIfFail |
| GW_JVM_NATIVE_LIBRARIES_15 | 15–17 GA: load includes isJNI |
| GW_JVM_NATIVE_LIBRARIES_18 | 18 GA / 17u backport: load includes isJNI and throwExceptionIfFail |
| GW_JVM_NATIVE_LIBRARIES_19 | 19+ shape: find belongs to NativeLibrary; load omits isJNI |

These name contracts, not automatic major-version dispatch. See [source compatibility](JRE_COMPATIBILITY.md). JDK28 is outside the runtime matrix.

Tests generate defaults with tests/scripts/prepare-jre.py from [pinned Android artifacts](../../tests/config/android-jres.json). ABI/archive/libjvm/libjava must match together. Only GW_JVM_* macros, jvm_adapter.h and JvmAdapter remain; JRE17 C/Java forwarders and GW_HOST_LEGACY_JRE17 were removed without source/binary aliases.

See the [project guide](README.md). Java helpers compile against installed android-jni helpers rather than copying public classes. Profile v1 ABI/size is explicitly rejected, without filling missing hashes; update public structures and both hash inputs. Files must remain immutable during validation/install/use. Hash gating is not protection against file replacement races or malicious native code.

## Lifecycle

The libgw_jvm_jni.so constructor only registers the adapter; gw_jvm_jni_register is also explicit. Register before public bridge initialization. Install occurs only when the embedder requests GW_HOST_VM_ADAPTER; shutdown restores.

The legacy install path resolves helpers, validates libjava, confirms resident image/target VM ownership and its libjvm hash, resolves fields and all three original methods, then registers. Only resident libjava is accepted; do not load another libjava/JVM for probing. Enumeration entrypoint and target JavaVM GetEnv must belong to the same VM image, and the enumerated instance must match current JNIEnv. Original exports must come from the validated libjava, not identically named dependencies. Do not modify VM before all checks finish. Failed RegisterNatives attempts full restoration. If rollback also fails, retain handles/global references, block profile changes and require process disposal. Separate real JRE8/11/17/21/25 processes cover partial registration and failed recovery.

Set-profile/install/restore require no concurrent loading/unloading/calls. The mutex protects configuration transactions, not other VM threads. Close Guest modules and stop calls before restore; release bridge only afterward. Public Host shutdown follows this order.

Zig owns the pinned image and the JNI global references used by the
installed hooks. Legacy restoration attempts every original entry and preserves
the first pending exception. After an incomplete explicit restore, the
adapter retains the image and references so the Host can retry restoration.

The GNU branch delegates JNI_OnLoad/OnUnload completely to the backend. The original VM path must not repeat lifecycle calls or pass logical Guest handles to JVM_UnloadLibrary. Ordinary bionic libraries retain original handling; the VM still owns ClassLoader context/path checks/ownership.

throwExceptionIfFail governs loading-failure policy only; OnLoad rejection, version errors and existing exceptions remain failures. Builtins and legacy non-JNI loads use original functions.

## BambooJDK 21 and method descriptors

After verifying both resident images and the target VM, the adapter looks
for `BambooJDK_ExchangeGuestLoaderV1` in that libjava. The patched family 6
runtime installs one immutable table for load, ownership, lookup and unload.
An occupied slot fails installation. Only its owner can remove it. This
path skips private RegisterNatives hooks and the reflection helper. The
host must still quiesce calls during install and removal.

HotSpot scopes the current Method and the JNI name to each invocation of
ClassLoader.findNative. Nested lookups restore the outer scope. For Guest
handles libjava passes the exact descriptor to the resolver. A missing
lookup context returns no entry. Short JNI symbols shared by overloads
still require a compatible C ABI.

On Android ARM64 the adapter also looks for `JVM_BambooExchangeGuestStubsV1`
in the verified libjvm. With the direct handoff backend, HotSpot recognizes
the register-only stubs while generating JNI wrappers. It passes the slot
address in x17 to the bridge, which loads the current binding and uses the
same integer or floating-point entry as the indexed stub. The interpreter,
platform JNI and other signatures keep their existing call paths.

An occupied wrapper registry rolls back loader installation. Removal
withdraws the stub table before the loader. Already compiled wrappers
still refer to the slot array and dispatch code, so keep the bridge
resident until the VM exits. The VM counter measures wrapper generation,
including regeneration. It does not count calls.

Runtimes without this export retain the legacy adapter. On 19+ it associates
the handle with a weak calling-Class reference and resolves signatures
through the ClassLoader. Unload and rollback remove the association.
Reflection can leave a shared short JNI name ambiguous.

OpenJDK8–25 has multiple interface families and maintenance backports; never apply a pinned old hook to arbitrary JREs. No universal JRE source patch or ART private adapter is claimed.

## Launcher-owned JVM integration

The launcher selects, deploys and starts its JVM. When using the private
`System.load` adapter, the launcher maintains the family mapping and reviewed
libjava/libjvm digests for its supported artifacts. The
[Host signal bootstrap](../../../core/docs/en/SIGNAL_BOOTSTRAP.md) runs in
the native executable before JVM loading. It uses platform symbol interposition
and is shared by JVM and non-JVM hosts.

For ARM64 borrowed carriers using `GW_HOST_BORROWED_X18` after ART startup,
call `JvmAdapter.prepareSignalRegistrations()` inside HotSpot before starting
the SDK. Pass a readable regular file the launcher already has. The helper
initializes networking and performs a `FileChannel` operation without opening
a connection. This lets the SDK capture HotSpot's I/O interrupt action after
OpenJDK's lazy initialization. See [OpenJDK's NativeThread implementation](https://github.com/openjdk/jdk17u/blob/master/src/java.base/unix/native/libnio/ch/NativeThread.c).

## Runtime composition

Use four installed packages modularly or scripts/package-runtime.sh's single libglibc_bridge.so/merged helpers. Choose one per process to avoid duplicate singletons. Compatibility packaging includes public bridge/adapter, not test Activity, JNI fixtures or JRE startup path-cache patches.

Android test hosts select Pojav JLI startup or pinned JRE17 path-cache repair by artifact. Directory deployment, linker64 subprocess probes and pointer-tagging compatibility libraries belong only to the test app, not SDK. Existing JVM embedders attach the adapter without creating a second VM. See the [test manual](../../tests/README.md).
