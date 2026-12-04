# ARM64 borrowed-carrier tests

The [integration guide](../../docs/en/BORROWED_CARRIER.md) describes the process
and TLS contract. Run the tests on ARM64 Android with JDK 17, Android SDK 36,
build-tools 36.0.0 and the project GNU cross toolchain.

| Fixture | Coverage |
| --- | --- |
| [Root APK](build.sh) | ART JNI on a bionic carrier, GNU TLS isolation and NPTL identity |
| [ART events](art-events/README.md) | GC, JVMTI suspension and sampling during Guest execution |
| [Carrier lifecycle](carrier-lifecycle/README.zh.md) | Dynamic TLS, admission and cooperative retirement |
| [Dynamic TLS](dynamic-tls/README.md) | TLSDESC and dynamic TLS in QEMU |
| [Carrier retirement](retirement/README.zh.md) | TLS destructors and safe image release |
| [GNU compatibility](gnu-compat/README.zh.md) | Native mutexes, per-thread locales, TLS keys and released DSOs |
| [Embedded HotSpot](embedded-hotspot/README.zh.md) | Two VM identities, managed faults and JVM lifetime |
| [Snappy in ART](snappy-art/README.zh.md) | Original JNI export and callbacks on ART |
| [Snappy in HotSpot](../embedded-jni/README.md) | Java auto-loading, signal delivery, wait deadlines and recovery |
| [Native Snappy](snappy-native/README.zh.md) | Original compressed-block handling on an ARM64 carrier |

Run from the repository root. Provide the original LZ4 Java 1.8.0 and
Snappy Java 1.1.10.12 JARs. The builder verifies the JARs and ELF bytes against
the [artifact catalog](../../../jvm-jni/tests/config/native-jars.json).

```sh
GW_ABI=arm64-v8a core/scripts/build-glibc.sh
baseline=$(python3 core/scripts/build-domain-runtime.py --abi arm64-v8a)
fixture=core/tests/arm64-carrier
out=core/build/arm64-carrier
python3 core/scripts/build-borrowed-runtime.py "$baseline" "$out"
"$fixture/build.sh" "$out" "$LZ4_JAR" "$SNAPPY_JAR"
python3 "$fixture/run.py" "$out/app/probe.apk" "$out/device.log" --rounds 5
```

The runner checks the installed APK digest, starts a fresh process per round
and uninstalls the test package. Use `--installed` to reuse an exact match.
