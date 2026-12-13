# 工作区组合构建

[English](../en/BUILD.md) | [简体中文](../zh/BUILD.md)

## Android ARM64 上的 BambooJDK

发布归档包含 `borrowed/` 运行时及可迁移的 CMake 包 `prefixes/core`、`prefixes/dlopen`
和 `prefixes/android_jni`。桥接库、服务、GNU 库和辅助 JAR 须使用同一次构建的产物，
桥接库保留至虚拟机退出。自行构建时，请安装 GMP、MPFR 和 MPC 开发包，为 provider
指定一个全新的输出目录，并在仓库根目录执行以下命令。

```sh
export GW_ABI=arm64-v8a
core/scripts/build-glibc.sh
baseline=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
provider="$PWD/core/build/arm64-v8a/borrowed-provider"
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" \
  --carrier-compat --sdk-runtime "$baseline" "$provider"
GW_BORROWED_PROVIDER="$provider" GW_PACKAGE_LIBSTDCXX=1 \
  scripts/build-runtime.sh --module android-jni
```

借用载体运行时默认打包到 `android-jni/build/arm64-v8a/borrowed/`。
通过 `BambooJDK_StartGuestV1` 启动，桥接标志设为 `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`，
借用选项设为 `GW_HOST_BORROWED_X18`。HotSpot 通过 `gw_jni_set_carrier_router_v1`
一次注册普通槽、数组和关联线程路由，管理原生库装载、符号查找及 ClassLoader 卸载。
停止接收 JNI 调用并等待工作完成后，调用 `BambooJDK_StopGuestV1`。遇到 `EBUSY`
时保留映像并在空闲后重试。参见[启动契约](../../android-jni/docs/zh/RUNTIME.md)
和[真机用例](../../jvm-jni/tests/borrowed/README.md)。

## 其他构建目标

单独构建底层模块时，使用 `--module core` 或 `--module bionic-dlopen`。
独立的同线程运行时无需设置 `GW_BORROWED_PROVIDER`，执行
`scripts/build-runtime.sh --module android-jni`，默认输出在
`android-jni/build/arm64-v8a/standalone/`。`GW_RUNTIME_OUT` 只改变打包目录，
各模块的安装目录仍为 `build/arm64-v8a/install/`。

core 的 GNU 运行时在 `core/build/glibc-runtime/<ABI>/`，两侧 libffi 在 `core/build/ffi-{android,linux}/<ABI>/`；android-jni 的 JNI 生成物在 `android-jni/build/`；Android 测试应用、测试 JRE 与集成结果在 `jvm-jni/build/`。根目录不保留 build/work/vendor。格式工具的缓存单独在 `scripts/build/tools/`。

`core`、`bionic-dlopen` 的组合构建只需要 Python、CMake、NDK；不调用 javac，不读取 JNI 头，不构建 libffi/JRE。JNI 以上需要 JDK、匹配的 GNU 工具链、glibc/libffi。NDK 仍由环境变量或工作区 local.properties 中的 sdk.dir 发现，不猜安装路径。

`GW_CONTEXTS` 是初始上下文容量，默认 16（构建范围 2..256，运行时按 16 项动态增长）、`GW_RPC_PROFILE=0`、`GW_RPC_SPIN_NS=20000`、`GW_FUTEX_WAKE_FILTER=0`、`GW_RPC_READY_POLL=0`。每个项目保存自己的 abi-flags，Host/Guest 必须使用同一份布局和配置。

android-jni 的 Host 资源存储固定使用 Zig 0.16.0，构建机器必须提供该版本；安装后的 C/C++ SDK 使用者无需 Zig。`GW_BINDING_BACKEND` 可以省略，显式 `zig` 仍可用，`c` 被明确拒绝；旧 CMake 缓存若保存了 `c`，需要清除缓存或改为 `zig`。初始存储容量为 512 个 binding、16,384 个引用/ID 槽、256 个注册类记录，耗尽后动态增长；模块上限固定 64。配置与释放约定见 [Host 资源管理](../../android-jni/docs/zh/ZIG_BINDINGS.md)。

独立运行时在原生启动期接入时使用已安装的 SDK，将 `glibc_worker::signal_bootstrap` 与所需的 JNI
静态 target 链接到同一个可执行程序。参见 [启动期信号路由](../../core/docs/zh/SIGNAL_BOOTSTRAP.md)。

## GitHub Actions

推送到 `main` 或向 `main` 发起拉取请求时会运行 [CI](../../.github/workflows/ci.yml)，
也可以手动运行。

- Linux x86_64 和 ARM64 运行 core 与 loader 的 CTest 套件，并分别上传 JUnit 报告。
  Linux x86_64 还会检查文档和缓存清理脚本。
- 桌面 HotSpot 回归覆盖 JRE 8、11、17、21、25 的装载适配器、JDK 17 的信号注册回收，
  以及测试报告恢复。
- Linux 在 ASan/UBSan 下运行 JNI 资源与失败处理测试。
- ARM64 Linux 原生运行器使用 Android 构建产出的 GNU 运行时和头文件，
  验证两套 libc 之间的信号、JNI 和 `System.load`。
- 在 ARM64 真机上运行 [BambooJDK 夹具](../../jvm-jni/tests/borrowed/README.md)。
  [内嵌 JNI 套件](../../core/tests/embedded-jni/README.md) 使用 BambooJDK 8、17、21、25
  验证 Snappy、Zstd、LZ4、TLS 和信号处理。

Android 构建任务交叉编译 `arm64-v8a`，并验证 C/C++ 调用方能链接到迁移后的 SDK。
`glibc-worker-android-arm64-v8a` 制品包含已验证的归档、SHA256 校验文件和源码提交记录。
正式版本发布对应提交在 `main` 上通过 CI 的归档。解包前请用 `.sha256` 文件校验归档。
[GitHub Releases](https://github.com/Eurya0x13/glibc-worker/releases)

## 清理生成缓存

先预览过期的 glibc 源码和对象缓存，再按相同策略执行清理：

```sh
python3 scripts/clean-cache.py
python3 scripts/clean-cache.py --apply --json core/build/cleanup-result.json
```

脚本保留各 ABI 当前普通运行时的源码树，以及最近发布的一代同线程运行时源码树。
`--keep-domain-builds 2` 可让每种 ABI 保留两代；
`--keep core/work/<build-directory>` 可指定额外保留的源码树。
只有 `core/work/` 下格式匹配、受 Git 忽略的构建缓存才可删除；包含受版本控制文件、
正在使用的构建树和根目录符号链接都会拒绝。请在没有构建任务时运行；进程检查无法
阻止其他构建在检查之后启动。

已发布的运行时二进制、libffi、JRE、下载依赖和测试结果均保留。旧运行时再次构建时
可能需要重新生成被删除的源码和对象。JSON 报告逐项记录删除结果，中途失败也保留
已完成的进度。不加 `--apply` 时不会删除文件。

## 源码布局与构建迁移

实现目录为 `core/src/bootstrap/`、`bionic-dlopen/src/`、`android-jni/src/{host,guest,common,java}/`、`jvm-jni/src/{native,java}/`。Linux JVM 适配器头文件在 `jvm-jni/include/`；安装后的包含路径不因内部搬迁而变化。生成源码写入各项目 build，不回写 src。

Zig 编译规则由 `android-jni/build.zig` 维护；CMake 直接调用 `zig build host-store`，测试脚本也调用同一构建图。Python 不再维护另一份 Zig 编译参数。后续迁移可按各项目的编译、链接、安装边界推进；依赖获取、JNI 表生成、设备测试和报告处理不因迁移构建图而必须改写为 Zig。
