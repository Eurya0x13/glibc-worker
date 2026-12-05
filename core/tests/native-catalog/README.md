# Native library catalog

The catalog starts a GNU owner in the native Host process, opens each release
ELF through the GNU loader and verifies Host TLS after the workload. Each
library runs in a fresh process.

| Release image | Workload |
| --- | --- |
| LZ4 Java 1.8.0 | Verify the native `XXH64` digest. |
| Snappy Java 1.1.10.12 | Decode by address and round-trip a direct buffer with C address and capacity callbacks. |
| Zstd JNI 1.5.7-6 | Create and free compression contexts and round-trip a direct buffer using the same C callbacks. |
| SQLite JDBC 3.43.0.0 | Open the GNU image and resolve `JNI_OnLoad` and the database JNI exports. |
| RocksDB JNI 10.2.1 | Open a database, write and read a record, and close the database through the C API. |

Use the same ABI for the borrowed provider, baseline runtime and input ELFs.
Extract `libsqlitejdbc.so` from the [pinned SQLite JDBC release](https://repo.maven.apache.org/maven2/org/xerial/sqlite-jdbc/3.43.0.0/)
and Zstd from the [pinned test artifact](../../../jvm-jni/tests/config/targets.json).
The ARM64 SQLite image is byte-identical to the one in the audited Distant
Horizons release. The runner verifies both native hashes and reads the other
three JARs from the [release artifact catalog](../../../jvm-jni/tests/config/native-jars.json).

Set `JAVA_HOME` for the JNI headers and `ANDROID_NDK_HOME` for the Android
compiler. The desktop control uses native Linux on x86_64 or `qemu-aarch64`
with the AArch64 GNU toolchain and sysroot. `--serial` adds the Android target.

```sh
python3 core/tests/native-catalog/catalog.py --abi "$GW_ABI" \
  --variant "$GW_BORROWED_RUNTIME" --baseline "$GW_DOMAIN_RUNTIME" \
  --sqlite "$SQLITE_ELF" --zstd "$ZSTD_ELF" \
  --out "core/build/native-catalog/$GW_ABI" --serial "$ANDROID_SERIAL"
```

Reports remain in the requested output directory. For Java loading, callbacks
and unloading through a live HotSpot `JNIEnv`, run the [embedded JNI suite](../embedded-jni/README.md).

Add `--carrier-lifecycle` with a `--carrier-compat` provider to test the
published [borrowed-carrier API](../../include/borrowed_carrier.h). A live Host
thread calls LZ4 `XXH64` and Zstd `compressBound` in alternate leases. The test
requires four GNU thread-key destructor callbacks, four rejected concurrent
releases, an unmapped DSO after each release and rejection of each stale ticket.

To run the fixed-offset TLS regression alone, use the installed borrowed SDK.
The runner verifies the packaged GNU loader and libc hashes, checks for an
initial-exec relocation in the probe DSO, and verifies that the native GNU
owner can read and write both the DSO's IE cell and its own executable's LE
cell. The Host verifies its original TLS value and thread pointer.

```sh
python3 core/tests/native-catalog/catalog.py --abi "$GW_ABI" \
  --fixed-tls-sdk "$GW_BORROWED_SDK" --out "core/build/fixed-tls/$GW_ABI" \
  --serial "$ANDROID_SERIAL"
```
