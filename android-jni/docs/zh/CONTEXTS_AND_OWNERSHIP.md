# 上下文、重入与注册所有权

[English](../en/CONTEXTS_AND_OWNERSHIP.md) | [简体中文](../zh/CONTEXTS_AND_OWNERSHIP.md)

本契约规定 JNI 交互的线程身份、共享调用帧和 native 注册生命周期。装载层的执行借用另见 [执行 scope](../../../bionic-dlopen/docs/zh/EXECUTION_SCOPES.md)，不可恢复失败见 [失败处理](FAILURES.md)。

## 线程绑定和容量

Host 线程首次进入桥时绑定独立上下文及收养的 Guest 域，保持到线程退出；Guest 自建线程 AttachCurrentThread 时绑定独立上下文及 Host JNI helper，DetachCurrentThread 后由控制线程回收。上下文保持线程的 JNI/TLS 身份，不会在每次调用结束后移交给无关线程。Host 来源线程不能通过 Guest DetachCurrentThread 分离。

`GW_CONTEXTS` 是初始内联容量，默认 16，构建时可设 2..256；包含 owner 上下文。Host 调用线程和 Guest 附着线程共享同一动态目录。没有空闲项时按 16 项增长，双方以 CAS 竞争单个 FREE 槽，不会等待其他线程归还旧槽来满足新的附着。退出、detach 或启动失败安全完成后，槽可复用；容量保留。

Guest pthread 保持自己的 GNU TID 和 TLS。附着 VM 的 Host helper 有独立的 TID、
Java Thread 身份和真实 JNIEnv。helper 通过带序号的通知处理反向 JNI，
Guest pthread 可在自己的栈上处理嵌套调用。附着和分离都等待 helper 确认。
Host 来源载体的普通反向 JNI 使用直接交接。

Zig ELF 执行器区分 GNU owner、载体和 Guest pthread。桥接装载、关闭、查符号和
代码归属查询由 owner 执行。其余两种来源经过 ELF 锁排队，并等待 futex 确认。
`JNI_OnLoad` 和 `JNI_OnUnload` 仍在指定 JNI 上下文中执行，分别位于相应 ELF
操作之后和之前。

普通调用帧初始为每上下文 12 层，超过后按 16 层增长。Host 命令与 Guest JNI RPC 使用同一套稳定帧地址，已有 request/response、参数和返回值不移动。正常深度不再受 12 限制；实际可用深度仍受 VM/线程栈、内存及有符号索引溢出检查约束，不承诺无限递归。

增长失败时，Host 入口保留原异常或抛 OutOfMemoryError；Guest AttachCurrentThread 清空输出 JNIEnv 并返回 JNI_ENOMEM。Guest 另有一个独立应急 RPC，不需要分配新的调用帧即可报告失败、查询/清除异常或执行必要释放；它不绕过 JNI 线程身份规则。整数边界按资源不足拒绝，不能发生有符号溢出后继续访问。

## 存储与发布

共享目录采用四级、每级 256 分支的 radix 索引，叶页保存连续 16 项。初始项内联，扩展页由当前 libc 域调用 mmap 建立；目录和叶页只通过原子 release/acquire 发布，竞争失败者只 munmap 自己尚未发布的候选页。发布后的页不移动、不回收，保留到承载进程退出，避免另一域仍持有地址时释放。

共享页只有 POD、原子序号和稳定地址。附加时的线程名与线程组借用到 helper 确认请求为止。启用路由时，已注册的 Guest 线程在分离前可通过 JNIEnv 使用公开 JNI 函数表。两侧的 pthread、分配器和私有线程记录仍由各自 libc 管理。引用存储的每上下文索引使用 Zig 动态向量，索引增长不会移动已发布引用槽。

启用虚拟机句柄时，借用的 Java 线程直接使用虚拟机的 JNI 句柄和局部引用帧。
在令牌模式下，已准入的借用载体独占 native 入口的局部引用令牌。Zig 在帧内存储入参引用和回调结果，
超过内联容量时在同一载体上扩容。内层 VM 局部帧可以回收自己的令牌，同时保留外层
入口的引用。旧令牌无法匹配后续入口或其他载体。

反向 JNI 先解析载体局部参数，只有参数使用共享引用表时才为参数解析获取共享表锁。
全局引用、弱引用和已登记 ID 仍使用共享存储。没有私有帧或私有预留失败时，沿用
共享表回退。

初始容量并非资源预算：每个绑定上下文还需要线程栈、VM 附着和私有状态。增长可能受操作系统和 VM 限制而失败。上下文复用不重置事件 epoch，也不丢弃已经发布的帧目录；关闭和永久隔离均不意味着可安全撤销任意在途工作。

Host 来源的上下文在收养成功后从预留转为运行。载体释放域后，上下文槽才能重新使用。Guest 自建线程通过 Host 控制线程附着，双方完成清理后归还槽。

## 类注册与交接

一个 Java 类的桥接 native 注册同一时间只归一个逻辑模块；类记录使用 weak 引用，不延长 ClassLoader 寿命。

每次 `RegisterNatives` 传入非空方法表时，Host 先复制这张表，再向 GNU
加载器所属线程发出一次同步请求，逐个查询函数地址的归属。Host 核对所有者，
取得所需的代码提供方执行范围后，才在副本中用跳板替换各函数地址。
多次 JNI 调用仍按原有顺序分别执行。

