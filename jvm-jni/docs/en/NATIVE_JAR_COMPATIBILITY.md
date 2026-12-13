# Unmodified GNU JNI JAR compatibility

[English](../en/NATIVE_JAR_COMPATIBILITY.md) | [简体中文](../zh/NATIVE_JAR_COMPATIBILITY.md)

The private adapter is built only for Linux host tests. Android results here
refer to the historical fixture. For current BambooJDK integration, see
[ARM64 loading](SYSTEM_LOAD.md).

## Goals and pinned inputs

Exercise JAR native-resource selection, System.load, GNU DT_NEEDED closure, real data and resource lifecycle. Use upstream unmodified JAR/ELF artifacts without requiring author recompilation. Pure Java mods do not count as GNU compatibility coverage.

| Artifact | Pinned version | Main coverage |
| --- | --- | --- |
| zstd-jni | 1.5.7-6 | Compression/decompression, errors, streams, native threads, two load lifecycles |
| lz4-java | 1.8.0 | Arrays, DirectBuffer, streams, concurrency |
| snappy-java | 1.1.10.12 | Native codec, streams, checksums, bad input |
| rocksdbjni | 10.2.1 | Database I/O, column families, direct buffers, concurrency, reopen |

JRE/zstd hashes are in tests/config/targets.json; extra JAR/source-JAR/per-ABI native hashes in tests/config/native-jars.json. Licenses belong to tests/third_party/ and download caches to this project's vendor/.

## Dependencies and deployment

`tests/scripts/prepare-native-jars.py` checks ELF architecture, SONAME, DT_NEEDED and hashes. GNU math/rt/dl use core's matched runtime. GNU libgcc/libstdc++ are discovered through the selected compiler and must match tests/config/native-jars-runtime.json; mismatches stop rather than trusting arbitrary local libraries.

Android deploys lib*.so images. Guest preloads dependencies by absolute installed paths then resolves original SONAMEs. JARs still extract their own resources and call System.load; content policy finds identical installed bytes. No assume-loaded/native-path bypass or symbol whitelist is used.

## Current coverage

The paired-thread test APK provided the LZ4, Snappy and RocksDB cases above.
Those cases are historical. The same-thread System.load fixture exercises the
unmodified zstd-jni JAR. See the [4 KiB round-trip procedure](PERFORMANCE.md#4-kib-zstd-jni-round-trip).

## Pass criteria and limits

Require regular app UID, correct JRE/ABI, unmodified hashes, all functional assertions, two resource lifecycles, logical ClassLoader unload, reference cleanup, Guest stop and JVM destruction. Timeout, CheckJNI violation, wrong data or incomplete exit fails.

Logical unload does not guarantee mappings disappear; GNU UNIQUE and upstream behavior can retain DSOs. Closing RocksDB need not immediately stop process-wide background pools. Record resource ownership, threads and mappings separately rather than equating them with leaks or complete unload.

Library success does not validate an entire Minecraft mod. Follow with individual-mod function/save/exit, then pinned multi-mod workloads. Investigate performance only on reproducible real paths.
