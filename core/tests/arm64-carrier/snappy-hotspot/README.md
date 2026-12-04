# Embedded Snappy validation

This ARM64 fixture exercises automatic HotSpot JNI loading and the borrowed
bionic carrier in a process that already hosts ART. The independent GNU DSO
used by the recovery tests lives alongside the VM-side checks.

| Path | Coverage |
| --- | --- |
| `build.py`, `device.py` | Package the reviewed JRE and GNU images, then run a disposable Android app and verify per-run results. |
| `signals/` | Guest signal delivery, Host wait deadlines, and synchronous fault chaining. |
| `recovery/` | JNI resource lifetime, native nonlocal transfers, and resumption of Guest stacks across live Java callbacks. |
| `recovery-desktop.sh` | Check the same recovery DSO on Linux x86_64 with fortified and ordinary libc calls, in interpreted and tiered HotSpot modes. |
| `x18-check/` | Check the ARM64 platform register at the JNI boundary. |

Run the desktop matrix with a reviewed Linux JDK and an x86_64 GNU runtime
built with the project's domain hooks. Run from the repository root.

```sh
fixture=core/tests/arm64-carrier/snappy-hotspot
desktop=core/build/embedded-recovery-desktop
bash "$fixture/recovery-desktop.sh" "$JAVA_HOME" "$GW_DOMAIN_RUNTIME" "$desktop"
```

## Android

Build the ARM64 SDK modules. Set `JAVA_HOME`, `ANDROID_HOME` and
`ANDROID_NDK_HOME`, and provide the pinned JRE and Snappy JAR from the
[test artifact catalog](../../../../jvm-jni/tests/config).
Build or obtain the [carrier-compatible GNU provider](../gnu-compat/README.zh.md)
and supply the installed core SDK as `GW_CORE_SDK`.

```sh
fixture=core/tests/arm64-carrier/snappy-hotspot
out=core/build/embedded-snappy
python3 "$fixture/build.py" --worker-provider "$GNU_WORKER_PROVIDER" \
  --core-sdk "$GW_CORE_SDK" --out "$out"
python3 "$fixture/device.py" --serial "$ANDROID_SERIAL" \
  --apk "$out/embeddedload.apk" --output "$out/runs" --mode bundled --carrier-recovery
```

Use `--carrier-compat` with the carrier-compatible GNU provider to verify
signal waits, signal descriptor readiness and restart policy on borrowed
threads. Use `--mode all` for all automatic loading routes or `--mode workers` for GNU
worker callback and retirement checks. The runner uses a fresh application
process for each mode and leaves the reports in the requested local directory.

Run `--mode bundled --carrier-wait` for public Host waits, HotSpot's private
sleep, monitor, latch and timed socket waits, and the native socket `EINTR`
control. Run `--mode bundled --carrier-fault` once per fault name (`segv`,
`bus`, `ill`, `trap`, `sys`, `fpe`). The result records whether the kernel
raised the fault. A device with `FPCR.IOE` unavailable records the queued
`fpe` control separately.
