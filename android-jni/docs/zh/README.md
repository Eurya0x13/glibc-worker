# glibc-worker android-jni

[English](../en/README.md) | [简体中文](../zh/README.md)

使用公开 JNI API 的通用桥：真实 Host VM 的引用所有权、异常、JNI 代理、线程配对、回调/重入、libffi 跳板，以及 JNI 装载生命周期。JRE 私有钩子不在本项目。

`src/host/`、`src/guest/`、`src/common/` 和 `src/java/` 分别保存 Host、GNU service、共享内部协议与 Java 辅助类；`include/` 保存公开接口。

Host 与 Guest 分别链接 bionic/GNU libc 和各自的 libffi。正式 runtime 接口使用独立栈和 TCB，在发起同步 JNI 调用的载体线程上切换。Guest 自建 pthread 可附着到 VM。BambooJDK 提供真实 `JNIEnv*`，独立的同线程运行时使用 JNI 代理。VM 中立的 Java 辅助类提供桥接类型、映像策略和 glibc 库准备功能。接入、制品握手和信号边界见 [runtime 接口](RUNTIME.md)。

## 独立构建

安装 core 与 bionic-dlopen 后，用安装前缀列表提供依赖：

```sh
./build.sh -DCMAKE_PREFIX_PATH="/path/to/loader/install;/path/to/core/install" \
  -DGW_JNI_INCLUDE_DIR=/path/to/neutral-jni-header \
  -DGW_FFI_INCLUDE_DIR=/path/to/bionic-libffi/include \
  -DGW_FFI_LIBRARY=/path/to/bionic-libffi/lib/libffi.a \
  -DGW_FFI_LICENSE_FILE=/path/to/bionic-libffi/share/licenses/libffi/LICENSE \
  -DCMAKE_INSTALL_PREFIX="$PWD/build/install"
cmake --install build
```

Android 编译还需 NDK toolchain 参数。JDK 只用于生成 Java 8 辅助 JAR。输出 `libgw_android_jni.so/.a`、`android-jni-helpers.jar` 和包 `GlibcWorkerAndroidJni`，目标 `glibc_worker::android_jni`。

GNU 侧由本项目 `build-guest.sh` 单独构建，通过环境变量显式指定 GNU 编译器、GNU libffi、已安装 core/loader 头和 JNI 头。libffi 构建脚本归 core，制品在 `core/build/ffi-{android,linux}/<ABI>/`；本项目通过显式路径消费。工作区组合入口会填入这些参数。

## BambooJDK 的 JNI 路由

ARM64 发布包使用 `borrowed/`。[本地构建](../../../docs/zh/BUILD.md)时设置
`GW_BORROWED_PROVIDER` 并选择 `--module android-jni`。独立的同线程构建有自己的
启动契约，无法接收借用载体调用。

使用同一套桥接库和 GNU 服务调用 `BambooJDK_StartGuestV1`。
将 `gw_host_bridge_config.flags` 设为 `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`，
将 `gw_host_runtime_config.borrowed_options` 设为 `GW_HOST_BORROWED_X18`。
HotSpot 提供 JavaThread 的 `JNIEnv*` 和原生句柄。SDK 根据 `GetVersion`
确定函数表长度，槽位数包含四个保留槽。

| BambooJDK | JNI | 槽位数 | 最后一个接口 |
| --- | --- | --- | --- |
| 8 | 1.8 | 233 | `GetObjectRefType` |
| 17 | 10 | 234 | `GetModule` |
| 21 | 21 | 235 | `IsVirtualThread` |
| 25 | 24 | 236 | `GetStringUTFLengthAsLong` |

HotSpot 通过一次 `gw_jni_set_carrier_router_v1` 调用注册普通 JNI 槽、数组槽和
GNU 关联线程路由。路由不全或函数表布局未知时启动失败。局部引用受所属线程和
局部帧约束，跨线程使用全局引用。只要生成代码仍可能调用桥接库，就要保留其映像。

嵌套入口返回时，HotSpot 恢复 Guest 栈和域。SDK 检查模块生命周期并转发回调。
独立 GNU 线程通过 JavaVM 接口附着。辅助线程注册关联线程的栈和线程指针，
并在分离前清除路由。详见[数组副本所有权](ARRAY_COPY_CACHE.md)和[运行时配置](RUNTIME.md)。

## 测试与验证边界

`tests/native/`、`tests/java/` 保存本项目的 JNI 功能矩阵、引用/异常/线程/重入、SQLite 和数组夹具；由真实 VM 集成宿主组合运行，不复制进 jvm-jni。`tests/check-boundary.py` 可检查已构建 DSO/JAR 没有混入 JRE 私有实现。

已有真实覆盖使用 Android HotSpot；ART 完整 JNI 桥尚未验证，不能把“使用公开 JNI”当作 ART 兼容证明。设计与使用约束见 [装载接口](LOADER_BACKEND.md)，数组副本缓存见 [ARRAY_COPY_CACHE](ARRAY_COPY_CACHE.md)。

Host binding、引用/ID 和注册类记录使用 [Zig 存储](ZIG_BINDINGS.md)，构建需要 Zig 0.16.0。初始容量分别为 512、16,384、256，按 64 槽稳定分块扩容；旧 C 定容后端已移除。模块固定上限为 64。公共 ABI 和 libffi/JNI 执行由 C 薄层维护，Host/Guest 必须成套部署。

线程绑定、动态上下文/重入帧、类注册交接及依赖函数归属见 [JNI 交互契约](CONTEXTS_AND_OWNERSHIP.md)。

每进程一套 Runtime 绑定一个目标 VM；关闭与隔离后均不可重建。所有者线程、正常关闭顺序、超时不能提前释放在途资源，以及宿主监督责任见 [生命周期与进程处置](LIFECYCLE.md)。
