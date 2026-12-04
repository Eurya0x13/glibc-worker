# ARM64 载体生命周期回归

本夹具用同一套 GNU 运行库验证动态 TLS、ELF 准入和协作回收。载体停止接收
新调用后等待活动调用与信号退出，再取消登记并回收每线程 TLS。
准入以 [policy.json](../admission/policy.json) 定义的 ELF 和导出范围为准。

## 复现

设置 Android SDK、NDK、JDK 17、ARM64 GNU 交叉工具链和已授权设备的环境变量。两个原版模块可以从[仓库记录的 JAR](../../../../jvm-jni/tests/config/native-jars.json) 提取，构建脚本也接受原始 JAR。下列命令从仓库根目录运行，`out` 必须是一个新目录。

```bash
export GW_ABI=arm64-v8a
core/scripts/build-glibc.sh
base=$(python3 core/scripts/build-domain-runtime.py --abi arm64-v8a)
f=core/tests/arm64-carrier
out=core/build/host-tp-carrier-validation
python3 core/scripts/build-borrowed-runtime.py --advanced-carriers "$base" "$out"
"$f/dynamic-tls/test-qemu.sh" "$out/obj"
"$f/carrier-lifecycle/build.sh" "$out" "$out/integration"
"$f/carrier-lifecycle/device.sh" "$out/integration"
"$f/retirement/build.sh" "$out" "$out/lifetime"
"$f/retirement/device.sh" "$out/lifetime"
"$f/build.sh" "$out" "$LZ4_JAR" "$SNAPPY_JAR"
python3 "$f/run.py" "$out/app/probe.apk" "$out/art.log" --rounds 5 --require-reaped
```

独立原生测试检查最终 ELF 的重定位和函数反汇编，存在 `integration/elf-evidence/`。默认 APK 构建会把新 provider 组合标为待测；只有将实际通过的 APK 与依赖哈希对应后，严格准入才会放行。精确入口、准入命令与退出码见[准入说明](../admission/README.zh.md)。设备脚本清理本轮的临时目录和测试 APK。

## 当前边界

同时最多两条已登记载体，另有一个保留 GNU TP 的 owner。回收支持可协作结束的载体与已授权析构模块。外部私自装卸 DSO、任意 GNU pthread、未审核的 libc 内部直接 TP 访问，以及 IE/LE 已放宽成的固定偏移均可能绕过这里的机制。当前批准的原版入口仅有 LZ4 的 XXH64、其直接缓冲区 JNI 导出与 Snappy 的 C++ TLS getter。本轮验证正确性，没有生产环境延迟、PSS 或整模组兼容性结论。
