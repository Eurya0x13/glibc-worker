# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] Evaluate targeted C-to-Zig migrations on `experiment/zig-bindings`.
  Preserve the public C ABI and compare correctness, build requirements and performance.
- [ ] Verify a cold Guest load of a `libdl.so.2`-only dependency in an installed
  Android x86_64 APK. [Runtime integration](../../android-jni/docs/en/RUNTIME.md#packaged-glibc-library-names)
- [ ] Provide reusable SDK bootstrap and retirement for Android borrowed carriers.
  Exercise admission, registered callbacks, concurrent close and restart with more release DSOs.
- [ ] Run the embedded suite with BambooJDK on x86_64 when a matching artifact
  is available. Extend the JNI workload matrix with more release libraries.
  [Integration and coverage](../../core/docs/en/BORROWED_CARRIER.md)
- [ ] Verify hardware `SIGFPE` when an ARM64 device with writable `FPCR.IOE`
  is available.
  [Conditional acceptance](../../core/docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe)
