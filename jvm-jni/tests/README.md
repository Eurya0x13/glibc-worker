# JVM integration tests

The Android smoke suite runs the production `System.load` hooks against a pinned HotSpot, including ClassLoader collection, ordinary bionic loading, signal routing and shutdown. The coverage suite exercises the JNI and VM proxies with CheckJNI, nested callbacks, Java concurrency, Guest pthread attachment and injected allocation failure. Each suite packages a native executable and JAR in a debug APK. The runner uses `run-as` to execute the fixture as the package UID. HotSpot, bionic and the GNU Guest share the native test process. For ART coexistence, use the [ARM64 carrier suite](../../core/tests/arm64-carrier/README.md).

Build the SDK and select an Android JRE artifact from [the test catalog](config/android-jres.json). The app suites support the pinned Pojav JRE 17 on ARM64 and x86_64, and the pinned AngelAura JRE 21 on ARM64.

```sh
GW_ABI=x86_64 scripts/build-runtime.sh --module jvm-jni
export GW_JRE_ARTIFACT=pojav-17-ec28559-x86_64
jvm-jni/tests/smoke/run.sh --abi x86_64 --build-only
jvm-jni/tests/coverage/run.sh --abi x86_64 --build-only

jvm-jni/tests/smoke/run.sh --device "$ANDROID_SERIAL" --reuse-apk
jvm-jni/tests/coverage/run.sh --device "$ANDROID_SERIAL" --reuse-apk
```

With `--reuse-apk`, each suite verifies the prepared package against its build manifest and checks the installed APK digest. Without it, the runner builds and installs the selected suite. Set `--output DIR` to choose where to keep the report and native manifest. A failed run invalidates the preceding success. Stop the emulator before a Gradle build and run the prepared APK after boot.

The desktop adapter matrix and previously measured Android JRE results are documented in [JRE compatibility](../docs/en/JRE_COMPATIBILITY.md). The former two-VM APK and its two-thread benchmark runners are available at [the last revision containing them](https://github.com/Eurya0x13/glibc-worker/tree/bf6e6cea97c037c23b0295f23ecdb7d765e448da/jvm-jni/tests). Current native and bridged JNI measurements use the [same-thread benchmark](../docs/en/PERFORMANCE.md).

Use the [BambooLauncher game fixture](bamboo-game/README.md) for tests that
need Minecraft's startup and render thread in a live ART game process.
