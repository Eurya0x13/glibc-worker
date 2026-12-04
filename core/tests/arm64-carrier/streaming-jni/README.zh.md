# Distant Horizons 原版 XXH64 流式状态

测试使用 Distant Horizons 2.0.1-a（MC 1.20.1）随包分发的 ARM64 `liblz4-java.so`，SHA-256 为 `25f2e16f54b0232d281fc882ba88c3fb6a4d4ae80c9df35d3c3e19457be8b7cc`。反汇编可见，JNI 流式初始化入口调用 `XXH64_createState`，后者跳到 `malloc(88)`。释放经 `XXH64_freeState` 进入 GNU `free`。本用例直接调用原版 ELF 的 C 导出，在同一制品中把流式结果与原有一次性 `XXH64` 对照。[原始 ELF 清单](../elf/inventory.json) · [消费者测试](module.c)

## 归因对照

| GNU 运行环境及负载 | AArch64 QEMU 结果 |
| --- | --- |
| 已通过普通 mutex / locale 的变体，GNU owner 完整流式，两条载体仅做一次性哈希 | 通过 8 波 × 2 版本 |
| 同一变体，两条载体也创建、更新并释放流式状态 | 第一次进入 GNU `malloc` 时收到 SIGSEGV |
| `--carrier-allocator`，相同的纯哈希载体对照 | 16 个载体的缓存均从初始态直接进入退役态 |
| `--carrier-allocator`，相同的流式负载 | 32 次载体调用，384 个 88 字节状态完成分段计算与释放，16 个载体均清空缓存并脱离 arena |

为在 GDB 中停住首个故障，另一次诊断只让载体 0 执行流式负载。旧 GNU libc 的 `__libc_malloc+0x4c`（ELF 地址 `0x978d8`）试图读取 tcache 中的 bin。分配参数是 88，来自该模组 DSO。该机码先读硬件 TP，再以 GNU TLS 偏移 `0x30` 取 tcache。在该 QEMU Host 的这次执行中，那个槽里的内容是 Host 的 errno 标记 700，因此 GNU malloc 把 700 当成缓存指针。设备的 bionic TLS 布局另行验证，仅在 QEMU 运行了旧版故障负例。

ARM64 真机 V2239A（Android 13）也通过最终变体的两组对照。流式组的 16 个载体各自回收，与相同制品的 QEMU 结果一致。 ·

首个流式状态的构造另有一组 errno 对照。每次调用前都将 GNU errno 写成 197，然后从同一 TLS 单元读取构造成功后的值。在这台 Android 真机上，两条载体各自首次创建状态时读到 22（EINVAL），后续各 15 次创建均读到 197。GNU owner 的 16 次创建也均读到 197。每次 free 前单独写入 921，释放后校验该值。用例以状态指针和摘要判断分配结果，单独测量 errno 跨域隔离。

## 修改与回收

变体让 glibc 2.44 `malloc/arena.c` 的 `thread_arena` 和 `malloc/malloc.c` 的 `tcache` 按原 GNU TLS 偏移定位到注册的逻辑 TCB。原 GNU owner 保留其硬件 TP 和自己的 allocator 状态。保留原版缓存、arena 及锁实现。两个会在回收映射时保存 errno 的位置通过对应的 GNU errno 入口读取。[变体补丁](../../../scripts/borrowed_runtime/allocator.py)

`finish` 等到已登记的 Guest 调用退出，然后依次运行已允许的 TLS 和 pthread key 析构；之后执行 glibc 自带的 `__malloc_arena_thread_freeres`，由它释放缓存条目和缓存结构、减少 arena 的线程引用。已有隔离规则仍要求保留出现析构错误的载体。成功路径在发布 `LIFE_FINISHED` 前检查清理结果。此时物理 TP 到逻辑 TCB 的映射仍然有效，直到 bionic 线程退出、Host join 且 GNU owner 完成 reap 才解除。

测试在初始化后、每次载体调用前后及 `finish` 返回后读取真实缓存和 arena 字段。流式组预期 `0 → 3 → 4`，其中 3 表示缓存活动且已关联 arena，4 表示缓存已禁用且 arena 为空。下一波复用两个登记槽必须从 0 起步。无注册的 Host 线程和普通 GNU owner 调用该测试观察器均得到 `-EPERM`。每个模组调用同时保留 12 个状态，逆序完成并释放，单独检查每次 `freeState` 保留 errno。

## 复现

设置 `ANDROID_NDK_HOME`，并准备上一轮的 `DOMAIN_RUNTIME` 及上述 SHA-256 的 `DH_LZ4_ELF`。从仓库根目录运行。

```bash
f=core/tests/arm64-carrier
python3 core/scripts/build-borrowed-runtime.py --carrier-allocator "$DOMAIN_RUNTIME" "$VARIANT"
"$f/streaming-jni/build.sh" "$VARIANT" "$DH_LZ4_ELF" "$OUT"
"$f/streaming-jni/run.sh" qemu "$OUT" control
"$f/streaming-jni/run.sh" qemu "$OUT" carrier
ANDROID_SERIAL="$SERIAL" "$f/streaming-jni/run.sh" device "$OUT" control
ANDROID_SERIAL="$SERIAL" "$f/streaming-jni/run.sh" device "$OUT" carrier
```

QEMU 使用独立的 GNU Host 与被测 GNU loader，Android 使用两条真实 bionic pthread。真机脚本只在提供带 allocator 检查符号的 libc 时运行流式载体组。载体执行前持有已有准入门闩，使用同一 Guest allocator 创建、消费并释放指针。该实验覆盖指定 ELF 的这条纯 C 调用链。完整模组的 Java 初始化、JNI 数组回调、任意大小或过对齐的分配、C++ allocator、跨域释放、fork 及信号处理器中的分配仍在此范围之外。正式准入表继续保持原有范围。
