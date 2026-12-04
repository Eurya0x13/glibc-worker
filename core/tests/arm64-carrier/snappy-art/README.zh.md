# Snappy 从 GNU DSO 回调 ART

首轮直接从 GNU owner 查找 JNI 符号。在 Android ARM64 真机的独立应用中，原版 snappy-java 1.1.10.12 解压截断块时回调 Java，同一条 Java 线程捕获了 `java.io.IOException`，随后成功解压下一块。两次运行都完成了四次线程状态检查、JNI 注销和 GNU 载体回收。 | 顺序 | 输入和验收条件 |
| --- | --- |
| 1 | 有效的 Snappy 块解出七个 `a`。逐字节核对输出和缓冲区两端的哨兵。 |
| 2 | 去掉最后一个字节，完整性验证返回 false。用同一输入调用 `rawUncompress`，捕获的异常类必须恰为 `java.io.IOException`，消息为 `FAILED_TO_UNCOMPRESS(5)`。异常栈须同时包含原生 `rawUncompress` 和发行版 Java 类中的 `SnappyNative.throw_error`。 |
| 3 | 捕获后在同一线程把输入的 literal 改为 `b`。重复使用原输出缓冲区，核对七个 `b` 和两个哨兵。 |

两套运行环境执行同一份 Java 断言。桌面 HotSpot 在 `-Xcheck:jni` 下加载发行 JAR 中的 x86_64 DSO。ARM64 APK 使用 D8 转换同一 JAR 的 `SnappyNative`、`SnappyApi` 和 `SnappyErrorCode`。GNU 线程通过自己的动态链接器加载发行版 AArch64 DSO，并按该库的 TLS 模块编号为 Java 载体准备 GNU 线程状态。Host 使用 ART 的 `RegisterNatives` 绑定三个原生地址重载。JAR 自动提取 DSO、选择库路径和调用 `System.load` 的流程不在本用例的覆盖范围内。传入 Snappy 的参数为原生地址，Java 堆数组及以 ByteBuffer 为参数的重载仍待测。[Java 断言](Payload.java) ·  · [GNU 装载和回收](../../embedded-jni/owner.c)

四个检查点覆盖首次调用前、截断解压前、异常捕获后以及再次解压后。每次都核对 bionic 线程指针、线程 ID、`pthread_self()`、`JNIEnv` 和 Host TLS 标记，同时验证 GNU 的逻辑线程身份、`errno` 地址及其保存值。载体依次执行 `leave` 和 `finish`；协调线程等待它退出后注销原生方法，GNU 线程回收载体，再回收一次必须得到 `ESRCH`。最后释放为载体准备的栈并调用 `dlclose`。GNU 启动线程及其装载器映射随此次 instrumentation 进程退出。[Host 检查点](host.c) · [Java 线程生命周期](Runner.java)

## 通过公开 C SDK 装载

当前夹具将已安装的 ARM64 SDK 共享库 `libgw_dlopen.so` 打包进 APK。Host 通过 `gw_dlopen_query(GW_DLOPEN_ABI_V1, …)` 取得接口，向 `open` 传入 `GW_OPEN_AUTO` 和未修改的 Snappy DSO。其 ELF 直接依赖 `libc.so.6` 和 `libm.so.6`，预期分流到 Guest。Host 通过 `find` 分别查找三个 JNI 导出，GNU owner 在自己的线程执行 `dlopen`、`dlsym`，并按设备号和 inode 验证每个地址都属于指定的 Snappy 映像。额外查找不存在的导出须返回 `GW_NOT_FOUND`。[C SDK 接入](sdk.c) · [GNU owner](../../embedded-jni/owner.c)

ART 载体在注册 JNI 方法前取得模块执行作用域，执行期间一直保留 bionic 的硬件线程指针。最后一次调用返回后在原载体完成 `leave`、`finish` 和作用域释放。协调线程在 Java `join` 和成功 `UnregisterNatives` 后经 C SDK 关闭句柄，再检查按旧句柄查找返回 `GW_E_HANDLE`。未能确认注销或回收时，测试保留资源并隔离后端。正常关闭后用 `RTLD_NOLOAD` 查询 GNU loader 中的驻留状态，并平衡释放查询取得的引用。原版 DSO 含 `STB_GNU_UNIQUE` 符号，单凭这些符号无法确定具体是哪项引用延长了映像寿命。[Host 生命周期](host.c)

同一签名 APK 在 Android ARM64 真机安装、运行和清理两轮。两轮都记录 `auto=guest found=3 stale=1 resident=1`，原 Java 异常回调、再次解压和四次 TLS 检查均通过。JNI 方法已注销，载体已回收，公开 SDK 句柄已失效；原生 `dlclose` 成功后，GNU loader 的 `RTLD_NOLOAD` 仍能取得该 DSO。正式 APK 与首轮直接查找对照使用字节相同的 GNU loader、libc、libm 和 Snappy 映像。重新编译当前源码所得 SDK 共享库与 APK 中的共享库也逐字节一致。 ·  ·  ·  ·

另一次运行选取了不同构建 ID 的 GNU loader 和 libc，单独保存供比对。正式两轮结论只对应上面的制品摘要。

## 复现

从仓库根目录执行。需要 Linux x86_64 工作机、JDK、AArch64 GNU 交叉工具链、Android SDK 平台 36、Build Tools 36.0.0、NDK，以及已构建的 ARM64 `--carrier-libc` 变体。设置 `JAVA_HOME`、`ANDROID_HOME` 和 `ANDROID_NDK_HOME`。`GW_DLOPEN_PREFIX` 可指定目标架构 SDK 的 CMake 安装前缀，默认取本仓库的 `bionic-dlopen/build/arm64-v8a/install`。复核原制品时，GNU loader、libc、libm 和 Snappy DSO 的摘要应与对应结果文件一致。

```bash
f=core/tests/arm64-carrier/snappy-art
out=core/build/host-tp-snappy-art-sdk-release
"$f/build.sh" "$VARIANT" jvm-jni/vendor/snappy-java-1.1.10.12.jar "$out"
ANDROID_SERIAL="$SERIAL" "$f/run.sh" "$out"
```

构建阶段核对 JAR 和两种架构的原版 DSO 摘要，运行桌面对照，并签名、验证 APK。设备脚本要求包名 `dev.glibcworker.snappy` 当前空闲，安装后核实唯一的 `base.apk` 与本地 APK 摘要相同，再启动 instrumentation。退出时再次校验摘要并卸载本次安装。原始 instrumentation 输出写入 `device.log`，安装和清理结果另存于 `device-ownership.log`。[构建脚本](build.sh) · [设备脚本](run.sh)
