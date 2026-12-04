# ARM64 原型的单入口准入判定

每次判定都需要 GNU ELF、准确导出名和 APK 中打包的 GNU provider 目录。请求中的全部入口必须与同一组实测制品匹配。[准入记录](policy.json)

| 实测 provider 组合 | 对应的入口与调用方式 |
|---|---|
| `art-jni-baseline`、`art-jni-guarded`、`advanced-art` | Snappy 的 `__cxa_get_globals_fast`，LZ4 的 `XXH64` 和接收直接 ByteBuffer 的 `Java_net_jpountz_xxhash_XXHashJNI_XXH64BB`。 |
| `snappy-java-art` | snappy-java 1.1.10.12 的三个原生地址重载，分别为 `isValidCompressedBuffer(JJJ)Z`、`uncompressedLength(JJ)J` 和 `rawUncompress(JJJ)J`。完整导出名见下文。ART 载体解压正常块，捕获截断块触发的原版 Java 异常，然后再次解压成功。[输入与载体约束](../snappy-art/README.zh.md) |

新组合的证据来自签名 APK `ac8a56a6d32b89cdb22fd62072d54e84e8a9e33c8a94cfc23de61793e6218ee8`。从该 APK 取出的 Snappy DSO、GNU libc、ld.so 和 libm 已逐项核对 SHA-256。其他 Snappy 重载、压缩入口以及 JAR 自行解包和加载 DSO 的流程仍待验证。

| JSON decision | 退出码 | 构建方应如何处理 |
|---|---:|---|
| `allow_entry` | 0 | 可以在已验证的原型环境调用请求中的这些符号。 |
| `existing_backend` | 10 | 使用已有 TP 切换执行路径。包括已知未覆盖制品、固定偏移 IE、经过审计的生产 service LE，以及同一已知模块里尚未验证的入口或仅在其他 provider 组合通过的新入口。该路由本身不保证旧后端执行成功。 |
| `unknown` | 20 | 制品字节或依赖组合缺少证据。保持待验证并将原因交给调用者。 |
| `error` | 30 | 输入损坏、精确导出不存在、依赖缺失或元数据自相矛盾。停止本次请求。 |

## 检查范围

- ELF64、AArch64、程序头/段/节表边界与 readelf 的动态元数据必须可检查。模块字节和验证工具所读的是同一快照。SHA-256 匹配才能使用入口记录。可识别的 TPREL64 可保守分流，动态 TLS 重定位为空不能放行。
- 允许的入口还需满足实际 DT_NEEDED 图。脚本按原型 APK 的打包名找到依赖，检查每个实际 SONAME、所需子依赖及哈希，并要求本次传递闭包中的每个成员匹配**同一次**通过测试的 provider 组合。它不从系统目录或宿主替补缺失库。LZ4 的闭包包括 GNU libc、ld.so，Snappy 的闭包额外包括 GNU libm。
- 上一节的 ELF 审计明确区分了 LE 的固定寻址、Snappy 中 `mrs TP + TLSDESC` 的已审计用法，以及同一 DSO 中其他入口。这里通过已检查的精确文件和符号继承这项证据。不会扫描到一条 `mrs` 就禁止整个文件，也不会因某个入口安全而准许整库。[ELF 审计与链接器降级实验](../elf/README.zh.md)
- 这是本地打包与已测入口的判定，不证明替换后重开相同路径仍得到原 inode，也不验证任意 dlopen 搜索、运行时加载的插件、设备 ROM、信号所有权、载体回收或线程协议。调用者必须满足原型的这些独立前置条件。尤其 baseline 位于对照实验中，预占 64 的场景须按独立信号准入结果处理。

## 接入与新制品验证

在 `build.sh` 将原始模块和剥离调试信息后的 libc、loader、libm 写入 staging 后运行。严格模式只对已测组合返回成功。

```bash
gate="$here/admission/route.py"
python3 "$gate" --stage "$stage" "$stage/libtrial_lz4.so" \
  XXH64 Java_net_jpountz_xxhash_XXHashJNI_XXH64BB
python3 "$gate" --stage "$stage" "$stage/libtrial_snappy.so" __cxa_get_globals_fast
```

针对 `snappy-java-art` 的 staging 可一次请求实测的三个 JNI 导出。

```bash
prefix=Java_org_xerial_snappy_SnappyNative_
python3 "$gate" --stage "$stage" "$stage/libtrial_snappy.so" \
  "${prefix}isValidCompressedBuffer__JJJ" "${prefix}uncompressedLength__JJ" \
  "${prefix}rawUncompress__JJJ"
```

旧实验的 LZ4 入口和 Snappy getter 保留独立构建许可，允许使用 `--probe-build` 将其与结构匹配但缺少设备证据的新 provider 组合打包。此时 JSON 仍为 `unknown` 且带 `candidate_for_isolated_test=true`，唯一例外是该测量模式的退出码为 0。这项许可不适用于新录入的三个 Snappy JNI 入口。旧 provider、混合 provider、未验证重载、模块哈希漂移和错误依赖均无法借此获得 JNI 入口准入。只有 APK 摘要与通过的设备日志一致，并从该 APK 取出验过的 ELF 计算 SHA-256，才能录入下一套正式测试组合；不能以构建成功替代实测。

可使用 ELF 审计导出的固定 SHA 的 RocksDB 和 Distant Horizons SQLite 运行回归。脚本在临时目录生成损坏、单字节邻近制品和错误依赖等控制样本，不修改 staging。

```bash
python3 "$here/admission/test_route.py" --stage "$stage" --expect-profile advanced-art \
  --rocksdb "$ROCKSDB_ARM64_SO" --sqlite "$DH_SQLITE_ARM64_SO"
```

新增的回归直接提取四个对应 SHA-256 的 APK，在相同的 Snappy 模块上逐个交换 GNU provider。它还覆盖混用 provider、邻近哈希、混入旧 getter 或未验证重载，以及 probe 模式的退出码。 · [Snappy 回归](test_snappy.py)

```bash
python3 "$here/admission/test_snappy.py" \
  --art-jni-baseline "$BASELINE_APK" --art-jni-guarded "$GUARDED_APK" \
  --advanced-art "$ADVANCED_APK" --snappy-java-art "$SNAPPY_APK"
```
