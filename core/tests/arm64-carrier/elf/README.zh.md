# ARM64 发布 ELF 的 TLS 和信号审计

基线为 `e66e189` 的构建目录。样本包含 4 个通用 JNI JAR 和 2 个实际 Minecraft 模组。按 JAR 内部路径只取 GNU/Linux AArch64 ELF，排除 Android、musl 和其他架构的副本。Distant Horizons 的两个 Linux 库与 Simple Voice Chat 的三个编解码库都来自安装包本身。样本未覆盖所有模组、系统库和可选运行路径。[Distant Horizons 制品](https://modrinth.com/mod/distanthorizons/version/fAVxiMK6) · [Simple Voice Chat 制品](https://modrinth.com/mod/simple-voice-chat/version/rUNzlQt3) · [逐文件 SHA-256、DT_NEEDED、PT_TLS、导入与调用点](inventory.json)

## 实物观察

| GNU ARM64 制品 | 动态 TLS 重定位 | 读取 TP 的指令数 | 可用于划定 MVP 的证据 |
|---|---|---:|---|
| Guest libc 2.44 | 17 TPREL64 | 1494 | `pthread_self` 本身直接用 TP 减描述符大小。真实 libc 还含内部 TLS 与直接系统调用。 |
| Guest ld.so | 0 | 31 | 另有 2 条写 TP 指令。必须区分自有初始线程和借用的载体。 |
| Guest libstdc++.so.6 / libgcc_s.so.1 | 3 / 1 TLSDESC | 5 / 2 | 引入 C++ 运行时也引入 pthread key、终止与展开路径。 |
| JVM SDK 的 Guest service / C++ 兼容性测试的 service | 0 / 0 | 16 / 43 | 两个 ELF 的 SHA-256 不同。SDK PIE 中 `gw_domain_guest_active` 在 0x49e0 读取 TP，随后用链接成常量的偏移访问线程状态。 |
| LZ4 1.8.0 / Zstd JNI 1.5.7-6 | 0 / 0 | 0 / 0 | Zstd 导入 `pthread_create`。LZ4 的 `XXH64` 路径已经过真机信号打断检查。 |
| Snappy 1.1.10.12 | 1 TLSDESC | 2 | C++ 的 `__cxa_get_globals_fast` 在 0x1c914 间接调用 descriptor，在 0x1c918 读 TP，随后相加。这条访问已经过真机比对。 |
| RocksDB JNI 10.2.1 | 14 TLSDESC | 409 | 导入 `signal/kill/raise`。实际 DB 操作的观测见下节。 |
| Distant Horizons 2.0.1-a 的 LZ4 / sqlite-jdbc 3.43.0.0 | 0 / 0 | 0 / 0 | 所载 LZ4 与上列 Maven 制品的 ELF 字节完全一致。SQLite 导入 `pthread_create`，导出实际 JNI open、step、close 等入口。 |
| Simple Voice Chat 2.5.10 的 lame4j / opus4j / rnnoise4j | 4 / 4 / 7 TLSDESC | 5 / 5 / 8 | 三者导入 pthread key、`syscall`、`abort`，未导入所筛选的公开信号注册入口。 |

TP 指令数按整份 ELF 的反汇编统计，表示代码位置数，同一符号可服务多次访问。PT_TLS 只描述本模块定义的 TLS 数据，访问其他模块的 TLS 也要审计。已经链接的 LE immediate、隐藏函数、静态并入的库、`syscall`、间接调用和运行时生成的代码都限制负面推断。源码中现成的 Guest `current`、跳转记录等线程变量也属于迁移范围。[模块地址检查与源码](../README.md) · [domain_service.c](../../../../android-jni/src/guest/domain_service.c) · [domain_jump.c](../../../../android-jni/src/guest/domain_jump.c)

## 真实信号需求与控制实验

RocksDB 的 `rocksdb::port::InstallStackTraceHandler()` 在此发布 ELF 偏移 0x6f1ebc、0x6f1ec8、0x6f1ed4、0x6f1ee0 调用 `signal`，参数依次为 **SIGILL、SIGSEGV、SIGBUS、SIGABRT**。另有 `port::Crash` 调用 `kill`，崩溃报告路径会重设并重新触发信号。整份反汇编扫描未发现直接分支到这个 installer 或其 PLT，同一 ELF 的导出、间接调用和外部调用仍然可能进入它。[上游 v10.2.1 的注册逻辑](https://github.com/facebook/rocksdb/blob/v10.2.1/port/stack_trace.cc#L372) · [制品调用点](inventory.json)

用 GNU/Linux AArch64 用户态 QEMU 的 guest syscall trace 对发布的 RocksDB DSO 做了独立实验，使用其公开 C ABI。按阶段记录如下，各次调用均返回成功。

| 阶段 | 观察到的 `rt_sigaction` |
|---|---|
| `dlopen(RTLD_NOW)`、解析符号 | 0 |
| 创建 DB，put，get 并校验字节，关闭 DB | 仅设置内核 33 一次，同时观察到线程建立与掩码切换 |
| `dlclose` | 0 |
| 同一进程的观测正对照 | 成功设置 SIGUSR1 一次 |

GNU/Linux 宿主 glibc 的首次多线程初始化会设置 SIGSETXID，33 与这个路径一致。Android 项目重映射后的 NPTL 另有保留号。在这次 DB 工作负载中，四个诊断信号都没有注册。此结论仅涵盖列出的 C API、普通 GNU glibc 和 QEMU guest syscall 观察窗口，JNI 初始化、诊断、后续选项和实际 Android 调用仍须另测。其他所列模组 DSO 的公开符号扫描也未给出必须保留 Guest fault handler 的证据。`abort` 能在失败路径触发 SIGABRT，拥有其 handler 是另一种能力。[测试源码](rockswalk.c) ·  · [项目 NPTL 映射](../../../scripts/private_signals.py)

## TLS 模型与链接阶段

使用 GCC 14.2.1、GNU binutils 2.44 生成 AArch64 对象和最终 ELF。构建脚本对最终动态重定位断言，并保存 `address()` 的完整反汇编。TLSDESC 是表达动态访问的一种方言。本工具链的传统方言参数写作 `-mtls-dialect=trad`。[重现实验](models.py) ·  · [Arm AAELF64 2025Q1](https://github.com/ARM-software/abi-aa/blob/2025Q1/aaelf64/aaelf64.rst) · [Bionic ELF TLS 设计](https://android.googlesource.com/platform/bionic/+/HEAD/docs/elf-tls.md)

| 实验 | 最终观察 | Shadow TLS 所需入口 |
|---|---|---|
| 传统 GD | DSO 有 DTPMOD64、DTPREL64，调用 `__tls_get_addr` | 该函数须使用 Guest 的 DTV、generation 和模块生命周期。 |
| 传统 LD | 显式 LD 汇编只有模块 DTPMOD64，调用 `__tls_get_addr` 并加本模块常量。C 样例指定 local-dynamic 后 GCC 仍发出 GD。 | 同一个 DTV 入口可服务 LD。不能按编译选项推断成品指令。 |
| TLSDESC | DSO 的 GOT 包含 resolver 与参数。返回值加硬件 TP，得到最终地址。 | 静态分配和动态分配的 resolver 均须支持载体，后者还要实际维护 DTV。 |
| IE | GOT 有 TPREL64，直接将槽里的固定 offset 加 TP。 | 共享的一个 GOT 槽不能表示两个任意载体各自不同的物理 TP 到 Guest TLS 的差值。 |
| LE | 可执行文件直接将固定偏移加 TP，最终 ELF 没有相应动态重定位。 | 没有可介入的 resolver。需控制源码或布局，或将该制品留在已有兼容执行路径。 |

同一个 TLSDESC 输入对象用 `-pie` 链接时，变量定义在可执行文件中，最终为 LE；变量定义在共享库中，则为 IE。后者只有 TPREL64，前者连这条记录都没有。可控的 Guest service 可将宿主交借过程中使用的线程状态放在显式上下文，并在 CI 检查最终 ELF。对不可重编译的模组，按准确制品和所需入口验证，保留现有后端处理证据不足的路径。链接器参数需要用最终指令验证；仅修改 `__tls_get_addr` 或某个 TLSDESC resolver 都无法覆盖上述 relaxation。[可执行的 LD 样例](local-dynamic.S) · [GNU glibc 的 AArch64 resolver 源码](https://sourceware.org/git/?p=glibc.git;a=blob;f=sysdeps/aarch64/dl-tlsdesc.S)

## 复现

从仓库根目录运行，指定匹配的已构建 GNU 运行库、带 C++ 制品的 SDK 目录和下载的固定版本 mod JAR。若省略 `--mod` 则只扫描 SDK 和 Maven 样本。脚本从 JAR 解出原始 ELF，不执行其构造器。最后一条命令才在一次性 GNU/Linux QEMU 进程创建临时 DB。

```bash
d=core/tests/arm64-carrier/elf
work=core/build/shadow-tls-elf-inspect
mkdir -p "$work"
python3 "$d/models.py" > "$work/models.json"
python3 "$d/inventory.py" --runtime "$GNU_RUNTIME" --compat "$GNU_CPP_COMPAT" \
  --mod "$DH_JAR" --mod "$VOICECHAT_JAR" --work "$work" > "$work/inventory.json"
python3 "$d/rocks_trace.py" "$work/rocksdbjni-10.2.1--librocksdbjni-linux-aarch64.so" \
  --raw "$work/rocks.trace" > "$work/rocks-trace.json"
```
