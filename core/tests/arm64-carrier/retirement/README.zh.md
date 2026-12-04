# 受限载体的回收和析构

`--advanced-carriers` 使用一个 GNU owner、两个可复用的影子 TLS 槽。Host 的 `pthread_self`、Host TLS 及 Host key 由 Host libc 管理。GNU 的用户栈/TCB 由 owner 分配，GNU loader 拥有匹配的 DTV 和动态 TLS 块。普通调用和受支持的 Guest 信号入口都必须取得同一个载体的使用权。该实现适用于 Host 可以等待终止的线程；仍在运行的 Java 线程即使已完成最后一次调用也要继续保留其资源。

## 入口和退出顺序

1. owner 调用原有的 `__gw_domain_alloc`、`__gw_trial_register(physical,token,tid)`，再通过 `__gw_trial_ticket(token)` 取单调递增的代号。所有权按 loader 初始 GNU 线程的实际 TP 和内核 TID 识别。引用使用 `(token,ticket)`；重复利用的 TCB 地址不能让旧代号重新有效。
2. 每个载体通过 `__gw_trial_enter(token,ticket)` 进入，平衡调用 `__gw_trial_leave`。嵌套普通调用与支持的信号 handler 都计数。每次新生命周期都须先登记再执行任何 Guest 代码，避免 Host libc 回收 TP 地址后误认前一个线程。模块和 Host 注册管理者必须防止绕开入口的原生回调。
3. 持装载读锁，关闭新的调用源，在载体的正常 Host 调用边界执行 `__gw_trial_finish(token,ticket)`。有活动引用返回 `EBUSY`；只有计数为零才能原子关门。支持的析构代码在**原载体**上运行，TP 保持 Host 值，TLS 和模块映像均可访问。在析构中尝试再次 `enter` 或 `finish` 返回 `EBUSY`。`finish` 必须在载体函数正常返回之前调用，不能从异步信号、`pthread_exit`、线程取消或 Host 线程的退出钩子启动。同步故障等中断不构成完成确认，未返回的析构不能进入已完成状态。
4. Host 线程正常退出，再由 Host 协调者完成 `pthread_join`。owner 在排他访问下调用 `__gw_trial_reap(token,ticket)`；还检查内核对旧 TID 的 `tgkill(getpid(),tid,0)` 返回 `ESRCH`。已 finish 但仍存活的线程返回 `EBUSY`；若 TID 恰被复用，会保守延迟回收。确认后在 GNU owner 上走已有 `__gw_domain_free → __nptl_free_tcb → __nptl_deallocate_stack → _dl_deallocate_tls`，随后清空注册行，调用者才释放用户提供的栈映射。旧代号、重复回收返回 `ESRCH`。任意向其他线程泄漏 TLS 指针超出该边界。[生命周期主体](../../../src/runtime/borrowed/carrier-registry.inc) · [GNU 分配和释放入口](../../../src/runtime/adopt-nptl.inc)

`__gw_trial_finish` 的成功要求 Host 已封住无 gate 的入口以及跨模块长期借用。假如模块还能直接在未知线程接收内核 handler、回调能在 join 之外持有对象，或者 Host 根本无法证明谁会继续访问指针，这些 API 没有足够的信息替它证明静止。应保留映像/资源并拒绝回收。受控测试专门在 finish 前后投递 WINCH：第一次嵌套进入，内部 finish 返回忙；第二次仍在原线程收到，gate 拒绝执行 GNU 代码。该测试覆盖这个注册的回调契约，不涵盖 ART 所有 handler。

## 可运行的析构

- GNU C++ 编译器为两个真正的 `thread_local` 对象生成注册调用，原 GNU libstdc++ 将其转给 glibc 的 `__cxa_thread_atexit_impl`。owner 先通过 `__gw_trial_prepare_dso(module_dso_handle)` 预授权单个 DSO，在真实 link_map 上增加 `l_tls_dtor_count`。该 DSO 必须在 prepare 时持有有效装载引用，处于整个 fixture 的装载管理锁内。此项保证模块在所有已注册对象完成以前不会被 GNU loader 卸载。
- 在注册的载体上，glibc 的受限注册分支验证 DSO 标识和析构函数所属地址范围，为小记录使用匿名 mmap。finish 按后进先出执行并立即释放记录，支持在 C++ 析构阶段再登记受支持的析构。这里不会在 bionic TP 上调用普通 GNU malloc/free 或执行全套 `__libc_thread_freeres`。为一个记录单独做内存映射仅适合验证；没有提出性能收益。GNU 原生线程沿用 glibc 原实现。[注册与执行](../../../src/runtime/borrowed/tls-dtors.inc)
- GNU 的 `pthread_getspecific`、`pthread_setspecific` 与 `__nptl_deallocate_tsd` 通过真实 GNU 描述符访问 key 表。POSIX 析构保留 glibc 的清空、代号核对、迭代上限与回调顺序。基础变体只允许使用内嵌的前 32 个 key，其余有效 key 设置返回 `ENOTSUP`。启用 `--carrier-keys` 后，二级表由 GNU 分配器按需分配。C++ 析构先于 POSIX key 析构。POSIX 析构阶段临时登记新的 C++ 析构、来自未经授权 DSO 的析构，以及记录分配失败均使清理无法确认。载体和 DSO 租约保留，最终 reap 返回错误。编译器生成的注册代码可能忽略返回值，因此不能只依赖调用者检查注册失败。
- 所有载体回收后 owner 才能 `__gw_trial_release_dso()` 并对其持有的引用 `dlclose`。测试用 `RTLD_NOLOAD` 确认样本 DSO 已卸载。此子集不处理任意 GNU tcache、resolver、getrandom/vDSO、闭包中跨模块函数、任意 DSO 的 dlclose、从析构经长跳转退出或未注册的信号 handler。它还要求 Guest 析构以正常方式返回。GNU POSIX key 由受控的 owner 创建；其析构函数属于这个持续持有引用的 DSO，且在所有载体退出之前保持有效。POSIX key 表本身不会验证函数的模块归属。载体上的信号处理器只能执行异步信号安全的操作，不可借嵌套 `enter` 初始化 C++ `thread_local`、登记析构或更改 POSIX key。这些约束由接入方保证。需要这些语义的代码应继续使用既有兼容后端，或增加逐项的生命周期管理。

