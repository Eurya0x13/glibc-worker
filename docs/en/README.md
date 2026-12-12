# glibc-worker workspace

[English](../en/README.md) | [简体中文](../zh/README.md)

Run an independent GNU libc domain inside an Android bionic process. This workspace contains four independent projects; Java/HotSpot integration is optional.

| Project | Responsibility | Dependencies |
| --- | --- | --- |
| [core](../../core/docs/en/README.md) | Bootstrap a pinned GNU loader, architecture entrypoints, events and RPC diagnostics | Linux/Android interfaces; no JNI/Java |
| [bionic-dlopen](../../bionic-dlopen/docs/en/README.md) | C loading contract, ELF routing, handle ownership and load/unload synchronization | core; no JNI/Java |
| [android-jni](../../android-jni/docs/en/README.md) | Public JNI Host/Guest bridge, references, exceptions, callbacks and GNU service | core, bionic-dlopen, libffi for both domains |
| [jvm-jni](../../jvm-jni/docs/en/README.md) | Optional private HotSpot/JRE loading adapters and real JRE integration tests | android-jni |

Each project keeps implementation in `src/`, public interfaces in `include/`, and tests in `tests/`. Each owns its CMake build, `build.sh`, documentation and `build/` outputs. Dependencies use installed CMake packages and headers. There is no shared build or test directory.

`android-jni/build.zig` compiles the required Zig Host stores. CMake still owns inter-project dependencies, C/JNI compilation and SDK installation; the four builds have not all migrated to Zig.

Root `scripts/` provides workspace composition, toolchain discovery, formatting and export. It invokes project build entrypoints while leaving artifacts with their owners:

```sh
GW_ABI=arm64-v8a scripts/build-runtime.sh --module core
GW_ABI=arm64-v8a scripts/build-runtime.sh --module bionic-dlopen
GW_ABI=arm64-v8a scripts/build-runtime.sh --module android-jni
GW_ABI=arm64-v8a scripts/build-runtime.sh --module jvm-jni
```

Selecting an upper layer builds its dependencies in order. Individual `build.sh` entrypoints are also available; see the project guides and [workspace builds](BUILD.md).

Both JNI compositions provide a single `libglibc_bridge.so` and helper JAR. Select `android-jni` for BambooJDK 21 ARM64 with `guest_runtime=1`. Select `jvm-jni` for the private loading adapter. Load one composition per process to keep a single bridge instance.

Real validation primarily covers Android HotSpot. Separating public JNI from private JRE interfaces does not prove full ART compatibility. Pojav and real-mod integration live in external validation projects; this workspace contains no launcher source.

Downloads, source caches and outputs belong to each project's `vendor/`, `work/` and `build/`. The workspace root keeps none of these caches. See [style](STYLE.md) and [review order](REVIEW_GUIDE.md).

Planned work is tracked in the [project TODO](TODO.md).

## Same-thread domains

For native Host startup, install [signal routing](../../core/docs/en/SIGNAL_BOOTSTRAP.md)
before loading a VM. For a launcher that already runs ART in the game process,
see [ARM64 borrowed carriers](../../core/docs/en/BORROWED_CARRIER.md).

Core owns domain switching, adoption and signal routing. The public JNI
runtime uses the [same-thread startup contract](../../android-jni/docs/en/RUNTIME.md).
Tests live under each project's `tests/`; keep generated results under
ignored project build directories. See the [measurement guide](../../jvm-jni/docs/en/PERFORMANCE.md)
and [array-copy contract](../../android-jni/docs/en/ARRAY_COPY_CACHE.md).
