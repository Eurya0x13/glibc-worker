# 同进程 JNI 性能

[English](../en/PERFORMANCE.md) | [简体中文](../zh/PERFORMANCE.md)

当前 ARM64 BambooJDK 性能测试请使用[借用载体基准](../../tests/borrowed/README.md)。

## 历史 Android 对照

[历史运行器](https://github.com/Eurya0x13/glibc-worker/tree/3cbc9d8550da2e5b0e8746fb6d2e5544be166939/jvm-jni/tests)在应用 UID 下的新原生进程中对比普通 bionic JNI 和同线程 GNU JNI。
它核对原生构建和 APK 摘要，交替运行两条路径，并记录每个样本前后的设备热状态。
这组结果使用旧适配器和对应制品，不能用来估算当前 BambooJDK 延迟。
下文的报告工具仍可复核已保存的采集结果。

## 工作负载与计时

两条路径分别编译相同的测试函数，覆盖标量返回、一次 Java 回调、四层 Java/native 回调，
用 `GetByteArrayElements` 读取并累加 128 字节和 64 KiB 数组，以及 10,000 步原生整数递推。
普通 JNI 参考用 Android 编译器构建同一夹具源码，使用宿主原生装载。编译器和 libc 的差异
也会进入该参考值，比较时应保留这一条件。

两条路径的 JNI 夹具均用 `-O3` 构建。

每项使用 1 或 8 个 Java 调用线程，各预热 8 批，再测 30 批。每批 256 次调用，
大数组每批 64 次。所有线程完成预热后开始收集进程 CPU 与切换次数，全部完成批次后结束。
窗口内包含 Guest worker、VM 后台工作、同步和调度。八线程时，墙钟除以完成调用数
给出吞吐量的倒数。初始化和 ClassLoader 清理发生在窗口之外。

另有独立阶段为每个线程的 512 次调用单独计时。P99 包含时钟调用及移动端调度波动。
各线程可以在不同时间完成两个阶段，因此阶段结束前并发度会下降。

runner 校验返回值、校验和、实际装载路径、ClassLoader 卸载、零活动模块和跳板、
VM 销毁及 Host 信号路由。计时期间关闭 CheckJNI、JFR、主动信号探针和强制 GC。
强制 GC 仅在计时后验证卸载。夹具使用同步 JIT、关闭分层编译并配置较低的编译阈值。

## 测量结果

`jvm-jni/build/tests/system-load/arm64-v8a/performance` 下的每个运行目录保存
native 制品身份、APK 散列、设备状态、压缩原始输出和结构化结果。统计使用配对比值，
保留原始离群值，并报告改善的配对数。

用完整采集结果生成报告。

```sh
python3 jvm-jni/tests/same-thread/report-performance.py "$CAPTURE" \
  --output jvm-jni/build/tests/system-load/arm64-v8a/performance-report
```

## 4 KiB zstd-jni 压缩往返

Linux 对照使用上游 zstd-jni JAR。在原生 ARM64 Linux 上准备经核对的 JDK 17、
NDK 的 JNI 头文件、GNU libffi 及匹配的运行时。

```sh
python3 android-jni/tests/same-thread/build.py --abi arm64-v8a \
  --linux --jni-header android-jni/build/jni-include/jni.h \
  --jdk "$JAVA_HOME" --runtime "$GW_TEST_DOMAIN_RUNTIME" --system-load --jvm-family 5
python3 jvm-jni/tests/scripts/prepare-zstd.py --fetch-only
python3 jvm-jni/tests/same-thread/system-load.py \
  --jdk "$JAVA_HOME" --build jvm-jni/build/tests/system-load/arm64-v8a \
  --zstd-roundtrip jvm-jni/vendor/zstd-jni-1.5.7-6.jar
```

每次将 4 KiB 数据按级别 1 压缩、解压，再逐字节校验。计时包括上游 Java API
分配数组、创建压缩和解压上下文以及 GC 的成本。前 100 次和随后的 400 次分别记录，
用来观察启动期。此后在同一个循环中预热 3 批、测量 4 批，每批 4,096 次。

命令输出的目录保存两路原始日志和 `zstd.json`。每个窗口都有单调时钟时间戳和
HotSpot 编译事件计数。若测量窗口出现编译事件，脚本保留所有窗口、中位数留空并以
失败状态退出。GC 暂停计入耗时。比较小幅修改时，交替启动新进程跑 A/B，
再用同一二进制跑 A/A，估计同机波动。
