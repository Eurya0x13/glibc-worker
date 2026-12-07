# Android 借用载体

[English](../en/BORROWED_CARRIER.md) | [简体中文](../zh/BORROWED_CARRIER.md)

## 进程与线程所有权

在 Android 上，将游戏 JVM 启动在运行 `GameActivity` 的 `:game` 进程内。
启动器 UI 可以留在主进程，通过 Android Activity 机制启动游戏和接收结果。
ART、HotSpot、GNU loader 和 Guest JNI 共用游戏 PID。

借用载体保留 bionic 的硬件 TP，并拥有逻辑 GNU 线程描述符和 TLS。
AArch64 保留 `TPIDR_EL0`，x86_64 保留 `%fs` 基址。
x86_64 切换时通过 `ARCH_GET_FS` 读取当前基址，目标基址不同时通过
`ARCH_SET_FS` 更新。
借用前先准备 Guest 模组，在所属线程存活时回收载体。调用、回调和信号投递
全部静止后才可释放可执行映像。保留原生 GNU owner 线程执行装载，以及
依赖 GNU 固定偏移 TLS 或写入 x18 的已审阅代码。JNI 句柄遵循桥的所有权契约。

## 接入已启动的 ART

启动器负责 HotSpot 启动、JRE 布局和适配 profile。首次装载 Guest 原生库前，
用 HotSpot 自己的 `JNIEnv` 安装 JVM adapter。自动装载原生库使用
[借用载体 JNI SDK](../../../android-jni/docs/zh/RUNTIME.md#在已有-art-的进程中借用载体)。
受控 Guest 故障使用
[ART 启动后的同步故障接口](SIGNAL_BOOTSTRAP.md#art-启动后的-guest-同步故障)，
等待恢复遵循 [Host 等待契约](SIGNAL_WAITING.md)。GNU 代码仍须经过 ABI 准入。

用对应架构的 domain runtime，通过 [build-borrowed-runtime.py](../../scripts/build-borrowed-runtime.py)
加 `--carrier-compat` 构建 GNU provider。脚本从 [core 的运行时源码](../../src/runtime/borrowed/)读取对应架构的 TLS 和生命周期片段。
使用同一次构建的 GNU loader 和 libc。

## SDK 生命周期

Host 引入 [borrowed_carrier.h](../../include/borrowed_carrier.h) 并链接
`glibc_worker::core`。用 GNU 编译器和 `-ldl` 将 GNU owner 程序与
配套 Core SDK 的 `lib/libglibc_worker_borrowed_owner_gnu.a` 链接。
该归档包含 GNU owner 实现，并使用配套的 GNU libc。

1. 把配套的 loader、库搜索路径和 GNU owner 程序传给
   `gw_borrowed_owner_start`。返回值表示线程是否创建成功。发送工作前先等待应用层的
   owner 就绪确认。部署前验证 GNU 程序及其完整依赖。线程创建后，GNU 启动失败可能结束
   整个进程。创建后，owner、loader 和启动栈在进程内常驻。
2. 在 GNU owner 内用 `dlopen` 装载通过 ABI 准入的映像，用
   `dlinfo(RTLD_DI_TLS_MODID)` 收集非零 TLS 模组 ID。传入载体的硬件 TP 和 Linux TID，调用
   `gw_borrowed_carrier_admit`，成功后再向载体发布租约。在 JNI 调用、注册回调和待完成的
   信号投递期间保持映像引用。载体每次进入和离开 Guest 都要配对调用 `enter` 和 `leave`。
3. 停止接收新调用，撤销已注册的回调并等待信号投递结束。在载体调用
   `gw_borrowed_carrier_retire`，运行 Guest 析构函数并解绑逻辑 TP。仍有调用进行时返回
   `EBUSY`。收到退出确认后，在 GNU owner 调用 `gw_borrowed_carrier_release`。最后一个
   租约及其他映像引用都释放后才可关闭映像。随后可为仍存活的同一个 Host 线程重新准入并分配
   新票据。若回收返回 `EOWNERDEAD`，保留相关资源，由宿主销毁进程。

应用负责同步、映像准入规则和 JNI 注册。
[信号 broker](../../src/domain/borrowed-signal-broker.h)绑定逻辑掩码并在载体上投递信号。
[原生恢复](../../src/domain/borrowed-recovery.h)跟踪保存的目标，JNI 层负责清理[托管边界的资源](../../../android-jni/src/host/recovery-resources.h)。

## 借用载体的信号等待

接入时，broker 将 GNU 的逻辑掩码绑定到接收信号的载体。Guest 在自身的信号状态上注册处理器和修改掩码。
内部通知保留被打断的 Host 的原生掩码。作业控制沿用共享的内核处置。
六种同步故障信号走受控的故障路由接口，VM 保留自己的原生处理器。

broker 与启动期 runtime 复用相同的消费和描述符钩子。
`sigpending`、`sigwait`、`sigwaitinfo`、`sigtimedwait` 和 `sigsuspend` 使用 Guest 队列与掩码。
Guest 的 `signalfd` 根据调用者的线程和进程队列报告就绪，覆盖描述符别名，以及 GNU 的
`poll`、`select` 和 `epoll` 入口。其他信号触发处理器时，阻塞的信号描述符读取根据投递时选中的
`SA_RESTART` 标志决定是否重试。信号消费等待及描述符多路复用按调用语义返回 `EINTR`。
普通内核系统调用遵循内部通知的内核重启策略。

运行 [内嵌 Snappy 测试](../../tests/embedded-jni/README.md) 的
`--carrier-compat`，验证各 API 的返回值、阻塞期间的投递，以及 Host 掩码保持原值。
[内核的信号重启与投递](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/kernel/signal.c) · [内核 signalfd 实现](https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c)

## Host 等待与故障恢复

在已验证的 Android JRE 17 制品上，Guest 信号打断 `Thread.sleep`、`Object.wait`、
`CountDownLatch.await` 和带超时的回环 socket 读取后，原截止时间保持有效。
用例在发送信号前确认载体已进入内核等待，再检查 Guest 处理器和后续 JNI 调用。

设置 `SO_RCVTIMEO` 的原生 `recv` 仍可能返回 `EINTR`。由 Host 管理的带截止时间接收路径，
可先用 `gw_host_poll` 等待就绪，再执行非阻塞接收。等待超时不会修改 socket 的共享配置。
[Host 等待契约](SIGNAL_WAITING.md)

ART 启动后的故障用例验证 Guest 与 Host 分别按各自的故障 PC 恢复，HotSpot 仍可处理
文件截断后的映射访问。两个架构均覆盖原生 `SIGSEGV`、`SIGBUS`、`SIGILL`、`SIGTRAP`，
以及内核产生的 `SIGSYS`。x86_64 另验证硬件 `SIGFPE`。

### ARM64 硬件 SIGFPE

硬件 `SIGFPE` 是条件验收项。测试在载体线程上尝试置位 `FPCR.IOE`，再根据读回值判断
设备能否触发浮点陷阱。

- `IOE` 读回为 `1` 时，无效浮点指令必须在故障 PC 触发同步 `SIGFPE`。信号须送达处理器，
  处理后执行须能恢复。通过时报告记录 `fault_source=native-fault` 和
  `kernel_fault_verified=true`。
- `IOE` 读回为 `0` 时，硬件验收对该设备不适用。测试检查 `FPSR.IOC`，并通过向自身排队
  `SIGFPE` 验证软件投递和恢复。通过仅覆盖软件路径，报告记录
  `fault_source=self-queued-control` 和 `kernel_fault_verified=false`。

[Arm 浮点控制寄存器](https://support.arm.com/documentation/ddi0601/2023-12/AArch64-Registers/FPCR--Floating-point-Control-Register)

## 覆盖范围

[内嵌 JNI 套件](../../tests/embedded-jni/README.md)在 ARM64 和 x86_64 上以 BambooJDK
8、17、21、25 运行原版 Snappy。套件检查三条装载路径、GD TLS、
两条 TLSDESC 路径、私有等待、信号和借用载体上的托管恢复。
内嵌套件也测试 LZ4 Java 1.8.0。[借用载体 JNI SDK 回归](../../../jvm-jni/tests/borrowed/README.md)
在 VM 调用线程上覆盖原版 Snappy 和 Zstd 的地址、缓冲区调用，并验证 JAR 自动解包和
两轮 ClassLoader 生命周期。

[原生库清单](../../tests/native-catalog/README.md)在两种 ABI 的原生 Host 进程中测试
LZ4、Snappy、Zstd、SQLite 和 RocksDB。该测试使用真实 GNU owner，在 C 边界运行原版 ELF。
内嵌套件使用实际 JVM 提供的 `JNIEnv`。
清单的 `--carrier-lifecycle` 用例在同一个借用 Host 线程上分四轮调用原版 LZ4 和 Zstd 的
导出函数，验证 GNU 线程键回调、拒绝并发关闭、映像卸载和旧票据失效。

ARM64 验证包运行了 Minecraft 1.20.1 Fabric、JRE 17 和原版 Snappy 1.1.10.12 DSO。
覆盖自动 `System.load`、渲染线程借用载体上的原生地址 JNI、保存、正常退出，
以及在新游戏 PID 中重开同一存档。

[BambooLauncher 游戏夹具](../../../jvm-jni/tests/bamboo-game/README.md)在启动阶段和进入世界后检查渲染线程上的信号投递。
Guest 在处理器内部调用 `siglongjmp` 和 `setcontext` 后能在原 Guest 栈继续执行。GNU libc 的掩码函数按逻辑 GNU TLS 基址查找状态。
夹具检查普通进程信号的合并、实时信号携带的数据和顺序，以及 Host 对同号外部信号的处理。
世界内的探针在 Guest 处理器执行期间释放 Snappy 类加载器。HotSpot 发起卸载后，处理器返回，
原载体回收信号路由、解绑已完成析构的 GNU TLS，装载器便可在渲染线程继续运行时回收模块句柄。

载体、ART 事件、JNI、信号与回收测试见 [ARM64 夹具索引](../../tests/arm64-carrier/README.md)。
[JVM 装载指南](../../../jvm-jni/docs/zh/SYSTEM_LOAD.md)说明装载分流和独立的应用 UID 原生对照。
