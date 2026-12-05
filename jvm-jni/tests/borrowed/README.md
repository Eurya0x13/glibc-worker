# Borrowed JNI SDK test

Build the ordinary core runtime for the selected `GW_ABI`. Set `JAVA_HOME`,
`ANDROID_HOME`, and `ANDROID_NDK_HOME`. Use an ARM64 Android device or an
x86_64 Android emulator and the matching BambooJDK 17 archive from
[BambooJDK v0.1.0](https://github.com/Eurya0x13/BambooJDK/releases/tag/v0.1.0).
Set `JRE_HOME` to that archive's unpacked directory.

```sh
out="$PWD/core/build/borrowed-sdk-test/$GW_ABI"
export GW_DOMAIN_RUNTIME
GW_DOMAIN_RUNTIME=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" --carrier-compat \
  "$GW_DOMAIN_RUNTIME" "$out/provider"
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
The fixture checks `JNI_OnUnload` and requires the GNU image to leave the
process mappings before reloading or shutting down.

The runner collects instrumentation, native and crash logs, then uninstalls
its test package.
