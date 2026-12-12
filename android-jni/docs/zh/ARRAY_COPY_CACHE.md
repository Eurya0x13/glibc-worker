# 基本类型数组副本缓存

[English](../en/ARRAY_COPY_CACHE.md) | [简体中文](../zh/ARRAY_COPY_CACHE.md)

JNI Get/ReleasePrimitiveTypeArrayElements 返回的副本由虚拟机或 SDK 管理。
一个运行时只启用一套缓存。

## 虚拟机管理副本

ARM64 借用线程使用虚拟机句柄时，虚拟机可以同时提供
`gw_jni_set_array_router_v1` 和 `gw_jni_set_slot_router_v1`。
当选中的 JNI 提供方为 `libjvm.so`，槽路由生效且允许缓存时，SDK 将
16 个 Elements 入口交给当前 VM 函数表，保留 JVMTI 替换和 CheckJNI 检查。
HotSpot 在原始 JNI 入口内已经取得数组长度，因此可以省去额外的
GetArrayLength 和 Region 调用。副本、释放模式、空数组及 Critical 访问语义不变。

日志先打印 `ARRAY_COPY_OWNER vm=1`，随后打印 `ARRAY_COPY_CACHE enabled=0`。
后者和结束统计只描述已停用的 SDK 缓存。即使原载体已经退出，虚拟机仍需
接受其他已附加线程归还的副本。SDK 在这条路径上不保存数组指针。
借用线程夹具的 `--boundary-cost handles` 检验副本生命周期，
`--boundary-cost elements` 测量各尺寸的耗时。

BambooJDK 按基本类型数组的字节数选择缓冲区。不超过 1 KiB 的副本和
大于 1 KiB 且不超过 16 KiB 的副本各有 16 个独立槽位，互不挤占。
1 MiB 到 8 MiB 的副本共用最多 8 个缓冲区，总预算为 32 MiB。
槽位用完或大小不在上述范围内时，HotSpot 按原方式分配。空数组保留虚拟机
原有的返回值。提交修改后，缓冲区仍由调用方持有，直到最终释放。

## SDK 回退

虚拟机未提供上述路径时，`src/host/array_copy.zig` 管理有容量上限的
Host 缓存。C ABI 校验使用 Host 头文件验证 JNI 表槽位。

大数组缓存按总字节数选择 1 MiB 至 8 MiB 的数组，包含两个边界。最多 8 槽、32 MiB 数据容量，按需分配；预算不包含 malloc 元数据、JVM 堆和回退给 JVM 的临时副本。不满足任一缓存条件、槽或预算不足以及缓存分配失败时，均使用真实 JVM 的原始 Elements 路径。

Android 宿主启动时，检查当前 JNI 表中 `GetByteArrayElements` 所属的动态库。识别到 `libart.so` 或 `libartd.so` 时，默认交给 ART 处理全部大小的数组，让 ART 自行决定是否复制。HotSpot 和无法识别的实现默认启用大数组缓存。即使同一进程加载了两种 VM，也只依据当前表选择。

当动态库名为 `libjvm.so` 时，另为 1 到 1024 字节的 `byte[]` 提供 16 个独立的静态缓冲区。每槽 1024 字节，另有状态和对齐开销。空数组和其他基本类型不使用这些槽。原子操作保留槽位直到最终释放，槽满时交给 VM，期间不会占用或驱逐大数组缓存。诊断中的 `small_bytes=1` 表示该策略开启。`active` 包含两类槽，`hits`、`misses`、`fallback`、`retained_bytes` 只统计大数组缓存。

`GW_HOST_ARRAY_COPY_CACHE` 强制开启大数组策略。`GW_HOST_DISABLE_ARRAY_COPY_CACHE` 强制使用 VM 的 Elements 接口，两个标记同时设置时关闭优先。

缓存持有的是仍处于分配状态的原生缓冲区。Android 分配器可能在 `free` 后保留虚拟地址却归还物理页；再次写入临时副本会触发轻微缺页。复用活跃分配避开这条释放／重新触页路径，不需要更改进程级 allocator 策略或锁定物理页。首次使用仍需分配和触页，实际数组内容仍按 JNI 语义复制。

