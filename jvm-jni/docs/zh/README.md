# glibc-worker jvm-jni

[English](../en/README.md) | [简体中文](../zh/README.md)

Android ARM64 集成夹具验证 BambooJDK 内置装载器和 JNI 生命周期。
请先构建 [android-jni](../../../docs/zh/BUILD.md)，然后运行
[借用载体测试](../../tests/borrowed/README.md)。发布归档包含三个安装后的 SDK 包和
`borrowed/` 运行时。

## Linux 适配器测试

`src/` 下的桌面适配器用于在开发机上测试历史装载契约。详见[适配器实现](ADAPTER.md)。
以下构建需要 Zig 0.16.0 及已安装的依赖。

```sh
./build.sh -DCMAKE_PREFIX_PATH="/path/to/android-jni/install;/path/to/loader/install;/path/to/core/install" \
  -DGW_JNI_INCLUDE_DIR=/path/to/neutral-jni-header \
  -DGW_JRE_ADAPTER_HEADER=/path/to/reviewed-jre-profile.h \
  -DCMAKE_INSTALL_PREFIX="$PWD/build/install"
cmake --install build
```

`tests/scripts/test-adapters.py` 使用桌面 HotSpot 检查 ClassLoader 生命周期与回滚。
[JRE 兼容性记录](JRE_COMPATIBILITY.md)保留了旧适配器在桌面和固定 Android 制品上的
历史结果，包括 JRE 8 的 CheckJNI 数组提交失败。这些数据无法证明当前 BambooJDK
借用载体的正确性或延迟。

## 同线程信号接入

启动器自行维护 JVM 制品、启动参数和原生库装载 profile。加载 JVM 前，在主程序中完成[Host 启动期信号路由](../../../core/docs/zh/SIGNAL_BOOTSTRAP.md)。
