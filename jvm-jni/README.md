# glibc-worker jvm-jni

[English](docs/en/README.md) | [简体中文](docs/zh/README.md)

The Android ARM64 integration fixture exercises BambooJDK's built-in loader
and JNI lifecycle. Build [android-jni](../docs/en/BUILD.md) and follow
the [borrowed-carrier test](tests/borrowed/README.md). The release
contains three installed SDK packages and the `borrowed/` runtime.

## Linux adapter tests

The desktop adapter code under `src/` supports host tests of the older
loading contract. See [adapter internals](docs/en/ADAPTER.md). The host build
requires Zig 0.16.0 and the installed dependencies.

```sh
./build.sh -DCMAKE_PREFIX_PATH="/path/to/android-jni/install;/path/to/loader/install;/path/to/core/install" \
  -DGW_JNI_INCLUDE_DIR=/path/to/neutral-jni-header \
  -DGW_JRE_ADAPTER_HEADER=/path/to/reviewed-jre-profile.h \
  -DCMAKE_INSTALL_PREFIX="$PWD/build/install"
cmake --install build
```

`tests/scripts/test-adapters.py` runs ClassLoader lifecycle and rollback
tests with desktop HotSpot. The [JRE compatibility report](docs/en/JRE_COMPATIBILITY.md)
records the earlier desktop and pinned Android JRE results, including
JRE 8's CheckJNI array commit failure. Those results refer to the old adapter
and cannot establish BambooJDK carrier behavior or latency.

## Same-thread signal integration

Launchers maintain their JVM artifact, invocation settings and native loading profile. Prepare the executable's [Host signal bootstrap](../core/docs/en/SIGNAL_BOOTSTRAP.md) before loading the JVM.
