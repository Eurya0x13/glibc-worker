# Android 借用载体

[English](../en/BORROWED_CARRIER.md) | [简体中文](../zh/BORROWED_CARRIER.md)

## 进程与线程所有权

在 Android 上，将游戏 JVM 启动在运行 `GameActivity` 的 `:game` 进程内。
启动器 UI 可以留在主进程，通过 Android Activity 机制启动游戏和接收结果。
ART、HotSpot、GNU loader 和 Guest JNI 共用游戏 PID。

借用载体保留 bionic 的硬件 TP，并拥有逻辑 GNU 线程描述符和 TLS。
AArch64 保留 `TPIDR_EL0`，x86_64 保留 `%fs` 基址。
借用前先准备 Guest 模组，在所属线程存活时回收载体。调用、回调和信号投递
全部静止后才可释放可执行映像。保留原生 GNU owner 线程执行装载，以及
依赖 GNU 固定偏移 TLS 或写入 x18 的已审阅代码。JNI 句柄遵循桥的所有权契约。

## 接入已启动的 ART

启动器负责 HotSpot 启动、JRE 布局和适配 profile。首次装载 Guest 原生库前，
用 HotSpot 自己的 `JNIEnv` 安装 JVM adapter。受控 Guest 故障使用
[ART 启动后的同步故障接口](SIGNAL_BOOTSTRAP.md#art-启动后的-guest-同步故障)，
等待恢复遵循 [Host 等待契约](SIGNAL_WAITING.md)。GNU 代码仍须经过 ABI 准入。

用对应架构的 domain runtime，通过 [build-borrowed-runtime.py](../../scripts/build-borrowed-runtime.py)
加 `--carrier-compat` 构建 GNU provider。脚本从 [core 的运行时源码](../../src/runtime/borrowed/)读取对应架构的 TLS 和生命周期片段。
使用同一次构建的 GNU loader 和 libc。

GNU owner 负责[载体的准入和回收](../../src/domain/borrowed-carrier-owner.h)。
[信号 broker](../../src/domain/borrowed-signal-broker.h)绑定逻辑掩码并在载体上投递信号。
[原生恢复](../../src/domain/borrowed-recovery.h)跟踪保存的目标，JNI 层负责清理[托管边界的资源](../../../android-jni/src/host/recovery-resources.h)。
调用方持有 Guest 映像，并在这些引用存活期间保持映像固定。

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

[内嵌 JNI 套件](../../tests/embedded-jni/README.md)在 ARM64 上以 BambooJDK 17、21 和 25
运行原版 Snappy。用例覆盖三种装载入口、general-dynamic TLS、两种 TLSDESC 路径，
以及借用载体上的私有等待、信号和托管恢复。同一套件可通过固定的 Pojav 17 制品复现
早期的 x86_64 验证。

[原生库清单](../../tests/native-catalog/README.md)在两种 ABI 的原生 Host 进程中测试
LZ4、Snappy、Zstd、SQLite 和 RocksDB。该测试使用真实 GNU owner，在 C 边界运行原版 ELF。
内嵌套件使用实际 JVM 提供的 `JNIEnv`。

ARM64 验证包运行了 Minecraft 1.20.1 Fabric、JRE 17 和原版 Snappy 1.1.10.12 DSO。
覆盖自动 `System.load`、渲染线程借用载体上的原生地址 JNI、保存、正常退出，
以及在新游戏 PID 中重开同一存档。Snappy 数组传输经 GNU owner 执行。
借用载体装载后端目前作为测试夹具构建。

[BambooLauncher 游戏夹具](../../../jvm-jni/tests/bamboo-game/README.md)在启动阶段和进入世界后检查渲染线程上的信号投递。
Guest 在处理器内部调用 `siglongjmp` 和 `setcontext` 后能在原 Guest 栈继续执行。GNU libc 的掩码函数按逻辑 GNU TLS 基址查找状态。
夹具检查普通进程信号的合并、实时信号携带的数据和顺序，以及 Host 对同号外部信号的处理。
世界内的探针在 Guest 处理器执行期间释放 Snappy 类加载器。HotSpot 发起卸载后，处理器返回，
原载体回收信号路由、解绑已完成析构的 GNU TLS，装载器便可在渲染线程继续运行时回收模块句柄。

载体、ART 事件、JNI、信号与回收测试见 [ARM64 夹具索引](../../tests/arm64-carrier/README.md)。
[JVM 装载指南](../../../jvm-jni/docs/zh/SYSTEM_LOAD.md)说明装载分流和独立的应用 UID 原生对照。
