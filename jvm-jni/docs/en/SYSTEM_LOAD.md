# HotSpot native library loading

[English](../en/SYSTEM_LOAD.md) | [简体中文](../zh/SYSTEM_LOAD.md)

## Install the adapter

The launcher starts HotSpot and maintains a profile for the exact
`libjava.so` and `libjvm.so` it ships. The [adapter contract](ADAPTER.md)
defines the private load, find and unload signatures. Install the adapter
with a `JNIEnv` from that HotSpot before it loads the first Guest DSO. Set
the JVM's native search path at startup for `System.loadLibrary`.

## Route and close a library

- `System.load` passes a filesystem path. `System.loadLibrary` resolves a
  name through Java before passing the path to the adapter. Paths cross the
  native boundary as bytes in the Host's filesystem encoding.
- [ELF classification and dependency routing](../../../bionic-dlopen/docs/en/LOADER.md)
  select the GNU loader for a Guest image and preserve the JVM's ordinary
  bionic path for a Host library.
- Guest images publish their JNI exports after successful initialization.
  A rejected `JNI_OnLoad` rolls back the load. A missing export becomes
  `UnsatisfiedLinkError`. The JVM's loader keeps its ownership of the
  library and drives automatic close when the owning ClassLoader is collected.
- Quiesce Guest callers and callbacks before restoring the adapter.
  For an embedded JRE, the launcher also owns VM lifetime and startup order.
  See the [runtime lifecycle contract](../../../android-jni/docs/en/LIFECYCLE.md).

## Validate the native Host path

Run the [smoke suite](../../tests/README.md) to check three isolated
ClassLoader cycles, both Java load methods, initialization rollback, bionic
passthrough, JNI lookup, concurrent signal delivery and VM shutdown. The
Linux shell runner also checks non-ASCII paths and same-SONAME dependency
collisions. The Android runner uses a debug APK for application UID and
native library deployment. It launches the native fixture directly.

## Validate coexistence with ART

Build the [borrowed-carrier SDK](../../../android-jni/docs/en/RUNTIME.md#borrowed-carriers-in-an-existing-art-process)
and run the [installed SDK test](../../tests/borrowed/README.md) on arm64-v8a
and x86_64. Its APK uses the SDK for automatic load, JNI dispatch, unload and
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
