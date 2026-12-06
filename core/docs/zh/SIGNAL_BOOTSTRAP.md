# Host 启动期信号路由

[English](../en/SIGNAL_BOOTSTRAP.md) | [简体中文](../zh/SIGNAL_BOOTSTRAP.md)

将 `glibc_worker::signal_bootstrap` 链接进原生 Host 可执行程序。它从主程序导出
信号注册入口，在 Host 启动 VM 或执行 Guest 代码前接管继承的信号动作。同一套接口
支持原生 GNU/Linux 和 Android Host，无需提供 ROM 制品散列或导入槽偏移。

此入口适用于可在 VM 启动前完成初始化的原生主程序。
已有 ART 的应用参见 [ARM64 借用载体](BORROWED_CARRIER.md)和
[ART 启动后的同步故障接口](#art-启动后的-guest-同步故障)。

## 链接与启动

使用 HotSpot `System.load` 适配器的启动器，从安装后的 CMake 包将 JNI 层静态链接
进同一个可执行程序。

```cmake
find_package(GlibcWorkerJvmJni CONFIG REQUIRED)
target_link_libraries(native_host PRIVATE
  glibc_worker::signal_bootstrap glibc_worker::jvm_jni_static)
```

静态 JVM target 会引入静态的 android-jni 和 bionic-dlopen。只接入公开 JNI 桥时，
使用 `glibc_worker::android_jni_static`。一个进程使用一套 SDK 组合，让 Guest
准入、信号注册和关闭共用同一个路由器。

1. 在加载 JVM 或创建其他应用线程前，调用 `signal_bootstrap.h` 中的
   `gw_host_signal_bootstrap()`。该入口检查 Host 导出的注册符号是否生效。
   若已按标准库名加载 ART、libsigchain 或 HotSpot，或注册符号无法拦截，返回
   `ENOTSUP`。
2. 通过 [`signal_channel.h`](SIGNAL_WAITING.md) 配置所需的可选 Host 通知通道，
   然后启动启动器选定的 JVM。
3. 配好通道后调用 `gw_host_signal_contract_init(&signals)`。将得到的契约填入
   `gw_host_runtime_config.signals`，用该 JVM 的真实 `JNIEnv` 启动
   [JNI runtime](../../../android-jni/docs/zh/RUNTIME.md)。
4. 等待调用结束，关闭模块并停止 JNI runtime。销毁 JVM，确保信号接收线程静止后，
   在启动线程调用 `gw_host_signal_restore()`。运行时映射保留到进程退出。

启动和关闭接口返回零或 errno 值。`EALREADY` 表示路由器已启动。`EIO` 需要由
接入方结束该进程。关闭时遇到 `EBUSY`，可待尚在使用的资源静止后重试。Host
须通过主程序导出的入口注册受管信号。裸系统调用和从 libc 句柄直接取得的函数
指针会绕过该路由。

在 ARM64 上，路由器在进入 Host 处理代码前恢复平台寄存器 `x18`。信号打断 Host
时使用当时的寄存器值，打断 Guest 时使用域切换保存的活动 Host 上下文。嵌套的
Guest 信号执行会选择自己的 Host 上下文，包括影子调用栈的位置。内核信号帧
保留被打断的寄存器值，供返回 Guest 时恢复。`arm64_platform_signal` CTest
运行正式路由器，覆盖 Host 处理器重入 Guest 后再次收到 Host 信号的情况。

## ART 启动后的 Guest 同步故障

Android 应用在 ART 启动后可链接 `glibc_worker::core`，通过
`host_fault_chain.h` 接入 Guest 同步故障。该接口保留 ART 的外层处置，
允许 HotSpot 在启动时记录后备入口，无需 ROM profile 或 ART 私有偏移。

1. 在启动 HotSpot 前，对每个受管故障信号调用一次
   `gw_host_fault_chain_install(number)`。这会修改进程级处置，须与其他
   原生处置更新串行执行。一次性后备处理器或无法核实的入口返回
   `ENOTSUP`。回滚失败返回 `EIO`，处理器映射须继续驻留。
2. 在当前 Host 载体上持有 Guest 模块引用，传入可执行地址范围和回调，
   调用 `gw_host_fault_chain_publish()`。每条载体对同一信号可登记一条路由。
   入口核对载体的内核 TID、原生线程指针、正值 `si_code` 和故障 PC。
   调用方负责准备 Guest TLS，回调收到原始原生信号帧并正常返回。
3. 释放模块、回调状态或载体前调用 `gw_host_fault_chain_retire()`。
   `EBUSY` 表示已撤销新投递，等正在选择路由或正在执行的回调结束后重试。
   `ENOMEM` 表示路由仍有效。回收成功后句柄失效。
4. Guest 会话之间保留进程信号链。最终关闭时，待所有路由回收后调用
   `gw_host_fault_chain_close()`。HotSpot 可能保留入口地址，入口及前序
   Host 处理器的映射须保留到进程退出。

该接口覆盖指定作用域的同步故障和正常回调返回。Guest 异步投递、等待重启
和跨域上下文切换使用各自的路径。

### 使用 x18 的 ARM64 借用载体

ART 已启动时，JNI SDK 的 `GW_HOST_BORROWED_X18` 选项会在当前 ART 和 Host
处理器前安装 ARM64 内核信号入口。前序入口来自进程的实际内核处置。汇编在进入
前序处理器之前恢复挂起时保存的 Host `x18`，并把原始 `ucontext_t` 留给内核返回。
入口选择 Host 上下文时屏蔽投递，随后应用前序处理器的掩码和 `SA_NODEFER` 规则。
Host 处理器发生嵌套投递时使用当时的 Host 寄存器值。

借用载体根据被打断的栈和切换指令区间判定同步故障归属。Guest 故障可按原始 PC
交给已登记的范围处理器。未接管的 Guest 故障和切换中的故障按原信号编号终止。
Host 故障和异步信号仍交给前序 Host 处置。收养 TLS 的服务通过被打断的线程
指针判定相同六种故障的归属。

启动器须在 ART 和 HotSpot 完成内核处置注册后启动该模式，并保持处置稳定到
SDK 关闭。ART 外层入口保持不变时，仍可通过 ART 注册其内部用户处理器。直接更新
内核处置，或调用 `EnsureFrontOfChain` 让 ART 重新认领内核入口，须等 SDK 关闭后再做。
Linux 每个信号只有一份进程级处置。SDK 在启动、载体准入和关闭时核对其已安装的入口。
核对失败后，即使恢复旧处置，该运行时也停止接纳后续调用。
参见 [JNI SDK 接入契约](../../../android-jni/docs/zh/RUNTIME.md#arm64-guest-使用-x18)。

## JVM 接入由启动器维护

**启动器自行维护 JVM 侧接入。** 启动器负责选定 Android JRE 制品、按制品要求
布置目录、传入正确参数创建 JVM，并维护对应制品的原生库装载路径。使用 jvm-jni
代理 `System.load` 时，启动器提供已审阅的 load/find/unload 接口族和确切的
libjava/libjvm 制品身份。这些信息对应所选 JRE 的私有装载接口。
参见 [JVM 适配契约](../../../jvm-jni/docs/zh/ADAPTER.md)。

[`System.load` 夹具](../../../jvm-jni/docs/zh/SYSTEM_LOAD.md)覆盖 Android 应用
UID 下的启动、bionic 私有信号注册和同线程 JNI。core 的
`signal_bootstrap` CTest 覆盖继承动作、已加载的外部信号链及动作恢复。
