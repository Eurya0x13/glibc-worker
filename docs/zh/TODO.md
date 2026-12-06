# 项目待办

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] 在 `experiment/zig-bindings` 评估局部 C 到 Zig 迁移。
  保持公开 C ABI，比较正确性、构建要求和性能。
- [ ] 有可置位 `FPCR.IOE` 的 ARM64 设备时，验证硬件 `SIGFPE`。
  [条件验收](../../core/docs/zh/BORROWED_CARRIER.md#arm64-硬件-sigfpe)

## 同线程 JNI 性能

Host 和 Guest 共享进程地址空间，通过共享帧同步调用。借用载体在同一线程上切换
执行域，支持反向 JNI 回调和嵌套重入。部分跨线程等待使用 futex。目标是在兼容
glibc JNI/JNA 的前提下接近原生 ARM64 性能。用等量工作验证反馈中的性能差距，
并先统计真实负载的参数类型和数据大小分布，再排优化优先级。

### 1. 审查执行域边界

- [ ] 标出 Host 到 Guest、Guest 到 Host 的实际代码路径。审查栈切换、寄存器保存、
  上下文初始化与恢复、信号和异常路径、Guest TLS/DTV 解析及跨线程等待。统计指令，
  排查重复的状态检查、线程状态查询及间接跳转。核对被调用方保存的 GPR/SIMD 状态、
  参数和返回值寄存器、SP、LR、PAC、BTI，以及适用的 x18 约束。
- [ ] 跟踪共享帧的预留、初始化、参数打包、分发、返回和回收。检查堆分配、整帧清零、
  重复复制和解析、锁的持有范围，以及嵌套重入时帧的扩容。覆盖失败和栈展开后的恢复。
- [ ] 盘点现有测试与基准。第一轮交付附源码位置的架构审查、初步性能风险报告和
  基线测试计划。明确区分源码已确认的行为、实测开销和待验证的假设。

### 2. 建立原生基线并拆分测量

- [x] 建立独立 C 夹具，覆盖标量调用、空往返、帧复用、参数打包、模拟回调和重入、
  futex 往返。 [运行说明](../../android-jni/docs/zh/SDK_TESTS.md#同线程调用开销)
- [ ] 补齐对照矩阵。独立套件可脱离 Minecraft 和 JVM 运行，真实 JNI 引用、回调和
  Guest TLS 补测沿用 SDK 夹具。

  | 用例 | 测量内容 |
  | --- | --- |
  | B0 | 带可观察结果的原生直接调用基线。 |
  | B1 | 使用正式切换汇编和适用的载体入口测空往返。 |
  | B2 | 在最少 Guest 工作下测帧预留、初始化、入栈出栈、复用、扩容与回收。 |
  | B3 | 覆盖整数、浮点、指针、JNI 引用、数组、Buffer 和混合签名，拆分参数转换与数据复制。 |
  | B4 | 测多层反向回调和 Guest 重入，拆分域切换、帧处理、引用管理、锁竞争与恢复。 |
  | B5 | 测 futex 等待与唤醒、互斥锁、条件变量、跨线程任务等待和唤醒延迟。OS 调度切换与执行域切换单独计量。 |

- [ ] 使用相同输入和调用次数，校验结果，预热后按 10,000、100,000、1,000,000 次
  多轮运行。报告均值、p50、p95、p99、吞吐量和 CPU 时间，注明分位数基于单次操作
  还是批次均值，并单列冷启动。Simpleperf 采集设备支持的周期、指令、缓存未命中和
  调度切换数据。用 Perfetto 归因等待和唤醒，记录设备和可用计数器。
- [ ] 优先复用现有统计机制，统计双向域切换、帧入栈出栈和分配、函数及引用解析次数、
  复制字节数、最大重入深度、TLS 辅助函数调用以及 futex 等待和唤醒。计数留在线程
  或载体本地，使用采样或批量计时限制开销。

### 3. 按测量结果验证局部优化

- [x] 实现高频 JNI 签名的 Guest 类型化调用、同线程调用帧直接交接和双向按实参
  数量打包。在 ARM64 上通过 BambooJDK 的 JNI 表测量 `GetLongField` 和 `SetLongField`。
- [ ] 在 ARM64 上拆开借用载体普通切换和完整上下文恢复，分别测量状态发布、寄存器
  保存恢复和返回。验证保留原 Android 线程指针的切换及普通返回快路径，并一起验证
  展开信息、x18、浮点状态和切换指令窗口的信号投递。x86_64 单独测量。
  [Wine ARM64 调度器](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/unix/signal_arm64.c#L1914-L1976)
  · [Wine 切换窗口恢复](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/unix/signal_arm64.c#L1441-L1460)
- [ ] 区分 Guest 类型化调用和 VM 到 Host 的入桥开销。测量 Guest 路径特化后仍有的
  libffi 闭包、JNI 局部帧和引用处理。只对已验证的 JNI 描述符和调用约定评估 Host
  类型化入口。对目标已解析的常见整数和浮点签名评估生成专用入口，引用、数组、
  Buffer 和复杂签名保留通用 ABI 路径。保持异常处理与绑定生命周期。
  [Berberis JNI 生成器](https://android.googlesource.com/platform/frameworks/libs/binary_translation/+/refs/heads/main/jni/gen_jni_trampolines.py#95)
  · [Native Bridge 准入](https://android.googlesource.com/platform/frameworks/libs/binary_translation/+/refs/heads/main/native_bridge/native_bridge.cc#437)
- [ ] 分别测量正向参数打包和反向回调打包，评估可直接在调用帧内填写的参数和返回值。
  同一候选实现须给嵌套调用独立帧，并验证 GNU 线程回调和并发卸载期间的存储生命周期。
  [FEX ThunkLibs](https://github.com/FEX-Emu/FEX/blob/main/ThunkLibs/README.md#implementation-outline)
  · [FEX 回调调度器](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Core/Dispatcher/Dispatcher.cpp)
- [ ] 拆分对象令牌和字段 ID 解析、反向 JNI 交接、VM 实际字段访问的成本。先统计真实
  负载的基本类型字段读写次数。字段访问继续经 VM 的 JNI 表，由 VM 处理安全点、字段
  监视和故障恢复。
  [HotSpot 21 ARM64 JNI 字段快路径](https://github.com/openjdk/jdk21u/blob/master/src/hotspot/cpu/aarch64/jniFastGetField_aarch64.cpp#L106-L187)
- [ ] 评估载体本地帧的预分配和复用，区分首次准入的上下文初始化和稳态复用。
  兼顾扩容、分配或回调失败时的回滚，每个暂停的帧都有独立存储。
- [ ] 检查反向回调和重入是否重复初始化载体、解析引用、分配帧和恢复状态。
  验证执行 Host 或 Guest 用户代码前已释放运行时锁。
- [ ] 对照原生 Bionic TLS 和借用载体上的 Guest TLS，分别测量稳态读写、DTV 查询、
  模块解析和 TLS 初始化。按实测评估可缓存的状态，维护 Bionic 对物理线程指针的
  所有权及 Guest TLS 生命周期。
- [ ] 检查普通同线程调用是否执行 futex 操作。对实测的跨线程成本，拆分竞争、多余
  唤醒、虚假唤醒和等待状态转换。

每个候选方案记录源码位置、实测原因、预期收益及依据、正确性风险、验证与回滚方法。
每轮只实现一类测得的优化，保留基线与候选数据。精简寄存器保存或调整栈切换前先验证
ABI、栈展开和信号状态。保持分配器归属、两侧 TLS、JNI 异常传播、引用生命周期、
回调顺序、重入和通用分发路径。性能验收前重跑适用的信号、异常、重入、GNU 线程回调
和关闭重载回归。

### 4. 验证启动器负载

- [ ] 定位 BambooLauncher 地平线负载的帧长尾回退。先测 A/A 波动，等 Java 编译和
  LOD 负载达到可比状态再交替跑 A/B。记录编译层级和渲染线程运行时的 CPU 频率，
  分别测量交换缓冲区调用内外的运行、可运行和阻塞时长。将长帧间隔和交换缓冲区、
  调度、栅栏事件对齐，记录同一路线上的 LOD 完成量及数据库产出。

收益须可重复且超出 A/A 波动，输出等价，帧长尾和完成工作量均通过回归。
采样和原始日志保存在本地构建目录。

### 暂停的调查

- [ ] 定位 ARM64 上地平线关闭时的 Scudo 崩溃。追踪跨 JNI 共享的原生缓冲区从分配、
  访问到释放的过程，覆盖 Zstd 的直接缓冲区和裸地址。找出首次无效访问或释放，验证
  每个候选实现都能保存并回到标题界面。