1. RegisterNatives 在发布前预留类、持有模块执行 scope。一个类有注册/注销在途时，其他更新明确拒绝，不能覆盖或接管。
2. 到达真实 VM 前的准备失败撤销本次未发布记录和新建跳板。VM RegisterNatives 即使失败也可能发布部分方法，因此该阶段失败后继续保留所有权及跳板，直到安全注销/卸载。
3. 显式 UnregisterNatives 对有主类要求当前模块相同；无当前模块时可根据已记录类所有者借用模块。无主类也预留注销事务，防止注销与新注册竞态。
4. VM 注销成功且没有 pending exception 后，删除类所有权记录，其他模块可重新注册。只释放类记录，旧模块跳板仍保留到模块卸载，避免影响其他类或在途调用。
5. 同步执行的 `JNI_OnUnload` 可以注销仍归其关闭模块登记的类。钩子返回后该权限结束，
   最终解绑只处理仍归该模块登记的类。
6. 对有主类的注销结果不确定时永久 quarantine，保留类记录、跳板和映像，由宿主丢弃进程；不自动杀应用或尝试恢复。

Zig 注册表按模组索引仍有效的登记。显式注销和自动回收使用同一注销状态。
取得该状态后，在注册锁外提升 VM 引用并调用注销。状态在 VM 结果明确之前保留弱引用。
调用方仍须同步 Java 方法、缓存入口和卸载。

方法与字段查找先比较请求类与已登记 ID 的弱声明类，匹配时直接复用 ID。
未命中时再按需通过反射确认声明类。描述符解析与弱引用创建在共享表锁外执行，
发布时再核对并发插入。字段缓存继续按各载体的失效规则处理。

这些约束围绕 [JNI RegisterNatives / UnregisterNatives](https://docs.oracle.com/en/java/javase/26/docs/specs/jni/functions.html#registering-native-methods) 的类级注册与重新链接语义实现，不扩展为任意方法级多所有者模型。

## 依赖函数的归属

注册归当前模块。配套的 GNU loader 独立识别函数所在的实际可执行映射及其代数，
跳板记录该代数和保活依据。符号查找返回的入口遵循同一规则。

Guest 注册表将桥的句柄代数与 GNU 的 `link_map` 和串号关联。映射地址重用时，
只有串号也匹配才能确认受管理的提供者。若 `dlclose` 失败，注册表保留映射记录，
同时关闭该代数的调用准入。

- 如果函数位于注册模块自身或其 ELF 依赖闭包，注册模块的执行 scope 足以保活代码。
  证明在 glibc 的 loader 锁内检查其依赖列表，覆盖隐藏函数地址。
- 独立装载且受管理的代码提供者有自己的代数。发布和调用入口时同时持有注册模块与
  提供者的 scope。提供者关闭或重新装载后，旧入口拒绝新的调用。
- Guest 自行打开的未管理 DSO 缺少独立保活租约，桥拒绝为其生成入口。
  直接调用和原生句柄关闭仍由模组管理。

Guest 附着线程没有当前模块时，全部函数地址必须归同一个受管理的提供者，
才能确认注册归属。无法确认或混合归属的批次在发布任何 VM 入口前拒绝。

每次装载独占对应的 JNI 帧和映像的预备准入。通过 `JNI_OnLoad` 重入时，
同一载体可以完成另一项装载。外层装载失败时，回滚先关闭外层准入并撤销其登记，
再释放映像。清理再次抛出异常时，原先的 Java 异常仍会保留。

在批量注册期间，Zig 管理注册所有者和各独立提供者的执行 scope。
遇到正在退休的提供者时，批次停止发布，并按相反顺序归还已经取得的 scope。

退休调度器串行处理关闭入队和卸载线程启动。卸载线程附着 Host VM 执行延迟关闭，
并在线程完成关闭后从 Host VM 分离。线程启动或回收失败时隔离桥接运行时。

卸载事务在解绑 VM 方法或关闭映像前恢复外层钩子状态。钩子抛出异常时，
清理过程保留首个异常，并在回收 JNI 帧前恢复它。

## 验证入口

- `python3 android-jni/tests/context_pages.py`：ASan/UBSan 的并发领取、稳定地址、96 层帧、页分配失败与恢复。
- 同一入口加 `--baseline-ref COMMIT`：固定夹具、C `-O1`，16/256/1024/4096 历史容量下各 1 轮预热和 10 轮测量，十对平衡 A/B，每个容量新进程。`--android-ndk PATH --ffi-include PATH --device SERIAL` 在真机 shell UID 下运行 standalone bionic 构建，并保留热状态。记录的是生产泵送代码的批次平均 CPU 成本，不是 GNU Guest 完整 TLS/JNI/RPC 往返延迟，不能外推游戏收益。
- `tests/failures.py`：生产 Host/Guest RPC 的分配失败、应急异常处理、私有记录/TLS/worker 失败及恢复，VM/worker 使用替身。
- `tests/bindings.py` / `tests/resources.py`：真实 libffi、类更新重入拒绝、交接、注销失败隔离，以及 Zig owner 目录增长和 OOM。
- `jvm-jni/tests/coverage/run.sh --device SERIAL`：真实 Android JRE 下三轮 Host/Guest 各 32 线程、32 层重入、共享依赖注册、后台顶层逆向归属、歧义/混合批拒绝与卸载后的所有权检查。既有 scope、mutex、JNI、回滚和最终零引用/closure 检查继续执行。

这些验证不等于完整 ART/JNI 兼容，不涵盖任意后台代码、用户锁、纯 pin 环、deadline 或安全取消；后者继续属于 AUD-08。
