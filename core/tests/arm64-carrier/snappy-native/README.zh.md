# Snappy 原版解压路径

Android ARM64 真机上，GNU owner 和保留 bionic 线程指针的两条载体均通过 snappy-java 1.1.10.12 的原生地址解压测试。8 波线程经历 16 次加载和卸载。载体共执行 32 次用例，解出 96 个块并逐字节核对结果，验证器拒绝了 64 个不完整输入。 · [用例源码](consumer.c)

使用发行 JAR 中的 Linux AArch64 `libsnappyjava.so`，SHA-256 为 `d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54`，实际依赖 GNU `libm.so.6` 与 `libc.so.6`。构建脚本核对整个 JAR 和两个架构的 ELF 摘要。ARM64 测试使用既有 `--carrier-libc` 变体。[构建脚本](build.sh) · [此前的库清单](../elf/inventory.json)

| 输入 | 在原版库中检查的行为 |
| --- | --- |
| 空块 | 验证通过，解压长度为 0，输出缓冲区内容保持原值 |
| 199 字节的重复文本 | 用偏移 3 的重叠回引用解出 66 组 `abc` 和结尾的感叹号 |
| 256 字节的 literal | 解析多字节长度字段，完整还原随载体变化的输入字节 |
| 截断重复文本的最后一个字节 | 长度前缀仍可读出 199，但完整性验证返回 false |
| 截断长度前缀 | 完整性验证返回 false |

所有成功解压都保留了输出区前后的哨兵字节。用例调用三个真实 JNI 导出，分别对应 `rawUncompress(long,long,long)`、`uncompressedLength(long,long)` 和 `isValidCompressedBuffer(long,long,long)`。ARM64 测试在 C 层传入原生地址。可解压输入走成功路径；错误输入只交给验证器。这些固定路径无须回调 JVM。x86_64 桌面对照使用同一 JAR 的原版 x86_64 ELF、真实 OpenJDK 和 `-Xcheck:jni`，另验证了在 Java 中直接解压截断块会抛出 `IOException`。独立的 Android ARM64 应用随后验证了异常回调和捕获后重试。堆数组和 ByteBuffer 重载仍待测。[ART 异常回归](../snappy-art/README.zh.md) · [桌面对照](DesktopOracle.java) ·  · [Snappy 原始块格式](https://github.com/google/snappy/blob/main/format_description.txt)

该 ARM64 库的其他机器码会用到 Android 保留的 x18。QEMU 轨迹按每次加载的真实地址与 ELF 反汇编核对，包含这三个入口，在这组输入下未翻译使用 x18 的三条指令。真机上的载体也检查了调用前后的 x18。这个结果只覆盖所列制品、入口和输入；Snappy 压缩以及其他数据路径需要另行检查。本夹具没有改变公共准入表。[轨迹检查](trace.py) ·

## 复现

在 Linux x86_64 工作机上准备 AArch64 GNU GCC、Android NDK、JDK 17、`qemu-aarch64`、相应的 GNU sysroot，以及已构建的 ARM64 `--carrier-libc` 变体。设置 `ANDROID_NDK_HOME` 和 `JAVA_HOME`。从仓库根目录运行。

```bash
f=core/tests/arm64-carrier/snappy
"$f/build.sh" "$VARIANT" jvm-jni/vendor/snappy-java-1.1.10.12.jar "$OUT"
"$f/run.sh" qemu "$OUT"
ANDROID_SERIAL="$SERIAL" "$f/run.sh" device "$OUT"
```

构建步骤包含桌面 JVM 对照。设备脚本复用同一进程集成测试，完成后删除本轮推送的临时目录。
