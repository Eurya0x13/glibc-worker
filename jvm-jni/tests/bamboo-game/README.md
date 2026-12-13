# BambooLauncher game-process validation

This historical fixture used a pinned Android JRE and a private adapter.
For current BambooJDK validation, use the [borrowed-carrier suite](../borrowed/README.md).

This fixture uses an isolated BambooLauncher APK to run Minecraft 1.20.1,
Fabric Loader 0.20.1 and the unmodified Snappy 1.1.10.12 JAR. The game's
render thread lends its carrier to GNU JNI inside the ART `:game` process.
Use a disposable world and a separate launcher instance. For the initial load,
the test selects Snappy’s Linux/aarch64 JAR resource by temporarily setting
`java.runtime.name` and verifies the extracted DSO by SHA-256.

## Build

Build the [embedded Snappy APK](../../../core/tests/embedded-jni/README.md)
with the carrier-compatible GNU provider. Use the ARM64 BambooLauncher
validation APK matching the SHA-256 in [package.py](package.py) and the
AngelAura Android JRE 17 accepted by the adapter in [bridge.c](bridge.c).
The fixture needs JDK 17 and Android Build Tools 36.0.0.

```sh
jvm-jni/tests/bamboo-game/build.sh "$BAMBOO_APK" "$EMBEDDED_SNAPPY_APK" \
  "$FABRIC_LOADER_JAR" jvm-jni/build/bamboo-game
```

The script signs the isolated APK as `com.eurya0x13.bamboo.qauncher`.
Set `GW_BAMBOO_QA_KEY` to the same disposable keystore for successive
builds that reuse an installed test instance. The default key comes from
the embedded Snappy APK's output directory.

## Verify

1. Install `bamboo-qa.apk` and prepare the pinned JRE and Fabric game
   instance in the isolated package.
2. Put `snappy-exp-mod.jar` in the instance's `game/mods/` directory and
   `bamboo-snappy-qa.jar` next to it in `game/`.
3. Launch the instance. The startup result records the game PID, carrier
   TID, mapped ART and HotSpot, the Snappy digest and successful JNI calls.
4. Enter a disposable world and create an empty `bamboo-snappy-qa.request`
   file in `game/`. The render thread runs a second signal and JNI probe
   while a separate HotSpot thread drops the Snappy class loader. The Guest
   handler holds its frame until the loader enters `CLOSING`. The render
   thread then returns, retires the signal service, and detaches its GNU TLS.
   Check `handler_overlapped_unload=true` and `module_stale=true`.
5. Save and exit, then repeat with the same world. Verify both runs use a
   fresh game PID and each reports the same render TID at startup and in-world.

Read `bamboo-snappy-qa.result` and the matching `.maps` files from the game
directory. Keep the result files in the local build directory. Remove the
isolated package after collecting the results.
