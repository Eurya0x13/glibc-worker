# ARM64 GNU 载体兼容性回归

`--carrier-compat` 在已有二级 pthread key 和 GNU 分配器变体上增加线程、同步与 locale 支持。bionic 载体保留硬件 TP。GNU 创建的子线程由 NPTL 设置真正的 GNU TP，使用 GNU 线程描述符和退出协议。借用线程上的 `pthread_join` 等待 GNU 子线程。借用描述符由 Host 管理，GNU 不接受以其他借用描述符为目标的 join 或 detach。实验子线程屏蔽可屏蔽信号，拒绝显式指定子线程掩码的属性。GNU 取消、`SIGEV_THREAD` 和凭据变更继续由受限构建拒绝。异步信号语义和一般模组子线程的卸载协调需要独立验证。[线程补丁](../../../scripts/borrowed_runtime/threads.py)

互斥锁保留 glibc 的锁和 futex 实现，普通、递归和错误检查型私有 mutex 使用 GNU 描述符记录所有者。条件变量沿用原始 waiter 计数和锁重获，借用线程的等待走无 GNU cancellation 的 futex。读写锁的写入者 TID 使用逻辑 GNU 描述符。robust mutex、PI 和跨进程同步超出本次验收。[同步补丁](../../../scripts/borrowed_runtime/mutex.py)

`uselocale` 将 GNU locale 及三个 ctype 缓存写入同一逻辑 TLS。用例安装 C.utf8 locale，核对 `nl_langinfo(CODESET)`、`MB_CUR_MAX`、ctype 缓存和多字节字符转换，并恢复 C locale。另测 2 MiB calloc、扩容至 4 MiB、4096 字节对齐的分配，以及 C++ 异常在 GNU DSO 内展开、析构和捕获。测试结束后在 Host 原载体核对线程指针、pthread key、掩码和备用栈。[GNU 用例](workload.c) · [生命周期夹具](../retirement/module.cc)

## 原版库测试

每项从新进程启动。GNU owner 在同一地址空间加载 GNU loader 和原始制品。GNU 工作结束后，bionic Host 验证自己的 TLS 并退出。Zstd 和 Snappy 的 buffer 用例用 C 夹具提供 JNI 地址和容量回调。SQLite 验证 `dlopen` 与 JNI 符号存在。原版 Distant Horizons 的 LZ4 流式组另外在保留 bionic TP 的载体上运行。

Snappy 的 257 字节直接缓冲区可在拥有 GNU TP 的线程上完成压缩和解压。该原版制品在 AArch64 对照中会改写 Android 保留的 x18，因而 JNI 夹具把四个数组和直接缓冲区压缩、解压入口交给同进程 GNU owner，Java 侧在 HotSpot 调用线程处理复制和异常。另在该 owner 上验证了固定 IE/LE TLS，第三方二进制仍需按实际 ABI 接入。[寄存器对照](../../embedded-jni/x18-check/README.md) ·

## 复现

从仓库根目录执行。需要已构建的 ARM64 domain runtime、GNU AArch64 交叉工具链、QEMU、Android NDK 和 JDK。`GW_C_UTF8_LOCALE` 可指向包含 `LC_CTYPE` 等文件的 GNU C.utf8 数据目录。默认目录为 `/usr/lib/locale/C.utf8`。从固定 JAR 提取原版 `libsqlitejdbc.so` 和 `libzstd-jni-1.5.7-6.so`，传入验证器。

```bash
f=core/tests/arm64-carrier
variant=core/build/host-tp-compat
python3 core/scripts/build-borrowed-runtime.py --carrier-compat "$DOMAIN_RUNTIME" "$variant"
"$f/retirement/build.sh" "$variant" core/build/compat-qemu gnu
(cd core/build/compat-qemu && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host compat)
"$f/retirement/build.sh" "$variant" core/build/compat-android
ANDROID_SERIAL="$SERIAL" "$f/retirement/device.sh" core/build/compat-android compat
python3 core/tests/native-catalog/catalog.py --variant "$variant" \
  --baseline "$DOMAIN_RUNTIME" --sqlite "$SQLITE_ELF" --zstd "$ZSTD_ELF" \
  --out core/build/compat-catalog --serial "$SERIAL"
```

这里的命令复现 GNU 原生和 bionic shell 的同进程对照。上面的内嵌 HotSpot 验收另含独立 Android 应用中的真机验证。
