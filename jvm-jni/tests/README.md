# JVM integration tests

For Android ARM64 use [the borrowed-carrier suite](borrowed/README.md).
It starts BambooJDK in the ART application and exercises VM-managed
`System.load`, JNI dispatch, unloading and carrier retirement.

## Standalone JNI conformance

Build the standalone runtime without `GW_BORROWED_PROVIDER`. This separate
fixture runs pinned HotSpot under the application UID. Select the JRE from
[the test catalog](config/android-jres.json).

```sh
GW_ABI=arm64-v8a scripts/build-runtime.sh --module android-jni
export GW_JRE_ARTIFACT=pojav-17-ec28559-arm64-v8a
jvm-jni/tests/coverage/run.sh --abi arm64-v8a --build-only
jvm-jni/tests/coverage/run.sh --device "$ANDROID_SERIAL" --reuse-apk
```

With `--reuse-apk`, the runner verifies the prepared package against its
build manifest and checks the installed APK digest. Set `--output DIR` to
choose where to keep the report. A failed run invalidates prior success.

## Historical test results

The desktop adapter matrix and previously measured Android JRE results are documented in [JRE compatibility](../docs/en/JRE_COMPATIBILITY.md). The former two-VM APK and its two-thread benchmark runners are available at [the last revision containing them](https://github.com/Eurya0x13/glibc-worker/tree/bf6e6cea97c037c23b0295f23ecdb7d765e448da/jvm-jni/tests). The [former Android smoke and benchmark fixtures](https://github.com/Eurya0x13/glibc-worker/tree/3cbc9d8550da2e5b0e8746fb6d2e5544be166939/jvm-jni/tests) used the private adapter. See the [historical measurements](../docs/en/PERFORMANCE.md).

The historical [BambooLauncher game fixture](bamboo-game/README.md) covers tests that
need Minecraft's startup and render thread in a live ART game process.
