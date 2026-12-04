# Snappy compressor on AArch64 GNU/Linux

Run the control from the repository root with an AArch64 GNU cross compiler,
QEMU user mode, the GNU sysroot and a JDK installed.

```sh
core/tests/arm64-carrier/snappy-hotspot/x18-check/run.sh \
  jvm-jni/vendor/snappy-java-1.1.10.12.jar core/build/embedded-guest-x18
```

The script verifies the SHA-256 of the release JAR and its AArch64 GNU DSO. The
driver supplies the three JNI operations needed by the successful array and
direct-buffer paths. It sets an x18 sentinel before calling each original export,
reads x18 on return and counts GNU heap calls inside that interval. The decoder
checks the bytes produced by each compression. The process runs under the
GNU/Linux ABI, where the platform register can be used as scratch space.

| Input | Original compress result | x18 after compression | GNU heap calls |
| --- | ---: | --- | --- |
| Seven bytes, `Snappy!` | 9 bytes | `0x1234abcd` preserved | One 559-byte allocation and one free |
| 257 bytes, byte `i + 7` at offset `i` | 262 bytes | Changed to `0x1` | One 1,612-byte allocation and one free |

Both JNI overloads produced these results. Array calls acquired and released two
critical-array pointers. Direct-buffer calls obtained two addresses. All four
decoder calls preserved x18 and completed without a GNU heap call. The driver
writes the eight observations to `result.log` in the selected output directory.

The Android fixture admits only the seven-byte compression workload. The 257-byte
case runs only in the GNU/Linux control. Its original AArch64 compression loop
uses x18 at DSO offsets `0x15ff4`, `0x15ffc` and `0x16010`. The two tested inputs
establish the outcomes in the table. They do not establish a general size limit
or validate asynchronous interruption at an arbitrary instruction.