1 MiB 等于 1,048,576 字节。阈值按总字节数计算，不按元素数量；例如 262,144 个 `int` 元素也达到下限。槽位及总容量上限保持独立，较小数组占满槽时仍可能让其他调用回退。

## 所有权与释放

Host 从静态槽或动态分配的缓存获取缓冲区，通过真实 JNI GetArrayRegion 填充，返回 `isCopy=JNI_TRUE`。缓冲区只能交回相应 Release 接口，Guest 不能用 free 释放。

| Release mode | 行为 |
| --- | --- |
| 0 | 回写，再归还槽 |
| `JNI_ABORT` | 不回写，归还槽 |
| `JNI_COMMIT` | 回写，继续保有同一个副本，随后仍须最终释放 |

覆盖八种基本类型。释放时通过活跃指针和类型识别所有权，允许有效的跨调用、跨线程释放。缓存不保留 JNIEnv、类加载器或 JNI 对象引用；调用方仍须保证传入数组引用有效。持缓存锁时不调用 JVM。没有借出的缓存副本时，Release 跳过缓存锁。跨线程传递副本时，调用方须同步指针的交接。

存在 pending exception 时，回写阶段保存并恢复原异常对象。shutdown 在 Host helper 静止后释放动态分配的空闲容量；未归还的活跃副本保留并输出诊断，不能强行释放后留下悬空指针。正常退出要求 `active=0 retained_bytes=0`。

## 宿主使用与验证

宿主通过 `gw_host_bridge_config.flags` 指定策略。测试应用的 `--array-copy-cache auto|on|off` 只是测试配置入口；产品运行时不读取这些测试标记。

严格语义夹具位于本项目 `tests/native/array_copy_checks.c` 和 `tests/java/benchmark/PayloadModule.java`，由 jvm-jni 的真实 VM 宿主组合运行。覆盖八类型、COMMIT 持有期、释放模式、异常身份、GC、并发租借、跨线程释放和容量回退。运行方法见 [集成测试手册](../../../jvm-jni/tests/README.md)。

缓存减少重复分配和触页，不消除实际内容复制。阈值是当前实现策略，不保证所有 JVM 或负载同样受益。收益验证必须固定 JRE、APK、缓存状态和工作负载，分别检查延迟、缺页、保留容量及完整保存退出；微基准百分比不能直接换算为模组或游戏收益。

从工作区根目录运行 `python3 android-jni/tests/array_cache.py`，将 ReleaseSafe
Zig 缓冲池与 ASan/UBSan 的模拟 JNI 夹具链接。测试覆盖 COMMIT 生命周期、
异常、槽位与字节预算、跨线程归还，以及仍有借用时的清理。
`tests/native/allocator_pages.c` 是独立的 Android 退页诊断。它临时切换本进程
的 `M_DECAY_TIME`，对照反复分配和保留缓冲区，并用 `mincore` 观察物理页驻留。
该诊断只用于测试进程。

## 机制源码

Android 13 Scudo 的 [`MapAllocatorCache::store`](https://android.googlesource.com/platform/external/scudo/+/8e2d762272cd7bed1362cbe22016d1d9754d74f8/standalone/secondary.h) 在立即回收模式下可以归还物理页并保留虚拟映射；不符合缓存条件的分配则解除映射。[`M_DECAY_TIME` 的实现](https://android.googlesource.com/platform/external/scudo/+/8e2d762272cd7bed1362cbe22016d1d9754d74f8/standalone/wrappers_c.inc) 选择允许范围内的释放间隔。这些源码说明可能发生的机制，不能据此假定所有 Android 厂商、进程或数组大小都采用相同策略。

[OpenJDK 17 的 JNI Elements 实现](https://github.com/openjdk/jdk17u/blob/jdk-17.0.14-ga/src/hotspot/share/prims/jni.cpp#L2235) 为基本类型数组分配并填充副本，最终释放时归还分配。缓存通过保留活跃分配减少重复触页；不能把虚拟地址复用视为物理页仍然驻留，也不能把微基准中的全部数组耗时算作桥接调度开销。
