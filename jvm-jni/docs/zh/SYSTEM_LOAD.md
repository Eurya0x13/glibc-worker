# HotSpot 原生库装载

[English](../en/SYSTEM_LOAD.md) | [简体中文](../zh/SYSTEM_LOAD.md)

## BambooJDK 启动

使用 ARM64 [借用载体运行时](../../../android-jni/docs/zh/RUNTIME.md#在已有-art-的进程中借用载体)。
启动 HotSpot 时配置原生库搜索目录，在首次装载 Guest DSO 前调用 `BambooJDK_StartGuestV1`。
HotSpot 管理装载、符号查询和卸载。[私有适配器](ADAPTER.md)仅用于 Linux 测试。

## 库分流与关闭

- `System.load` 接收文件路径。`System.loadLibrary` 在 Java 侧解析名称，
  再将路径交给 HotSpot。路径按 Host 文件系统编码以字节传入原生层。
- [ELF 分类和依赖分流](../../../bionic-dlopen/docs/zh/LOADER.md)将 Guest 映像交给
  GNU loader，Host 库沿用 JVM 的 bionic 装载路径。
- Guest 映像初始化成功后才公布 JNI 导出。`JNI_OnLoad` 拒绝时回滚装载，
  缺少导出时返回 `UnsatisfiedLinkError`。库的归属由 JVM 的 ClassLoader 维护，
  所属 ClassLoader 被回收时触发自动关闭。
- 调用 `BambooJDK_StopGuestV1` 前，等待 Guest 调用与回调全部结束。内嵌 JRE 的 VM 寿命和启动顺序
  由启动器管理。参见 [runtime 生命周期契约](../../../android-jni/docs/zh/LIFECYCLE.md)。

## Linux 对照

在 ARM64 Linux 上使用 `--linux --system-load` 和经核对的 `--jvm-family`。
原生用例覆盖 ClassLoader 周期、初始化回滚、非 ASCII 路径与同 SONAME 依赖冲突。
此用例不涉及 Android 部署。

## 验证与 ART 共存

构建 [借用载体 SDK](../../../android-jni/docs/zh/RUNTIME.md#在已有-art-的进程中借用载体)，
在 arm64-v8a 上运行 [已安装 SDK 测试](../../tests/borrowed/README.md)。
APK 通过 SDK 执行自动装载、JNI 调用分派、卸载和载体回收。它在 ART 应用中
启动 BambooJDK HotSpot，验证两种 JVM 装载方法、`JNI_OnLoad`、`RegisterNatives`、
原生导出、Java 回调和 ClassLoader 驱动的卸载重载。

使用 [内嵌 Snappy 夹具](../../../core/tests/embedded-jni/README.md)
在已运行 ART 的应用中启动固定的 BambooJDK 17，并装载原版 Snappy JAR。
解包用例验证 ARM64 资源、Java 装载调用栈和解包文件身份，并覆盖原生地址解压、
回调与自动卸载。

[借用载体 JNI SDK 回归](../../tests/borrowed/README.md)在 VM 调用线程上覆盖 Snappy
数组、直接缓冲区与 Zstd 原生地址重载。ARM64 上由信号入口保护 Host x18。
[固定偏移 TLS 回归](../../../core/tests/native-catalog/README.md)在 GNU owner 上验证
initial-exec 和 local-exec。游戏部署与模组准入边界见[载体契约](../../../core/docs/zh/BORROWED_CARRIER.md)。
