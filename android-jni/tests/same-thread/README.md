# Production JNI paths with same-thread domain switching

本夹具在真实 HotSpot 上运行同线程 Guest JNI。正式启动接口见 [JNI runtime 接入](../../docs/zh/RUNTIME.md)。

## 接入边界

同步调用使用调用者的内核线程，在两侧独立的栈和 TLS 之间切换。

[默认后端回归证据](../results/same-thread/default-backend/README.md) 覆盖缺省、显式选择、非法选择与 ART/HotSpot 同进程装卸载。

- 复用 `full_host_start`、`full_guest_start`、Host controller、公开 loader API，以及真实的 `JNI_OnLoad`、`RegisterNatives`、`JNI_OnUnload` 和关闭流程。
- 复用生产生成的 JNI 表、参数封送、引用/ID 存储、Zig 绑定存储和 libffi 跳板。没有用测试专用 JNI 函数表代替生产桥。
- `command.c` / `rpc.c` 的可选 hook 改变请求发布后的等待方式；`full_host.c` / `guest_loader.c` 的 hook 在同线程模式跳过无需发送的对端通知。未定义 `GW_DOMAIN_JNI` 时保持原有路径。
- Host 进入 Guest 时换栈和 TLS。Guest JNI 回调先切回原 Host 栈/TLS，再调用该载体所属的真实 `JNIEnv`。嵌套 native 调用仍使用生产深度槽和 dispatcher。
- `fh_context` 在真实首次 native 调用时申请上下文；同线程扩展在此分配栈/TCB，使用原 pthread-key 析构路径回收。Java 创建的线程不再由夹具预绑定槽位。上下文和重入沿用生产分块扩容；信号登记也改为稳定分页存储，可复用记录。
- Guest 自建 pthread 通过附着 helper 回调 Java，支持再次进入 native。补丁 glibc 在 NPTL 线程入口和出口登记 Guest TLS。
- 部分初始化失败会撤销信号登记、释放栈并归还上下文；注入 TCB 分配失败后，在同一个 Java 线程重试成功。Guest pthread 信号登记本身若因缺内存失败则终止隔离进程，不能放行未登记的 Guest 线程。

此夹具直接构建 JNI 桥源文件并使用自己的启动参数。已安装包的后端选择和生命周期由
独立的 [SDK 消费者测试](../../docs/zh/SDK_TESTS.md) 验证。

## 兼容性断言

runner 检查缺省、显式同线程和已退役后端的拒绝路径，再通过 CheckJNI 验证单线程与八线程调用。入口覆盖包括正常操作和明确拒绝的 JNI 操作。

| 切面 | 断言 |
| --- | --- |
| 装载生命周期 | loader open/close 成功，OnLoad 注册 native 方法，OnUnload 恰好回调一次，除预期注入错误外无桥错误，VM 销毁及信号恢复成功 |
| 标量及回调 | 逐值校验，Guest 调用 Java 后正确返回 |
| 重入 | Java → Guest → Java → Guest，32 层重入，并校验 Java ThreadLocal |
| 引用 | local/global/weak、局部帧和对象身份保持 |
| 字符串 | modified UTF-8 往返，包括中文、NUL 和代理对 |
| 数组 | 128 B / 64 KiB 元素访问、释放及求和校验 |
| 异常 | Guest ThrowNew，Java 捕获正确类型和消息，随后继续调用 |
| VM 代理 | GetJavaVM/GetEnv、版本拒绝；32 个 Guest pthread，普通/daemon 附着、回调重入、detach 和 EDETACHED |
| 线程生命周期 | 三轮各 32 个同时存活的 Java 上下文、TLS 初值和复用、共享 monitor 合计 960 次更新；创建/回收计数一致 |
| 失败恢复 | TCB 分配故障注入返回 OutOfMemoryError；同线程再次调用成功，无半初始化上下文残留 |
| VM 协作 | native 阻塞期间 20 轮栈采样/GC；JFR 开始、采样、结束成功，VM SR 信号转发计数非零 |

装载仍通过显式生命周期测试。没有测试这套后端的 ClassLoader GC 自动卸载、所有 JRE 制品或真实模组。本目录基础矩阵通过公开 loader API 发起。私有 `System.load` 钩子的独立接入、ClassLoader 自动卸载及晚加载信号反例见 [JVM 装载集成](../../../jvm-jni/docs/zh/SYSTEM_LOAD.md)。

