# Embedded Snappy validation

This fixture exercises automatic HotSpot JNI loading and the borrowed
bionic carrier in a process that already hosts ART. The independent GNU DSO
used by the recovery tests lives alongside the VM-side checks.

| Path | Coverage |
| --- | --- |
| `build.py`, `device.py` | Package the reviewed JRE and GNU images, then run a disposable Android app and verify per-run results. |
| `run-suite.sh` | Run the same wait, signal, recovery and worker cases on either Android ABI. |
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
`ANDROID_HOME` and `ANDROID_NDK_HOME`. Provide the reviewed JRE and original
Snappy JAR from the [test artifact catalog](../../../jvm-jni/tests/config).
Set `GW_CORE_SDK` to the installed core SDK for the selected ABI.

The ARM64 matrix uses BambooJDK. Each profile pins `libjava.so`, `libjvm.so`
and the `modules` image. Use a matching unpacked BambooJDK archive for `JRE_HOME`.

| BambooJDK | `--artifact` | HotSpot unload lock |
| --- | --- | --- |
| 17 | `bamboojdk-17-0c2fe2c-arm64-v8a` | `loadedLibraryNames` monitor |
| 21 | `bamboojdk-21-92440dc-arm64-v8a` | Library name |
| 25 | `bamboojdk-25-a51da80-arm64-v8a` | Library name |

The 21 and 25 profiles are named by their archive digest prefixes. Both use
the library name supplied by HotSpot during the load to serialize adapter
restoration with the Cleaner. The Android x86_64 BambooJDK matrix requires a
reviewed BambooJDK x86_64 artifact. An explicit Pojav artifact can replay the
earlier x86_64 results.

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
suite runs the absolute path, logical name and bundled JAR loading routes
before the signal and recovery cases. Each case uses a fresh application
process and leaves the report in the requested local directory.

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
