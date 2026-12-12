# Runtime 启动接口

[English](../en/RUNTIME.md) | [简体中文](../zh/RUNTIME.md)

安装的 `runtime_bridge.h` 提供 `gw_host_runtime_start` 与 `gw_host_runtime_shutdown`，使用已安装的 core 域目标和正常 JNI 桥，不依赖实验头文件或测试可执行程序。

启动配置带版本并要求显式输入：

- backend：在 VM 启动前使用 `GW_EXECUTION_SAME_THREAD`（零），在已有 ART 的进程中
  使用 `GW_EXECUTION_BORROWED_CARRIER`。
- loader_path、library_path、service_path：由宿主部署的匹配 GNU runtime 和服务。
- bridge：已有映像策略、JNI flags 和可选已注册 VM adapter。
- signals：与已准备 Host 信号路由器匹配的不可变所有权契约。

Host/Guest 私有传输协议版本为 29。部署时须一并替换 Host 和 Guest 服务。普通同线程
调用直接将帧交给另一侧栈，接收方先取走帧再派发，让重入回调可以使用独立帧。
普通反向 JNI 由 Zig 使用当前载体的帧执行，并恢复上层回调状态，VM 调用仍经真实
JNI 表。跨线程、应急、性能测量及原生恢复路径使用带序号的交接。
Android x86_64 的普通信号路径使用
Linux 信号帧的公共字段。原生展开需要完整布局相同，遇到 bionic 与 glibc 的上下文
布局差异时返回 `EPROTO`。

Host 在建立绑定时验证完整的原生方法描述符，为常见整数和引用签名选择 Guest 类型化
调用。命令只填充接收者和声明的参数。其余签名及原生展开构建继续使用 Guest libffi
调用计划。两条路径共用 Host 闭包。Zig 管理普通正向入口，计入在执行的跳板，借用
注册映像和独立提供者，并在 Guest 执行与重入期间持有 VM 局部帧。JNI 引用归 VM，
Host 提升返回值、作废帧令牌并恢复上层状态，然后归还借用。调用者的载体由线程释放
接口回收。原生展开和详细性能测量继续使用带相应处理的入口。
Guest 回调只填充生成的 Host 解码器会读取的槽位，实参及复制的 `va_list` 状态
在响应返回前保持有效。

## 在已有 ART 的进程中借用载体

使用对应 ABI 的 SDK 归档中的 `borrowed/`。本地构建时，先构建
[GNU 载体运行时](../../../core/docs/zh/BORROWED_CARRIER.md)，将输出目录通过
`GW_BORROWED_PROVIDER` 传给 `scripts/build-runtime.sh --module jvm-jni`。用独立的
`GW_RUNTIME_OUT` 存放此包。部署同包的 `libguest_service.so` 和
`libguest_dispatch.so`，将 GNU 别名目录与 dispatcher 的安装目录都加入 `library_path`。

ARM64 的 provider 使用 `--carrier-compat --sdk-runtime` 构建。SDK 编译 glibc 和 GNU
编译器运行库时保留 x18，打包时检查制品指令。构建 GCC 需要宿主 GMP、MPFR 和 MPC
开发包。打包检查覆盖随包的库。

在独立的生命周期线程启动内嵌 HotSpot，配置审核过的 JVM adapter profile。调用
`gw_host_runtime_start` 时使用该 VM 的 `JNIEnv`、借用载体后端和已安装映像清单，
并设定 `guest_notification` 为零、`signals` 为空指针。部署通过借用载体 GNU TLS
ABI 审查的模组及依赖。默认配置下，ARM64 代码须保留 x18。Guest 信号投递和
原生恢复有各自的接入契约。

真实 GNU owner 负责打开、解析和关闭 ELF 映像。VM 调用线程保留 bionic 线程指针，
执行 JNI 初始化、方法和回调。各载体有独立的 Guest 栈和逻辑 TLS。注册表分块扩容，
并复用已退役的槽。普通 JNI 调用可以在不同载体上并行执行，当前载体重入时使用嵌套调用帧。
符号查询由 GNU owner 执行，调用线程无需借用载体。