信号合同继承 [HotSpot 夹具](../../../jvm-jni/tests/same-thread/README.md)：Host 保留 VM 必需信号，Guest 冲突注册/查询返回 `EBUSY`。每次 Host 注册生成独立的只读可执行入口，绑定该代处理器；并发替换不再把旧内核掩码和新处理器混用，SA_RESETHAND 也只重置自身代次。独立信号合同测试覆盖 1,000 次并发替换，并暂停在内核已重置 SA_RESETHAND、路由尚未执行的窗口，验证查询、替换返回的旧处理器及延迟到达的旧代次不会覆盖新注册。

JFR 提供真实 VM 采样负载；[OpenJDK 的 Java 采样路径使用 SuspendedThreadTask，native 采样则有独立路径](https://github.com/openjdk/jdk17u/blob/master/src/hotspot/share/jfr/periodic/sampling/jfrThreadSampler.cpp)。本测试断言实际 SIGUSR2 转发和 VM 正常完成，不把非零计数解释成每次中断都发生在 Guest TLS 下。独立 HotSpot 夹具另外覆盖 JIT 同步故障恢复和线程析构；这些压力流量均不加入性能计时。

本基础夹具覆盖首版的信号保留策略。当前安装 SDK 的独立 Guest 投递、在线回收及跨域恢复契约见
[core 信号与域切换](../../../core/docs/zh/DOMAINS.md) 和
[SDK 测试](../../docs/zh/SDK_TESTS.md)。

## 构建和运行

从仓库根目录运行。先按 [core 测试说明](../../../core/tests/same-thread/README.md) 构建带收养和信号所有权补丁的 runtime，并准备两种 libc 对应的 libffi、Zig 工具链及指定 Android JRE 17 制品。

```sh
# 桌面 x86_64：Host 与 Guest 是两套 glibc，不能替代 bionic 验证。
python3 android-jni/tests/same-thread/build.py \
  --abi x86_64 --ndk "$ANDROID_NDK" --jdk "$JDK17" \
  --runtime "$DOMAIN_RUNTIME_X86_64"
python3 android-jni/tests/same-thread/run.py \
  --build android-jni/build/tests/same-thread/x86_64 --jdk "$JDK17"

# 真机 ARM64：bionic Host + Android HotSpot + glibc Guest。
python3 android-jni/tests/same-thread/build.py \
  --abi arm64-v8a --ndk "$ANDROID_NDK" --jdk "$JDK17" \
  --runtime "$DOMAIN_RUNTIME_ARM64"
python3 android-jni/tests/same-thread/run.py \
  --build android-jni/build/tests/same-thread/arm64-v8a \
  --jdk "$JDK17" --serial "$ANDROID_SERIAL" --runs 10 --threads 1
python3 android-jni/tests/same-thread/run.py \
  --build android-jni/build/tests/same-thread/arm64-v8a \
  --jdk "$JDK17" --serial "$ANDROID_SERIAL" --runs 10 --threads 8
```

Android 构建核对 `jvm-jni/build/tests/android/assets/android-jre/jre-artifact.json`、对应 `jniLibs/arm64-v8a` 和 `jvm-jni/build/native/jre-layout.h` 的制品绑定。共享的 `vm-start.c` 只负责实验 VM 启动，不引入版本自动装载。

应用权限验证：

```sh
python3 jvm-jni/tests/same-thread/android.py --jni-domain \
  --native android-jni/build/tests/same-thread/arm64-v8a \
  --runtime "$DOMAIN_RUNTIME_ARM64" \
  --jre-assets jvm-jni/build/tests/android/assets/android-jre \
  --jre-libs jvm-jni/build/tests/android/jniLibs/arm64-v8a \
  --gradle "$GRADLE" --sdk "$ANDROID_HOME" --serial "$ANDROID_SERIAL"
```

执行子进程复用 `jre_exec_compat.c` 在 VM 启动前关闭不兼容旧 Android HotSpot 的堆指针标记；该设置不进入 ART 或 Guest。仅设置 APK manifest 不能覆盖 exec 后的进程。

APK `dev.glibc.worker.domains.bootstrap` 通过 linker64 启动应用 UID 下的子进程。子进程同时承载 bionic、HotSpot 与 glibc。

## 测量

`--runs` 指定同线程测量次数，各轮验证校验和，并保存每批样本。单次调用成本从批耗时除以迭代次数计算。产出在 `build/tests/same-thread/<abi>/runs/<timestamp>/`。原生 bionic JNI 对照使用 [System.load 性能测试](../../../jvm-jni/docs/zh/PERFORMANCE.md)。
