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

```sh
fixture=core/tests/embedded-jni
out=core/build/embedded-snappy/$GW_ABI
baseline=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" --carrier-compat \
  "$baseline" "$out/provider"
python3 "$fixture/build.py" --abi "$GW_ABI" --borrowed-runtime "$out/provider" \
  --core-sdk "$GW_CORE_SDK" --out "$out/app"
"$fixture/run-suite.sh" "$GW_ABI" "$ANDROID_SERIAL" "$out/app/embeddedload.apk" "$out/runs"
```

With `device.py`, use `--mode bundled --carrier-compat` to verify
signal waits, signal descriptor readiness and restart policy on borrowed
threads. Use `--mode all` for all automatic loading routes or `--mode workers` for GNU
worker callback and retirement checks. The runner uses a fresh application
process for each mode and leaves the reports in the requested local directory.

The suite checks asynchronous delivery during a native Host loop and during
both compiled and interpreted Java. The Java probes confirm the interrupted
PC falls inside the VM's reported code range and verify the final checksum.

Run `--mode bundled --carrier-wait` for public Host waits, HotSpot's private
sleep, monitor, latch and timed socket waits, and the native socket `EINTR`
control. Run `--mode bundled --carrier-fault` once per fault name (`segv`,
`bus`, `ill`, `trap`, `sys`, `fpe`). For ARM64 `fpe`, use the report's
`kernel_fault_verified` field to interpret the result according to the
[hardware SIGFPE acceptance criteria](../../docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe).
