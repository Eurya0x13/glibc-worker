# HotSpot native library loading

[English](../en/SYSTEM_LOAD.md) | [简体中文](../zh/SYSTEM_LOAD.md)

## BambooJDK startup

Use the ARM64 [borrowed runtime](../../../android-jni/docs/en/RUNTIME.md#borrowed-carriers-in-an-existing-art-process).
Set the native search path when launching HotSpot. Call `BambooJDK_StartGuestV1`
before the first Guest load. HotSpot owns library loading, symbol lookup and
unloading. The [private adapter](ADAPTER.md) remains a Linux test fixture.

## Route and close a library

- `System.load` passes a filesystem path. `System.loadLibrary` resolves a
  name through Java before passing the path to HotSpot. Paths cross the
  native boundary as bytes in the Host's filesystem encoding.
- [ELF classification and dependency routing](../../../bionic-dlopen/docs/en/LOADER.md)
  select the GNU loader for a Guest image and preserve the JVM's ordinary
  bionic path for a Host library.
- Guest images publish their JNI exports after successful initialization.
  A rejected `JNI_OnLoad` rolls back the load. A missing export becomes
  `UnsatisfiedLinkError`. The JVM's loader keeps its ownership of the
  library and drives automatic close when the owning ClassLoader is collected.
- Quiesce Guest callers and callbacks before calling `BambooJDK_StopGuestV1`.
  For an embedded JRE, the launcher also owns VM lifetime and startup order.
  See the [runtime lifecycle contract](../../../android-jni/docs/en/LIFECYCLE.md).

## Linux control

Use `--linux --system-load` with the reviewed `--jvm-family` on ARM64 Linux.
The native runner checks ClassLoader cycles, rollback, non-ASCII paths and
same-SONAME dependency conflicts. It does not exercise Android deployment.

## Validate coexistence with ART

Build the [borrowed-carrier SDK](../../../android-jni/docs/en/RUNTIME.md#borrowed-carriers-in-an-existing-art-process)
and run the [installed SDK test](../../tests/borrowed/README.md) on arm64-v8a.
Its APK uses the SDK for automatic load, JNI dispatch, unload and
carrier retirement. It starts BambooJDK HotSpot inside the ART application
and exercises both JVM load methods, `JNI_OnLoad`, `RegisterNatives`, native
exports, Java callbacks and ClassLoader-driven unload and reload.

Use the [embedded Snappy fixture](../../../core/tests/embedded-jni/README.md)
to start a pinned BambooJDK 17 inside a running ART application and load
the original Snappy JAR. The bundled case verifies the ARM64 resource,
the Java load stack and the extracted file's identity. It exercises
address-based decode, callbacks and automatic unload.

The [borrowed JNI SDK test](../../tests/borrowed/README.md) exercises Snappy
arrays and direct buffers and the Zstd address overloads on the calling VM
thread. On ARM64 the signal gateway preserves the Host x18. The
[fixed-offset TLS test](../../../core/tests/native-catalog/README.md) exercises
initial-exec and local-exec TLS on the GNU owner. The
[carrier contract](../../../core/docs/en/BORROWED_CARRIER.md) describes the
tested game deployment and module admission boundary.