## 测试

在 Linux x86_64 主机上，从仓库根目录执行。`DOMAIN_RUNTIME` 指向已有的 ARM64 domain-runtime 目录，含 `build-root.txt` 和 `libm.so.6`。第一次构建为 `ADVANCED_GLIBC_BUILD` 指定一个新目录。QEMU 侧需要 AArch64 GNU C/C++ 交叉工具链、`qemu-aarch64` 和匹配的 GNU sysroot。Android 侧需要设置 `ANDROID_NDK_HOME`、将 `adb` 放入 PATH 并将 `SERIAL` 设为 ARM64 设备的 ADB 序列号。

```bash
trial=core/tests/arm64-carrier
d="$trial/retirement"
ADVANCED_GLIBC_BUILD=core/build/host-tp-advanced
python3 core/scripts/build-borrowed-runtime.py "$DOMAIN_RUNTIME" "$ADVANCED_GLIBC_BUILD" --advanced-carriers
"$d/build.sh" "$ADVANCED_GLIBC_BUILD" core/build/host-tp-life-gnu gnu
(cd core/build/host-tp-life-gnu && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host)
(cd core/build/host-tp-life-gnu && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host poison)
"$d/build.sh" "$ADVANCED_GLIBC_BUILD" core/build/host-tp-life-android
ANDROID_SERIAL="$SERIAL" "$d/device.sh" core/build/host-tp-life-android
```

两种 Host 独立编译，使用同一套 GNU guest。Android 脚本只删除本次创建的临时目录。正常用例检查 12 批、每批两个 Host 线程，每个载体执行两个 C++ 对象析构（各一次）、POSIX key 析构两轮、Host key 析构一次。每次还核对 Host TP、pthread、Host TLS、原线程掩码和备用栈。专门的 `poison` 进程尝试以未授权标识注册析构；注册明确失败，两个载体即使 join 后也不能 reap 或释放模块。该失败用例结束时由测试进程统一回收资源。[C++ 样本](module.cc) · [原线程和信号断言](host.c) · [GNU owner 与真实卸载断言](owner.c)

Linux AArch64 QEMU 实测在两个槽上先后完成 24 个载体，运行 48 个 C++ 析构、48 次 GNU key 析构和 24 次 Host key 析构。负例进程另外验证两个载体保留。原始记录包括运行时、模拟器和测试制品摘要。

## 二级 pthread key 表

`--carrier-keys` 启用 GNU 分配器的逻辑 TLS，允许借用的 bionic 载体使用 glibc 原生二级表。初次写入高编号 key 时，`pthread_setspecific` 从载体的 GNU arena 分配表，仍由 glibc 负责代号和生命周期。正常退出由 `__nptl_deallocate_tsd` 执行析构并释放二级表，之后才清理 GNU tcache 和 arena。[分配器实现](../../../scripts/borrowed_runtime/allocator.py) · [变体补丁](../../../scripts/borrowed_runtime/lifetime.py)

AArch64 QEMU 和 V2239A Android 13 的 bionic shell 测试各完成 24 条载体。每条都在两个独立二级块上设置、读取并清空数据，key 1023 的析构重新登记后执行第二轮。每个平台记录 48 次高编号 key 析构，正常退出后所有载体释放了 arena 并禁用 tcache。拒绝未授权 C++ 析构的负例仍保留两个载体和对应模块。旧分配器变体的 key 1023 对照在 QEMU 返回 `ENOTSUP`。这些测试覆盖同进程原生载体，模组整局和真正由 GNU 创建的线程仍需单独验证。

```bash
trial=core/tests/arm64-carrier
d="$trial/retirement"
python3 core/scripts/build-borrowed-runtime.py "$DOMAIN_RUNTIME" "$KEYS_VARIANT" --carrier-keys
"$d/build.sh" "$KEYS_VARIANT" core/build/host-tp-keys-qemu gnu
(cd core/build/host-tp-keys-qemu && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host keys)
(cd core/build/host-tp-keys-qemu && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host keys-poison)
"$d/build.sh" "$KEYS_VARIANT" core/build/host-tp-keys-android
ANDROID_SERIAL="$SERIAL" "$d/device.sh" core/build/host-tp-keys-android keys
```
