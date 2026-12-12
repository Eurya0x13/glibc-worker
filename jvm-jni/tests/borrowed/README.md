# Borrowed JNI SDK test

Build the ordinary core runtime for the selected `GW_ABI`. Set `JAVA_HOME`,
`ANDROID_HOME`, and `ANDROID_NDK_HOME`. Use an Android device or emulator
with the matching ABI and the BambooJDK 17 archive from
[BambooJDK v0.1.0](https://github.com/Eurya0x13/BambooJDK/releases/tag/v0.1.0).
Set `JRE_HOME` to that archive's unpacked directory.

```sh
out="$PWD/core/build/borrowed-sdk-test/$GW_ABI"
export GW_DOMAIN_RUNTIME
GW_DOMAIN_RUNTIME=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
options=()
if [[ "$GW_ABI" == arm64-v8a ]]; then
  options+=(--sdk-runtime)
fi
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" --carrier-compat \
  "${options[@]}" "$GW_DOMAIN_RUNTIME" "$out/provider"
GW_BORROWED_PROVIDER="$out/provider" GW_RUNTIME_OUT="$out/sdk" \
  scripts/build-runtime.sh --module jvm-jni
python3 jvm-jni/tests/borrowed/build.py --abi "$GW_ABI" --sdk "$out/sdk" \
  --jre "$JRE_HOME" --out "$out/app"
jvm-jni/tests/borrowed/run.sh "$GW_ABI" "$ANDROID_SERIAL" \
  "$out/app/borrowed-sdk.apk" "$out/results"
```

The APK links the packaged SDK and checks its Guest ELF hashes. It creates
two fresh ClassLoaders in a single embedded HotSpot. The first uses
`System.load` and the second uses `System.loadLibrary`. Both require
`JNI_OnLoad`, a registered native, an exported native with mixed arguments,
logical Guest TLS, and a Java callback on the original bionic carrier.
On ARM64 the Guest switches to downward rounding before a Java callback.
The test checks Java rounding and the restored Guest FPCR and FPSR, both
with and without nested Guest entry.
The fixture checks `JNI_OnUnload` and requires removal from process mappings
before reloading or shutting down. It holds a Guest-to-Java callback while
HotSpot collects a different module's class loader. Another caller can still
enter Guest. The image stays mapped until the callback returns, and the
fixture then checks unload, carrier retirement and re-admission.

For a local BambooJDK 21 build, unpack its archive into `JRE_HOME` and
add `--bamboo-profile /path/to/jre21-android-arm64.guest.json` to the
`build.py` command on ARM64. Use the matching x86_64 manifest for x86_64.
This option and `--artifact` are mutually exclusive. The test checks
libjava, libjvm and the class image against the supplied manifest.
It exports only the short symbol for two overloads with compatible ABIs.
Look for `BAMBOO_GUEST_LOADER abi=1 descriptor=hotspot` and
`LOAD_PROXY restored=1` in the native log. Pinned legacy tests export
the two long JNI names instead.

With `guest_stubs=1` and a direct ARM64 SDK, the fixture checks ownership
and requires a positive `BAMBOO_GUEST_WRAPPERS` generation count. For the
control, pass `-e guestWrappers off` to `am instrument` in a fresh process
using the same APK. This temporarily removes the table before binding any
Guest methods and reinstalls it after retirement. The count must remain
zero. Both modes exercise the same loader, JNI calls and shutdown.

If the device blocks the test app from bringing its own Activity forward,
pass `-e shellForeground true` and start its test window from a second
shell after the instrumentation process appears. The runner waits up to
20 seconds for onResume. This window is restricted to the app and callers
with the system DUMP permission, including adb shell.

```sh
adb -s "$ANDROID_SERIAL" shell 'am start -W -n "dev.glibcworker.borrowed/.Runner\$Foreground"'
```

Use `--artifact` to select BambooJDK 8, 17, 21 or 25. For BambooJDK 21
v0.1.1 on ARM64 use `--artifact bamboojdk-21-060c4f7-arm64-v8a` with its
matching `--jre` directory. The x86_64 CI matrix also
passes `--codecs` with the pinned Snappy, LZ4 and Zstd JARs. Each original JAR
extracts its own library and completes a compression round-trip across two
class loaders using the package from the release workflow.

Use `--zstd PATH` to include the pinned Zstd JNI 1.5.7-6 or 1.5.7-4 JAR on
either ABI. Distant Horizons 2.3.6-b bundles 1.5.7-4.
The test calls its raw-address compression and decompression methods with
live direct buffers and checks the JNI error string. ARM64 enables the
SDK's x18 guard for this image. Twenty simultaneous streams exercise carrier
growth, compression, decompression and close, then retire their carriers.

For ARM64, pass `--snappy PATH` pointing to the pinned Snappy Java 1.1.10.12
JAR. The APK enables `GW_HOST_BORROWED_X18` on the installed SDK and records
ART's actual kernel entry before runtime startup and after shutdown. Tagged
signals must reach a test observer behind ART while the original DSO's
compression loop has a live GNU value in x18. The observer verifies the
restored Host value and the test compares compressed bytes and decoded data
through the normal array and direct-buffer JNI paths. Both ClassLoaders must
retire their Guest handles. The original ARM64 image stays mapped after
`dlclose` because it binds a GNU-unique symbol, so reload must obtain a fresh
bridge handle for the resident image. Other tested codec images must unmap.

The runner collects instrumentation, native and crash logs, then uninstalls
its test package. Set `GW_BORROWED_TEST_TIMEOUT` to allow more than the default
120 seconds for instrumentation on a software-emulated target.

The [fixed-offset TLS test](../../../core/tests/native-catalog/README.md)
uses the matching SDK's GNU loader and libc to exercise initial-exec TLS
in a DSO and local-exec TLS in the GNU owner executable.

Add `--boundary-cost` to `build.py` to measure the public SDK with the same
JNI fixture compiled for Guest GNU and direct Bionic. The two builds run in
the same embedded HotSpot under separate class loaders. Boundary benchmarks
retain the embedded VM's ordinary JIT and reduced signal handling with
CheckJNI off. Run the default fixture separately with CheckJNI on for
correctness. Verify `HOTSPOT_EMBEDDED check_jni=0` in timing logs and
`check_jni=1` in regression logs. Keep historical CheckJNI timings separate.
Measurement runs on
a Java thread created after runtime startup. The fixture verifies that the
Java caller and native function share the same Linux thread. It checks every
result for scalar, mixed, reference, array, direct buffer, TLS and nested
callback calls. A native thread also attaches and calls back into Java.
Use `GW_BORROWED_TEST_TIMEOUT` to allow the larger benchmark batches.
Use `--boundary-cost parallel` to alternate one and four carriers on the same
four-level reentry workload. The runner records aggregate caller CPU time
across the participating carriers.
Use `--boundary-cost switch` for scalar entry, version lookup, an exception check, a 4 KiB array
region copy, a 128-byte Elements acquire/release with `JNI_ABORT`, and
four-level reentry. The historical `reverse` label measures `GetVersion`.
Direct Guest calls now read the negotiated version locally. Use
`exception_check` to measure a call that always consults the Host VM.
Use `--boundary-cost stages` for local-frame
and primitive field access controls. The field methods call HotSpot through
its JNI table and verify the resulting Java values.

The normal SDK run records batch wall time, caller CPU time and scheduler
switches. A diagnostic SDK with stage counters bound to the adopted carrier
also records sampled bridge stages and per-API dispatch counts. Counter
snapshots place warmup in its own window so first-use symbol lookup is visible.
Keep each SDK's measurements with its own results. The APK uses the fixture's
foreground activity during measurement so the OS can keep its process runnable.