启用[共享环境和虚拟机句柄](README.md#bamboojdk-21-的可选-jni-路由)后，
HotSpot 在整个调用期间保持原始 JNI 句柄有效。ARM64 绑定时分别统计整数和浮点参数。
超出对应寄存器容量时，完整入口按原顺序将栈参数槽复制到对齐的 Guest 栈，
引用槽中保留原始句柄。每次重入使用挂起的 Guest 帧下方的空间。
桥在参数区下方为原生入口预留 16 KiB，空间不足时在调用目标前抛出
`StackOverflowError`。

令牌模式把入口局部引用放在调用帧里。同一载体重入时仍能解析外层帧中有效的令牌。
删除局部引用或退出原生入口后，对应令牌失效。此模式下需要栈参数的签名，
以及没有可用 ARM64 跳板的绑定，继续使用 libffi。

ELF 构造函数、析构函数和符号解析器在 GNU owner 上执行。它们必须独立于 JNI 及正在等待
Guest 符号查询的线程完成。需要调用 VM 时，在载体上的 `JNI_OnLoad` 和 `JNI_OnUnload` 中进行。

装载和卸载独占桥接执行范围，让 GNU owner 能在其他载体停止调用期间刷新逻辑 TLS。
普通调用在各自的载体上发布活跃状态，装载器在进入独占事务前检查这些记录。
发生冲突时，JNI 入口可抛出 Java 状态异常，装载事务可返回 `GW_E_BUSY`。
分配失败仍使用独立的容量错误。

所有调用静止后，在各调用线程从 VM 分离前调用 `gw_host_runtime_release_thread`。
ClassLoader 卸载时，后端先把映像标记为正在关闭，再由附着到 HotSpot 的守护线程在
JVM 装载锁之外执行 `JNI_OnUnload` 和清理。重新装载同一映像可在关闭完成后重试。
等所有排队的卸载完成后，在生命周期线程关闭 SDK。清理期间调用
`gw_host_runtime_release_thread` 若返回 `EBUSY`，可在装载事务完成后重试。

### ARM64 Guest 使用 x18

使用 `GW_EXECUTION_BORROWED_CARRIER` 时，可选择 `GW_HOST_RUNTIME_CONFIG_V3`，
把 `borrowed_options` 设为 `GW_HOST_BORROWED_X18`。在 ART 和 HotSpot 安装好
最终内核信号处置后启用。SDK 运行时读取这些处置，调用前先恢复挂起的 Host `x18`。
JNI 回调继续走借用载体的域切换。Guest DSO 可以直接使用，无需机型信号 profile。
内嵌 VM 每次进入原生代码时提供 Android 平台寄存器，SDK 恢复该次 Host 上下文保存的值。

启动器须维持[内核处置契约](../../../core/docs/zh/SIGNAL_BOOTSTRAP.md#使用-x18-的-arm64-借用载体)
直至 SDK 关闭。相关处理器映像须保留，载体准入期间的备用信号栈须保持稳定。存在
一次性内核处理器时，该选项返回 `ENOTSUP`。若载体准入或关闭时发现已认领的入口
被替换，须丢弃进程。Guest 自行修改内核信号处置、从信号处理器重入 JNI、任意跨越
借用载体边界的非局部跳转超出此契约。

## VM 启动前的同线程接入

启动器提供实际 JVM 线程上的 `JNIEnv`。加载 VM 前在原生主程序中完成
[Host 启动期信号路由](../../../core/docs/zh/SIGNAL_BOOTSTRAP.md)。可选通道配好后，
用 `gw_host_signal_contract_init()` 填充 `signals`。启动接口在准入 Guest 代码前
校验 Host 注册和所有权契约。

使用独立启动/生命周期线程，其上下文零服务 Guest 监督线程的控制通道。应用 native 调用在其他已附着 VM 线程上执行，各自获得同线程收养域。

start 返回零或 errno。启动 GNU 代码前，Host 打开服务文件并核对 ELF note 中的
私有传输版本，再通过 `/proc/self/fd` 将同一个已打开文件交给动态链接器。
监督线程初始屏蔽可捕获信号，校验共享布局、必需能力和补丁 libc ABI 后，
才注册面向 Host 的信号入口并应用继承的掩码。桥初始化开始后的失败使 runtime
隔离并保留资源，调用方必须丢弃进程。
校验失败后桥仍为 `GW_HOST_NEW` 时，可以修正配置后重试。runtime 先认领桥，再创建
分发线程或启用 Guest 故障路由，因此拒绝配置不会遗留这两类副作用。启动与关闭
调用重叠时返回 `EBUSY`，此时不会访问传输状态。桥认领后的终止性失败保留辅助线程。

启动 GNU 代码前，接口创建真实 Host 分发线程，遵守
[信号转交契约](../../../core/docs/zh/HOST_SIGNAL_RELAY.md)。真正 GNU pthread 收到
路由的 Host 信号后，等待分发线程执行完处理器。中继会明确改变处理线程；
分发线程不会自动附着到 VM，也不能在信号处理器中调用 JNI。宿主已经启动分发线程时，
runtime 只借用它，关闭后保留其运行；否则 runtime 拥有该线程，在 Guest 控制停止后
join。两种情况都在请求未完成时拒绝关闭。外部所有者在 runtime 关闭之后、还原路由器
之前 join 借用的分发线程；外部发送者必须已静止。

shutdown 要求生命周期所有者、停止生产者、native 工作静止且模块已关闭。它不取消
调用、不销毁 VM，也不卸载已保存栈/TLS/代码。空闲 VM 绑定和 GNU 监督线程保持固定。
Guest 信号描述符仍打开或 Host 描述符等待仍在进行时，在关闭桥之前返回 `EBUSY`。
关闭最后一个描述符引用后可重试。成功关闭后的重复调用返回 `EALREADY`。两个后端
均遵守 [生命周期契约](LIFECYCLE.md)。

确认 STOP 前，监督线程 join 自己的 worker，通过原生内核掩码屏蔽所有可捕获
信号，并撤销自己的 Host 信号注册表入口。随后永久停在原生 futex 中，不再轮询
应用命令。Host 在停止自己的分派线程前核对已确认的掩码，避免恢复路由器后，
空闲 GNU 监督线程进入原生 Host 处理器。`SIGKILL`/`SIGSTOP` 保留原生内核语义；
这不代表完整的 VM/ART 接收者静默，也不允许解除 GNU runtime 映射。诊断线程名
为 `gw-guest-owner`。就绪、描述符预检和 STOP 确认等待各使用 15 秒单调时钟截止时间。
桥提交关闭后，如果 STOP 或分发线程 join 失败，返回终止性 `EIO` 并保留剩余资源。
私有传输支持描述符预检和静默 STOP 确认，旧服务在激活前被拒绝。

`build-guest.sh` 使用 `-O3` 构建 GNU Guest JNI 服务。`scripts/package-runtime.sh` 将其与
支持收养的 libc 及 `domain-runtime.json` 清单一同打包。Guest 模组内部的原生循环优化由
该模组自身的 DSO 构建决定。`GW_DOMAIN_RUNTIME` 可显式选择匹配目录。打包器拒绝 ABI
或收养版本错误的清单。

两种 JNI 后端都会复用 Guest libffi 已准备好的原生调用接口。缓存分为 32 组，
每组两项，最多保存 64 项；只有方法描述符完全匹配才能复用。组已满或遇到并发
写入时，当前调用在自己的栈上准备接口。缓存发布后保持只读，内容仅涉及 Guest
ABI 类型，因此模块卸载时仍可正常释放原生方法。

### 打包后的 glibc 库名

打包时校验每个随包 Guest 库的架构与完整 `DT_SONAME`。`domain-runtime.json` 中的
`glibc_aliases` 记录 ABI 库名及其打包文件。两个 ABI 的 `libdl.so.2` 均对应
`libguest_dl.so`。解包使用时，将 `compat/glibc-libs` 加入 `library_path`。移动制品时保留
目录中的相对符号链接。

`libgcc_s.so.1` 对应随包的 `libguest_unwind.so`。官方 SDK 归档也包含
`libguest_stdcpp.so` 及其 `libstdc++.so.6` 别名。本地构建可使用相同设置。

```sh
GW_PACKAGE_LIBSTDCXX=1 scripts/build-runtime.sh --module jvm-jni
```

两份编译器运行库都来自目标 ABI 选用的 GNU 工具链。打包时检查它们的
`DT_NEEDED` 能否由随包库提供，GNU loader 在装载模组时检查所需的符号版本。
启用 C++ 库并显式设置 `GW_DOMAIN_RUNTIME` 时，使用由当前 SDK 构建的运行时，
以便 GNU loader 在依赖解析时校验自己的 SONAME 别名。

归档包含匹配的 glibc 运行库，包括解析器、向量数学库、NSS 和兼容库。可选的内存分配调试库已从归档移除。
每种 ABI 的完整 SONAME 见 `glibc-libs.tsv`。`compat/gconv/` 包含匹配的字符转换模块
和配置。使用这些模块时，完整部署该目录，并在第一次调用 `iconv_open` 前设置 Guest
的 `GCONV_PATH`。

打 APK 时，将匹配的 `libguest_*.so` 部署为安装时解包的原生库，并保持文件内容不变。
将对应 ABI 的 `glibc-libs.tsv` 加入 assets。宿主启动运行时前，调用
`GuestLibraries.prepare(privateStorage, nativeLibraryDir, catalogStream)`。辅助类按清单校验已
安装文件，在应用私有目录中创建可复用的链接。把返回目录加入 `library_path`，
`loader_path` 和 `service_path` 继续使用已安装的 loader 和服务路径。

GNU loader 通过搜索路径处理裸库名和 `DT_NEEDED`。按路径装载时，使用实际存在的别名路径，
例如 `<别名目录>/libdl.so.2`。内置别名采用完整 ABI 名称。应用按需提供其他依赖，GNU loader
按宿主配置的目录及依赖的 RUNPATH 查找。

Android x86_64 冒烟套件以已安装测试 APK 的应用 UID 启动 HotSpot。主用例通过
`System.load` 装载 `DT_NEEDED` 中只有 `libdl.so.2` 的 DSO，检查冷装载会映射
APK 内的 `libguest_dl.so`。对照 DSO 只依赖 bionic 的 `libdl.so`，Guest 装载增量为零。
两个 DSO 都使用无版本约束的依赖。[冒烟测试入口](../../../jvm-jni/tests/smoke/run.sh)

随包发布的 GNU loader 为带有 RUNPATH 或适用 RPATH 的 Guest DSO 解析 `DT_NEEDED` 时，
会在按库名复用已装载的依赖前，按原有优先级检查配置的搜索路径。如果搜索结果是另一份文件，
本次装载会在新映像的构造函数执行前被拒绝。诊断列出已装载文件、候选文件以及已知的请求者。
诊断超出桥接缓冲区时，完整文本会写入 Guest stderr。解析到相同设备号和 inode，或配置路径
中找不到候选时，可以复用已装载的依赖。

下面的回归使用打包的 GNU loader 和辅助 JAR，验证首次解析 `libgcc_s.so.1`。
如果包内包含 `libstdc++.so.6`，还会验证 C++ 字符串分配和异常展开，以及 loader
能否通过自身的别名被复用，并拒绝按同名加载另一份文件。
在 x86_64 上测试 arm64-v8a 制品时，使用 GNU 交叉编译器，并附加
`--runner qemu-aarch64`。

```sh
python3 android-jni/tests/runtime-aliases.py --package "$GW_PACKAGE" \
  --helpers "$GW_PACKAGE/glibc-bridge-helpers.jar"
```

`tests/runtime_sdk.py` 仅通过安装的 CMake 包和头构建消费者，检查默认同线程及旧后端拒绝、JNI 装载/回调/数组/TLS、生命周期与普通 libc 拒绝。依赖路径均由命令行显式提供；日志、清单与结构化结果在 android-jni/build/tests/runtime-sdk/。`tests/runtime_sdk_android.py` 使用显式审阅的 JRE 启动夹具/profile 在 ARM64 重复检查，并未把 VM 创建移入 android-jni；结果在 android-jni/build/tests/runtime-sdk-android/。

关闭测试除 API 返回值外，还通过 `/proc/self/task` 检查监督线程实际的内核
信号掩码与 futex 等待。生产运行时不依赖这些 `/proc` 观测。

普通服务执行 Host 信号保留策略。跨 libc 域的独立 Guest 投递需要下述显式配置。
参见 [core 信号所有权](../../../core/docs/zh/DOMAINS.md)。

可选 unwind 服务为同步故障使用所属 Guest 的
[处置快照](../../../core/docs/zh/SIGNAL_ACTIONS.md)。重新注册不再分配固定的记录，
正在执行的投递保留自己的完整处置副本。

启用可选 native unwind 构建后，V2 配置可在 `guest_notification`
显式指定一个未占用的公开 RT 编号，已占用的编号会使准入失败。匹配的 Guest
服务在 clone 前预留 pthread 身份，在创建返回前发布 TID，并把带标签的消息
路由到所属 GNU 信号入口。普通 Host 消息仍走 Host 分派线程。GNU 63/64 的取消
和凭据处理器保留原生注册。STOP 确认所有应用接收者退休后才释放 Guest 注册表。

同线程后端还要求在启动时准备好 Host 延迟信号通道及原生展开拦截。载体运行
Java、在 Host libc 内等待或执行转发的 Host 处理器时，Guest 接收者使用真实
收养的 GNU TCB。嵌套入口使用最近的 Guest 帧，并在切换前记录活动栈边界。
见 [Guest 异步入口](../../../core/docs/zh/GUEST_ASYNC_ENTRY.md)。

带标签发送、处置和屏蔽集合消费使用匹配的 Guest libc ABI。Guest signalfd 支持
就绪通知、描述符别名和并发关闭。作业控制信号按 Linux 原生语义发送，使用由 Host
拥有的共享处置。Guest 尝试改写作业控制处置会收到 `EBUSY`。信号等待契约覆盖
Host 超时与重启行为，以及私有入口、直接系统调用的原生限制。参见
[信号等待](../../../core/docs/zh/SIGNAL_WAITING.md)。

受支持的原生转移可以恢复保存的上下文，并清理被放弃路径中由桥持有的 JNI 资源。
契约要求原生目标有效，并保留仍存活的 Java 帧。参见
[非局部恢复](../../../core/docs/zh/NONLOCAL_RECOVERY.md) 与
[已安装 SDK 测试](SDK_TESTS.md)。
