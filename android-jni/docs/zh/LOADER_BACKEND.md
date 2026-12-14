# JNI 装载接口与宿主接入

[English](../en/LOADER_BACKEND.md) | [简体中文](../zh/LOADER_BACKEND.md)

本项目把 JNI 生命周期和调用约束适配到 bionic-dlopen 的 C 装载层。GNU 库始终由完整 Guest loader/libc 线程域加载；不会在 bionic 线程上直接调用 GNU 函数指针。

## 依赖和接口分工

| 组件 | 职责 |
| --- | --- |
| `include/loader_backend.h` | v1 JNI 装载函数表、显式方法描述符和结构化错误 |
| `host/loader_backend.c` | JNI 版本/描述符检查，转换 C transport 与 JNI 结果 |
| `host/loader_transport.c`、`host/command.c` | 装卸载事务相位、异常保留和 RPC 命令提交 |
| `include/host_bridge.h` | Host 配置与公共桥接生命周期 |
| `include/jni_vm_adapter.h` | 虚拟机载体路由和入口桩 |
| `host/image_policy.c`、`GuestImages` | 按原始内容匹配已安装映像或显式使用直接路径 |
| `guest/` | GNU JNI 代理、Guest 装卸载和 RPC 服务 |

句柄代数、重复 inode、模块状态、活跃借用和关闭等待由 [bionic-dlopen](../../../bionic-dlopen/docs/zh/README.md) 管理。固定 JRE 的 NativeLibraries 钩子和反射签名处理属于 [jvm-jni](../../../jvm-jni/docs/zh/ADAPTER.md)。

## 查询与调用

```c
const struct gw_loader_api_v1 *api =
    gw_loader_query(GW_LOADER_ABI_V1, sizeof(struct gw_loader_api_v1));
```

查询可能返回 NULL；调用者必须检查 ABI 和大小。JNIEnv 必须来自当前附着线程及目标真实 VM；不得借用其他线程或其他 VM 的 JNIEnv。

| 操作 | 约定 |
| --- | --- |
| `open(env, path, flags, &library, &error)` | AUTO 根据 ELF GNU 标记决定路由；GUEST 由调用方显式确认 GNU ABI。成功返回逻辑句柄及 JNI 版本 |
| `find(env, handle, symbol, descriptor, &entry, &error)` | 完整描述符如 `(J)J`；返回 bionic Host 跳板 |
| `close(env, handle, &error)` | 阻止新借用，等待已有调用，完成 Guest OnUnload/dlclose 与注册清理 |
| `owns_handle(handle)` | 已退休的 Guest tag 也返回真，防止误传 bionic loader |
| `module_state(handle)` | loading=1、live=2、closing=3、stale=-1，仅供诊断 |

`GW_PASS` 允许继续原平台 loader；`GW_OK` 表示 Guest 已处理；`GW_NOT_FOUND` 仅表示符号未找到；`GW_ERROR` 终止该次 Guest 操作，不得再把同一 GNU 文件交给 bionic 重试。保留已有 JNI pending exception，避免覆盖原 Java 异常。

AUTO 分类损坏或不支持的 ELF 返回 IMAGE，分类器资源上限返回 CAPACITY，均属于 ERROR。只有成功解析且未发现 GNU 标记才允许 PASS，不能把“无法判断”解释为“原平台可加载”。

路径、符号和描述符只在调用期间借用。宿主必须传递 VM 中实际的方法描述符，
因为桥无法核对任意 ELF 函数的原型。宿主负责同步方法调用与卸载，并在关闭后
停止使用缓存的跳板。

## 启动和停止顺序

