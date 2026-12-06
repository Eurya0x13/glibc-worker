# ARM64 载体上的 GNU strtol

`--carrier-libc` 验证普通 GNU DSO 在保留 Host 硬件线程指针时调用 `strtol@GLIBC_2.17` 和 `__isoc23_strtol@GLIBC_2.38`。测试期间 GNU 全局 locale 为默认的 `C`。载体在 `enter` 和 `leave` 之间运行，可以查询当前 locale，也可以选择 `LC_GLOBAL_LOCALE`。GNU owner 保留原有的 `uselocale` 切换能力。[补丁](../../../scripts/borrowed_runtime/locale.py) · [GNU DSO 测试入口](probe.c)

## 发生旁路的位置

本项目使用 glibc 2.44。`stdlib/strtol.c` 的普通和 C23 入口从 `_NL_CURRENT_LOCALE` 读取传给数值解析器的 `locale_t`。`locale/localeinfo.h` 将它定义为内部的 initial-exec TLS 变量 `__libc_tsd_LOCALE`，`locale/global-locale.c` 把这份变量初始化为 `&_nl_global_locale`。修补前，AArch64 产物从 GOT 取 GNU TLS 偏移，再用 `mrs tpidr_el0` 得到的物理 TP 加上该偏移并读取。bionic 线程在这个位置有自己的内存布局。早先的 `strtol_l` 样例通过实参提供 GNU locale，因而绕过了这个读取点。[固定源码版本及 SHA-256](../../../scripts/build-glibc.sh) · [之前的显式 locale 对照](../guest.c)

补丁在 `strtol.c` 内将该内部变量的 GNU TLS 偏移加到 `__gw_trial_tp()` 取得的逻辑 TP，然后读取真实的 TLS 单元。GNU owner 上的逻辑 TP 等于物理 TP。最终 GCC 14 AArch64 汇编仍可出现 `mrs`，其结果用于计算偏移。在本轮产物中，实际加载 locale 指针的地址为 `(physical + offset) + logical - physical`。解析器收到有效的 `locale_t` 后，从它读取字符分类数据。`stdlib/strtol_l.c` 的基数错误与溢出经既有的 `__set_errno` 和 `__errno_location` 写入 GNU errno。[最终 ELF 检查](verify_elf.py)

GNU 的 `locale/uselocale.c` 在更改线程 locale 时还要更新三个 ctype 缓存。已登记载体上的 `uselocale(NULL)` 和 `uselocale(LC_GLOBAL_LOCALE)` 返回 `LC_GLOBAL_LOCALE`，传入普通 locale 对象则返回空指针并设置 GNU `errno=ENOTSUP`。原生 owner 继续走原有的四个 TLS 写入。准入限于已验证的窄字符入口及默认全局 `C` 环境。载体上的 `setlocale`、直接读取 ctype 缓存的其他函数、第三方 DSO 自身的 IE/LE 指令及跨线程切换全局 locale 均需单独审计。

## 复现

从仓库根目录运行。需要 AArch64 GNU 交叉工具链、Android NDK 和 Python。GNU sysroot 须提供版本为 `GLIBC_2.38` 的 C23 入口。使用一个新目录构建实验版本，并按需指定一个已构建的 `--advanced-carriers` 对照版本。

```bash
f=core/tests/arm64-carrier
v=core/build/host-tp-locale-validation
s="$v/integration"
python3 core/scripts/build-borrowed-runtime.py --carrier-libc "$DOMAIN_RUNTIME" "$v"
"$f/carrier-lifecycle/build.sh" "$v" "$s"
python3 "$f/locale/verify_elf.py" "$v/obj/libc.so" "$s/first.so" \
  --before "$ADVANCED_CONTROL/obj/libc.so"
ANDROID_SERIAL="$SERIAL" "$f/carrier-lifecycle/device.sh" "$s"
```

省略 `--before` 可单独检查实验库。检查器按符号地址与大小定位共享实现，输出旧版与 C23 入口、`__uselocale`、`__errno_location` 的反汇编，以及数值解析器内的 errno 调用点。它还检查最终 DSO 的版本化导入。下列命令在同一目录中另建 GNU Host，用 QEMU 验证两个 GNU 运行时。

```bash
python3 core/scripts/build-bootstrap-plan.py "$s/bootstrap-plan-gnu" --target aarch64-linux-gnu
aarch64-linux-gnu-gcc -O2 -ffixed-x18 -DGW_CHECK_C_LOCALE -pthread \
  -Icore/src/bootstrap -Icore/include "$f/carrier-lifecycle/host.c" \
  core/src/bootstrap/loader_image.c core/src/bootstrap/clone.S \
  "$s/bootstrap-plan-gnu/bootstrap_plan.o" -o "$s/host-gnu"
(cd "$s" && qemu-aarch64 -L /usr/aarch64-linux-gnu ./host-gnu)
```

在 QEMU 实测中，两个槽先后服务 16 个 Host 载体，执行 32 次载体和 16 次 owner 验证。每次覆盖空白和符号、基数推断、旧版与 C23 二进制前缀的差异、无可解析数字、正负边界与溢出、非法基数、末尾指针以及 `errno` 保留或设置。外层另行核对 Host 的 TP、TLS 标记及 `errno`。本项没有测量性能。[Host 断言](../carrier-lifecycle/host.c) · [GNU owner 对照](../carrier-lifecycle/owner.c)
