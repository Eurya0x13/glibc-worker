# Android 进程内的 ART 与 HotSpot 测试

测试 APK 在 ART 进程的 bionic 线程上通过 `JNI_CreateJavaVM` 启动固定
HotSpot。两个 VM 共享同一 PID，使用各自的 JNI 环境。

| 模式 | 验收 |
| --- | --- |
| `dual`、`triple` | 区分两个 VM，校验 HotSpot 的 JNI 调用和 Guest LZ4 哈希，再回到 ART。 |
| `destroy`、`destroy-xrs` | 在创建线程调用 `DestroyJavaVM`，记录各阶段的内核信号处置并复验 ART。 |
| `retained` | 从第二条 bionic 线程附加现有的 HotSpot，验证 Java 状态和第一次 JNI 结果仍可读取。 |
| `exceptions`、`fault-suite` | 验证 JVM 各自的托管异常、健康映射和截断文件引发的同步故障。 |
| `stream` | 使用固定 allocator provider，在借用载体上调用原版 LZ4 的流式 JNI。 |

准备 Android SDK 36、Build Tools 36.0.0、ARM64 NDK、JDK 17 和 AArch64 GNU GCC。
固定 Pojav JRE 来自 [JRE 制品清单](../../../../jvm-jni/tests/config/android-jres.json)。
GNU 运行库使用 [ARM64 载体变体](../README.md)中的 `advanced-art` 组合。
流式模式额外传入 `--stream-provider` 和对应的 `--stream-libm`。

```sh
fixture=core/tests/arm64-carrier/embedded-hotspot
out=core/build/embedded-hotspot
python3 "$fixture/build.py" --out "$out" --stage "$ARM64_GUEST_STAGE" --jre "$ANDROID_JRE"
python3 "$fixture/run.py" --serial "$ANDROID_SERIAL" --apk "$out/dual-vm.apk" \
  --output "$out/device" --mode all --rounds 1
```

用 `--instrumentation` 选择仪器测试入口。运行器核对 APK 摘要，为每次运行
生成 nonce 并核验 PID、VM 指针及阶段顺序。故障用例使用新的进程，报告和
原始日志保存在本地输出目录。

```sh
(cd "$fixture" && python3 -m unittest -v test_verify)
```
