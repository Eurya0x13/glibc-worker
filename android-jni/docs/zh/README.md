# glibc-worker android-jni

[English](../en/README.md) | [简体中文](../zh/README.md)

使用公开 JNI API 的通用桥：真实 Host VM 的引用所有权、异常、JNI 代理、线程配对、回调/重入、libffi 跳板，以及 JNI 装载生命周期。JRE 私有钩子不在本项目。

`src/host/`、`src/guest/`、`src/common/` 和 `src/java/` 分别保存 Host、GNU service、共享内部协议与 Java 辅助类；`include/` 保存公开接口。

Host 与 Guest 分别链接 bionic/GNU libc 和各自的 libffi。正式 runtime 接口使用独立栈和 TCB，在发起同步 JNI 调用的载体线程上切换。Guest 自建 pthread 可附着到 VM。Guest 的 JavaVM/JNIEnv 是桥接接口。VM 中立的 Java 辅助类提供桥接类型、映像策略和 glibc 库准备功能。接入、制品握手和信号边界见 [runtime 接口](RUNTIME.md)。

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

## 可选 VM 适配

`include/jni_vm_adapter.h` 定义安装/恢复钩子表，必须在 bridge 初始化前注册。未请求 `GW_HOST_VM_ADAPTER` 时不调用它；没有注册却请求该 flag 会失败。只使用 `GW_HOST_VM_ADAPTER`，已删除 JRE17 旧名称别名。私有实现与固定 profile 属于 jvm-jni。

使用 `GW_HOST_BRIDGE_CONFIG_V2` 时，桥接库仅将 `jre_library_path` 传给可选适配层，不据此推断 JRE 私有布局。

ARM64 虚拟机按下表的顺序查询 `include/jni_vm_adapter.h` 中的可选桩表。

| 导出函数 | 载体状态 |
| --- | --- |
| `gw_jni_get_guest_stubs_v5` | HotSpot 发布和恢复 Guest 栈与域。 |
| `gw_jni_get_guest_stubs_v3` | SDK 发布和恢复 Guest 栈与域。 |
| `gw_jni_get_guest_stubs_v2` | 虚拟机在载体上缓存原生 TLS 地址。 |
| `gw_jni_get_guest_stubs_v1` | 包装器调用 SDK，不使用 TLS 缓存。 |

只有缺少导出符号时才尝试下一项。若查询函数返回空指针，则使用普通 JNI 包装器。
只要生成的代码还可能调用桥接库，就需要保留映射。虚拟机管理本地引用帧，
桥接库检查模块生命周期并处理回调。默认使用独立的 Guest 环境和引用令牌。

### BambooJDK 的可选 JNI 路由

在 ARM64 上，SDK 根据 HotSpot 的 `GetVersion` 选择函数表长度。四个 BambooJDK 构建提供的 JNI 版本如下，槽位数包含四个保留槽。

| BambooJDK | JNI | 槽位数 | 最后一个接口 |
| --- | --- | --- | --- |
| 8 | 1.8 | 233 | `GetObjectRefType` |
| 17 | 10 | 234 | `GetModule` |
| 21 | 21 | 235 | `IsVirtualThread` |
| 25 | 24 | 236 | `GetStringUTFLengthAsLong` |

共享环境在启动时拒绝未知的函数表布局。Guest 私有环境仍以 JNI 10 为上限。

在 Android ARM64 上使用配套的 Host 和 Guest 库以及声明 `guest_env_router=1` 的虚拟机。
启动前设置 `gw_host_bridge_config.flags`，同一次运行中所有模块共用一种引用表示。

- **共享环境**。设置 `GW_HOST_VM_ENV`。借用的 JavaThread 向 Guest 暴露本线程的真实 `JNIEnv*`，由 HotSpot 根据当前栈路由调用。保留引用令牌。
- **共享环境和虚拟机句柄**。设置 `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`。直接传递 VM 的 JNI 句柄、方法 ID 和字段 ID。局部引用受原 JNI 线程和帧作用域约束，跨线程保存对象需创建全局引用。过期句柄不能再依赖令牌检查拦截。

使用虚拟机句柄时，虚拟机可以在启动时提供可选的 `gw_jni_set_slot_router_v1` 接口。在借用的 ARM64 线程上，HotSpot 核对环境、线程及栈范围后，直接调用 SDK 为对应签名注册的入口。SDK 读取虚拟机当前的 JNI 函数表，保留局部帧、数组副本和临界区的原有处理。载体在 GNU TLS 析构前清空活动上下文。未注册的槽、旧虚拟机和记录 JNI 命中次数的构建仍走原有路径。

虚拟机句柄模式还支持可选的 `gw_jni_set_array_router_v1`。当虚拟机提供副本缓存时，16 个基本类型数组 Elements 槽都通过当前 JNI 函数表调用原始取出和释放接口。此时 SDK 在整个运行时关闭自己的缓存，包括附加线程的辅助路径。旧虚拟机仍走原有策略。选择条件和诊断见[数组副本缓存](ARRAY_COPY_CACHE.md)。

独立 GNU 线程通过 JavaVM 代理附加。启用路由且 VM 提供 `guest_peer_router=1` 时，辅助线程向 HotSpot 注册 GNU 线程的栈范围和线程指针。GNU 线程拿到辅助线程的真实 `JNIEnv*`，调用仍由辅助线程执行。辅助线程先撤销路由，再释放本地帧并分离。原生句柄模式允许附加时用全局引用指定 Java 线程组。旧版 VM 继续使用私有环境。借用线程保留内部回调状态。单独请求句柄模式或缺少相应 VM 路由时启动失败。

清单中的 `guest_inline_v5=1` 表示 HotSpot 支持在编译和解释执行两条内联路径上发布和恢复 Guest 栈与域。桩表与引用模式独立选择。提供 `guest_process_init=1` 的 VM 在桥接库记录进程信号处理状态前初始化 ProcessImpl。

## 测试与验证边界

`tests/native/`、`tests/java/` 保存本项目的 JNI 功能矩阵、引用/异常/线程/重入、SQLite 和数组夹具；由真实 VM 集成宿主组合运行，不复制进 jvm-jni。`tests/check-boundary.py` 可检查已构建 DSO/JAR 没有混入 JRE 私有实现。

已有真实覆盖使用 Android HotSpot；ART 完整 JNI 桥尚未验证，不能把“使用公开 JNI”当作 ART 兼容证明。设计与使用约束见 [装载接口](LOADER_BACKEND.md)，数组副本缓存见 [ARRAY_COPY_CACHE](ARRAY_COPY_CACHE.md)。

Host binding、引用/ID 和注册类记录使用 [Zig 存储](ZIG_BINDINGS.md)，构建需要 Zig 0.16.0。初始容量分别为 512、16,384、256，按 64 槽稳定分块扩容；旧 C 定容后端已移除。模块固定上限为 64。公共 ABI 和 libffi/JNI 执行由 C 薄层维护，Host/Guest 必须成套部署。

线程绑定、动态上下文/重入帧、类注册交接及依赖函数归属见 [JNI 交互契约](CONTEXTS_AND_OWNERSHIP.md)。

每进程一套 Runtime 绑定一个目标 VM；关闭与隔离后均不可重建。所有者线程、正常关闭顺序、超时不能提前释放在途资源，以及宿主监督责任见 [生命周期与进程处置](LIFECYCLE.md)。
