# 项目待办

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] 在 `experiment/zig-bindings` 评估局部 C 到 Zig 迁移。
  保持公开 C ABI，比较正确性、构建要求和性能。
- [ ] 用已安装的 Android x86_64 APK 验证只依赖 `libdl.so.2` 的 DSO 能在 Guest 冷装载。
  [Runtime 接入](../../android-jni/docs/zh/RUNTIME.md#打包后的-glibc-库名)
- [ ] 提供可复用的 Android 借用载体 SDK 启动和回收接口。
  用更多发行版 DSO 验证准入、回调注册、并发关闭和重启。
- [ ] 有对应制品时，用 x86_64 BambooJDK 运行内嵌套件。增加更多原版库的 JNI 负载。
  [接入与覆盖](../../core/docs/zh/BORROWED_CARRIER.md)
- [ ] 有可置位 `FPCR.IOE` 的 ARM64 设备时，验证硬件 `SIGFPE`。
  [条件验收](../../core/docs/zh/BORROWED_CARRIER.md#arm64-硬件-sigfpe)
