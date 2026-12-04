# Embedded JNI validation

This fixture exercises automatic HotSpot JNI loading of Snappy, Zstd and LZ4
on a borrowed bionic carrier in a process that already hosts ART. The
independent GNU DSO used by the recovery tests lives alongside the VM-side
checks.

| Path | Coverage |
| --- | --- |
| `build.py`, `device.py` | Package the reviewed JRE and GNU images, then run a disposable Android app and verify per-run results. |
| `run-suite.sh` | Run the same wait, signal, recovery and worker cases on either Android ABI. |
| `ReleaseCodecs.java`, `release-codecs.c` | Execute Zstd and LZ4 JNI round trips and validate unload and reload in the same embedded JVM. |
| `tls-cell.c` | Check GD and both static and dynamic TLSDESC on the borrowed carrier. |
| `signals/` | Guest signal delivery, Host wait deadlines, and synchronous fault chaining. |
| `recovery/` | JNI resource lifetime, native nonlocal transfers, and resumption of Guest stacks across live Java callbacks. |
| `recovery-desktop.sh` | Check the same recovery DSO on Linux x86_64 with fortified and ordinary libc calls, in interpreted and tiered HotSpot modes. |
| `x18-check/` | Check the ARM64 platform register at the JNI boundary. |

Run the desktop matrix with a reviewed Linux JDK and an x86_64 GNU runtime
built with the project's domain hooks. Run from the repository root.

```sh
fixture=core/tests/embedded-jni
desktop=core/build/embedded-recovery-desktop
bash "$fixture/recovery-desktop.sh" "$JAVA_HOME" "$GW_DOMAIN_RUNTIME" "$desktop"
```

## Android

Build the SDK modules for `GW_ABI=arm64-v8a` or `GW_ABI=x86_64`. Set `JAVA_HOME`,
`ANDROID_HOME` and `ANDROID_NDK_HOME`. Set `GW_CORE_SDK` to the installed core
SDK for the selected ABI. For a relocated SDK archive, pass its `prefixes/`
directory with `--sdk-prefixes` in place of `--core-sdk`. Supply the original
JARs with `--snappy`, `--zstd` and `--lz4`, or place them under
`jvm-jni/vendor/`. The builder verifies the JAR and GNU ELF hashes.
[Snappy and LZ4 pins](../../../jvm-jni/tests/config/native-jars.json) ·
[Zstd ELF pins](../../../jvm-jni/tests/config/targets.json)

Zstd requires the Guest `libpthread.so.0` compatibility image. The builder
defaults to `jvm-jni/build/<ABI>/compat/libguest_pthread.so`. For an extracted
SDK archive, pass its `compat/libguest_pthread.so` with `--guest-pthread`.

Set `JRE_HOME` to the unpacked runtime matching `--artifact`. Each profile
pins `libjava.so`, `libjvm.so` and the boot classes (`rt.jar` or `modules`).

| BambooJDK | ARM64 `--artifact` | x86_64 `--artifact` | HotSpot unload lock |
| --- | --- | --- | --- |
| 8 | `bamboojdk-8-c99cfa9-arm64-v8a` | `bamboojdk-8-3db4472-x86_64` | `ClassLoader.loadedLibraryNames` vector monitor |
| 17 | `bamboojdk-17-ef766d3-arm64-v8a` | `bamboojdk-17-022ffe5-x86_64` | `NativeLibraries.loadedLibraryNames` set monitor |
| 21 | `bamboojdk-21-9f51230-arm64-v8a` | `bamboojdk-21-43185a7-x86_64` | Library name |
| 25 | `bamboojdk-25-294a81f-arm64-v8a` | `bamboojdk-25-2e80c80-x86_64` | Library name |

Java 8 uses the finalizer's vector monitor. For Java 21 and 25 the fixture
serializes adapter restoration with the Cleaner using the library name passed
by HotSpot. GitHub Actions verifies the x86_64 archive SHA256 for each version
before extracting it. [BambooJDK v0.1.0 archives](https://github.com/Eurya0x13/BambooJDK/releases/tag/v0.1.0)

```sh
fixture=core/tests/embedded-jni
out=core/build/embedded-snappy/$GW_ABI/$GW_JRE_ARTIFACT
baseline=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" --carrier-compat \
  "$baseline" "$out/provider"
python3 "$fixture/build.py" --abi "$GW_ABI" --borrowed-runtime "$out/provider" \
  --artifact "$GW_JRE_ARTIFACT" --jre "$JRE_HOME" --core-sdk "$GW_CORE_SDK" --out "$out/app"
"$fixture/run-suite.sh" "$GW_ABI" "$ANDROID_SERIAL" "$out/app/embeddedload.apk" "$out/runs" \
  --artifact "$GW_JRE_ARTIFACT"
```

With `device.py`, use `--mode bundled --carrier-compat` to verify
signal waits, signal descriptor readiness and restart policy on borrowed
threads. Use `--mode all` to run the three automatic loading routes alone or
`--mode workers` for GNU worker callback and retirement checks. The full
suite runs the Snappy loading routes, the two release codec cases, and the
signal and recovery cases. Each case uses a fresh application process and
leaves the report in the requested local directory.

Run `--mode zstd` or `--mode lz4` to validate a release codec independently.
Each case uses two disposable Java class loaders within the same HotSpot VM
and the same Host thread. In each cycle, the original JAR extracts its
native resource and calls `System.load`. The fixture checks the extracted
bytes against the pinned image, compresses and decompresses a 4 KiB buffer
through JNI, and waits for class-loader collection and native retirement.
The second cycle must acquire a new Guest handle and carrier ticket after
the first image is gone from the GNU loader.

LZ4 invokes its JNI initialization and direct-buffer methods on the
borrowed carrier. Zstd invokes its size and error-string methods there. Its
address-based compression and decompression run on the real GNU owner with
Host-owned buffer copies. This lets the release image use its native
register conventions and keeps the JVM buffers live only for the JNI call.

On devices that freeze the test process before ART reports its start, pass
`--resume-frozen-start` to bring the test activity forward when the runner
observes the frozen cgroup. The debug APK grants that activity to callers
with `android.permission.DUMP`, including the ADB shell.

The suite checks asynchronous delivery during a native Host loop and during
both compiled and interpreted Java. The Java probes confirm the interrupted
PC falls inside the VM's reported code range and verify the final checksum.

Run `--mode bundled --carrier-wait` for public Host waits, HotSpot's private
sleep, monitor, latch and timed socket waits, and the native socket `EINTR`
control. Run `--mode bundled --carrier-fault` once per fault name (`segv`,
`bus`, `ill`, `trap`, `sys`, `fpe`). For ARM64 `fpe`, use the report's
`kernel_fault_verified` field to interpret the result according to the
[hardware SIGFPE acceptance criteria](../../docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe).
