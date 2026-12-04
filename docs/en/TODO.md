# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] Evaluate targeted C-to-Zig migrations on `experiment/zig-bindings`.
  Preserve the public C ABI and compare correctness, build requirements and performance.
- [ ] Verify hardware `SIGFPE` when an ARM64 device with writable `FPCR.IOE`
  is available.
  [Conditional acceptance](../../core/docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe)