BambooJDK 使用[虚拟机管理的启动流程](RUNTIME.md#在已有-art-的进程中借用载体)。独立同线程运行时按以下步骤启动。

1. 在目标 VM 启动前初始化 Host 信号路由。
2. 使 VM 可访问 Java 辅助类。
3. 在生命周期线程上向 `gw_host_runtime_start` 传入目标 VM 的环境、映像策略、信号契约以及匹配的 GNU runtime。
4. 启动成功后准入模块。关闭模块并等待调用退出，再由生命周期线程调用 `gw_host_runtime_shutdown`。

加载中、活动中或关闭中的模块会阻止停止。native 跳板、查找和注册发布持有当前 Host 线程的执行 scope；同步重入时记录全部祖先模块及递归次数，正常返回和异常展开都配对归还。从回调关闭当前线程仍持有的任意祖先模块返回 BUSY，且不进入 CLOSING。当前最内层 module 字段只表示调用归属，不替代执行借用记录。

持有任意执行 scope 时，关闭还有活跃借用的其他模块同样返回 BUSY，防止两个回调各持一个模块并等待对方。宿主应退出回调、归还 scope 后再关闭，不得在 scope 内自旋重试。没有 scope 的生命周期线程仍可等待其他线程归还借用；目标没有活跃借用时允许关闭。

这不是通用死锁检测；纯 pin 环、OnUnload/transport 和用户代码内的其他等待尚无通用处置。借用计数不代表任意原生后台线程，模组必须自行停止并 join 后台工作。两类借用及限制见 [执行借用规则](../../../bionic-dlopen/docs/zh/EXECUTION_SCOPES.md)。

当前进程只支持一次配置、一套 Guest 和一个目标 VM。初始化失败后的完整重试、GNU loader/libc 映射销毁与重建尚无通用 API；失败无法安全恢复时应结束隔离的宿主进程。shutdown 不替宿主调用 DestroyJavaVM。单实例状态、所有者线程、关闭前停止生产者，以及 deadline/取消/进程处置规则见 [生命周期契约](LIFECYCLE.md)。

## 卸载与失败隔离

关闭先排空模块借用，再在映像保持映射时运行 `JNI_OnUnload`。同步卸载钩子可以
注销仍归该模块登记的类。Zig 事务随后依次检查剩余 VM 解绑、跳板静止、
Guest `dlclose` 和跳板回收。第一阶段失败即停止清理，向调用方返回隔离原因。
延迟关闭向回收线程返回同一结果。入队成功只确认任务已调度。

回收线程可领取任意借用已排空的模块，排在前方但仍有借用的模块继续等待。
GNU owner 串行执行 ELF 修改及后续 TLS 发布，每次只枚举一遍 TLS 模块，供各载体
租约复用。已有完整 TLS 的载体在 GNU DTV 代数未变时跳过刷新。代数变化时，先准备
载体再重新开放准入。owner 可能替换旧 DTV 或释放失效 TLS 块时，仍排除其他载体执行。

`JNI_OnLoad` 执行期间，初始化线程可以同步调用该映像已注册的方法，其他线程在
装载提交后方可进入。装载被拒绝时，loader 先撤销初始化准入并确认在途借用已经归还，
然后桥注销 VM 入口。Zig 注册表回收未发布的跳板，将已对外发布的模块代数对应的
跳板保留至进程退出，因为 VM 线程在注销时可能已经取到入口地址。即使同一映像使用
新代数重新装载，旧入口也会拒绝调用。随后桥关闭失败的 ELF 映像，跳过 `JNI_OnUnload`。
整个清理过程保留原始 Java 异常。

初始化借用未归还、弱类提升发生 OOM、注册预留仍在途、`UnregisterNatives` 失败
或 Guest 提交及清理命令失败时，桥进入永久隔离。尚可能被使用的注册记录、跳板、
映像和上下文继续保留。返回 `GW_E_QUARANTINED`，宿主必须丢弃进程。
注册在发布 VM 入口期间持有模块借用，CLOSING 或隔离后拒绝新注册。

这不替代宿主对缓存入口和原生后台线程的同步，不能据此承诺任意并发卸载安全。桌面故障注入 `python3 android-jni/tests/audit.py` 使用生产 transport/command 和 VM/Guest 替身检查顺序、保留和异常语义；它与真机正常生命周期回归互补。

线程绑定、动态容量、成功注销后的类交接以及无上下文依赖函数的拒绝规则见 [上下文与所有权](CONTEXTS_AND_OWNERSHIP.md)。

## JNI 能力协商

桥实现 JNI 1.6 基础表及 GetModule，最高声明 JNI 10。Host 在启动时用
真实 VM 的 GetVersion 协商版本。

打开 JNI loader 前，Host 先验证服务 ELF note，再向 Guest 传递固定布局的
第 31 版启动记录。记录包含 JNI 桥源码及 Core、装载器公开头文件的标识、
目标 ABI、共享结构大小、容量、功能位以及协商后的 JNI 版本。Guest 验证
记录后才读取运行时会话，并通过同一记录向 Host 确认就绪或返回启动错误。
请一起部署同次构建的 Host 和 Guest 制品。

| 制品 | 执行与诊断 |
| --- | --- |
| 借用载体 SDK | 保留 Host 线程指针，ELF 操作由 GNU owner 执行。 |
| 收养 TLS 的 SDK | 切换至 GNU TLS。用 `GW_NATIVE_UNWIND_INTEGRATION=1` 为 Host 和 Guest 一起显式启用原生展开。 |
| 独立兼容测试构建 | 使用收养服务，Host 启用测试信号钩子。 |

SDK 清单记录后端、原生展开、测试钩子和 `capabilities.rpc_profile`。设置
`GW_RPC_PROFILE=1` 可以构建匹配的 Host 和 Guest 诊断制品。GNU owner 在载体
准入前准备计数表，Guest 服务将其绑定到自己的 TLS 后才发布就绪状态，并在回收
前清除绑定。诊断构建使用带探针的请求路径，计时对应这一制品。生产装载器调用
DSO 的 JNI 生命周期入口。测试核对清单和实际可用的快照入口，并检查两侧均记录调用。

借用载体执行 ELF 事务时，GNU owner 在刷新 DTV 前核对装载事务序号、各载体的
物理线程指针和当前租约。提交载体等待 owner 的回执，其他活跃载体由事务准入
排除。映像哈希只标识制品内容。GNU owner 在暂时装载之后、`JNI_OnLoad` 之前，
审核映像及其依赖闭包中已链接的 C++ `thread_local` 析构注册导入。不支持的
导入或不可读取的 ELF 表会导致准入失败。libstdc++ 自身映像从带版本的入口
转发析构注册时可以通过检查。ELF 构造器仍在具备真实 GNU TLS 的 owner 上运行。
如果 Guest 代码在运行时解析析构入口，GNU provider 仍须拒绝借用载体上的
不受支持的注册。

Guest GetVersion 返回协商值，GetEnv 和 AttachCurrentThread 拒绝更高或未知的版本并清空输出指针。JNI_OnLoad 的返回值也在提交装载前按同一能力检查，失败走正常回滚。JRE8 宿主最高 JNI1.8，较新 Host 最高 JNI10；这不限制宿主 Java 字节码版本，但不提供 JNI19 及以后新增槽位。

低于 JNI9 的宿主收到 GetModule 请求时抛 UnsupportedOperationException；不会读取宿主 JNI 表的第 233 槽。完整 ART 行为仍需独立验证。

符号名最多 255 字节。JVM 描述符独立存放，最多 65,535 字节。方法解析器支持
最多 255 个形参槽，`long` 和 `double` 分别占两个。实例方法的接收者由 VM 计入
该上限。单次 `RegisterNatives` 最多支持 65,535 项。原生绑定复用已解析的 JNI
布局，相同布局在 Guest 内共享 libffi 调用计划。

Guest 装载查找中，符号或描述符超限返回 `GW_E_CAPACITY`，描述符格式错误返回
`GW_E_ARGUMENT`。JNI 超限抛 `IllegalArgumentException`，分配失败抛
`OutOfMemoryError`，已有待处理异常会原样保留。见 [JNI 失败处理](FAILURES.md)。

## 配置和兼容边界

BambooJDK 使用已安装映像清单和匹配的原始文件，启动时拒绝 `GW_HOST_VM_ADAPTER` 和 `GW_HOST_DIRECT_IMAGES`。可执行性仍受 Android 策略限制。

启动器可以在原生初始化前调用一次 `GuestImages.allowPrivateImages(requestRoot, approved)`。传入新建的应用私有会话目录，以及已独立批准的 ARM64 GNU JNI 资源的小写 SHA-256 到字节数的映射。启动器应在模组代码运行前确定可信资源，禁止根据待加载文件本身授予许可。

已安装清单优先。没有预置映像时仍须提供空清单文件。未命中时，私有映像必须是会话目录内的普通文件，路径各级均禁止软链。宿主逐级打开原文件，通过文件描述符复核摘要和大小，向 GNU 加载器传入 `/proc/self/fd/N`，并保留描述符直到成功关闭模块。此流程不复制、重命名或修改文件权限。Android 拒绝访问或映射时加载失败。

描述符可防止路径替换，无法防止其他写入者就地修改同一文件。宿主必须保护会话目录和文件直到卸载。依赖由 GNU 加载器解析，不经过此批准表。启动前请将已验证的私有依赖目录追加到 `libraryPath`，按 `DT_NEEDED` 中的名称提供依赖，不要依赖 `$ORIGIN` 指向原目录。

大数组策略见 [副本缓存](ARRAY_COPY_CACHE.md)。Host/Guest 只能共享约定的 POD、地址与长度，allocator、FILE、pthread、异常对象及 JNI 引用的所有权不能跨 libc 自由互换。

已有真实测试使用 Android HotSpot。实现使用公开 JNI 并不构成 ART 完整兼容证明；HotSpot 宿主不能把 Android 应用入口的 ART JNIEnv 传入此桥。本接口也不全局劫持任意 bionic dlopen；GNU 库内部 dlopen 则继续使用 Guest loader。
