# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] Evaluate targeted C-to-Zig migrations on `experiment/zig-bindings`.
  Preserve the public C ABI and compare correctness, build requirements and performance.
- [ ] Verify a cold Guest load of a `libdl.so.2`-only dependency in an installed
  Android x86_64 APK. [Runtime integration](../../android-jni/docs/en/RUNTIME.md#packaged-glibc-library-names)
- [ ] Provide reusable SDK bootstrap and retirement for the ARM64 borrowed carrier.
  Exercise admission, registered callbacks, concurrent close and restart with more release DSOs.
- [ ] Expand the borrowed-carrier JRE and mod matrix. Verify a native ARM64
  `SIGFPE` on a target that implements `FPCR.IOE`.
  [ARM64 integration and coverage](../../core/docs/en/BORROWED_CARRIER.md)
