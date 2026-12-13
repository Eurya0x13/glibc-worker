# Zstd corruption isolation

The borrowed SDK fixture uses the real Zstd JAR; its boundary checks are part
of the existing Android instrumentation runner, not JUnit. They use independent
streams and contexts per thread. The optional DEBUG pointer audit replaces
the direct-buffer test allocations with guarded native allocations. It tracks
each allocation using a distinct ID, logs full pointer values and their high
and low fields, and checks each buffer immediately before and after the Java
call into Zstd. It checks the original allocation pointer before freeing it.
Faults abort even when `NDEBUG` is defined. The test-only mutex and guarded
allocations alter scheduling and heap layout.

`fixture-pre-jni` and `fixture-post-jni` are observations made by a separate
native test helper immediately before and after the Zstd Java call;
`zstd-position-*` is the observed direct-buffer base plus the requested
position. Alone, they do **not** observe the pointer inside the prebuilt Zstd
JNI library. The optional instrumented Zstd build below adds that observation.
Upper 16 bits and low 48 bits are display fields, not assumptions about which
bits carry address or tag metadata.

## Instrument the Zstd JNI streaming methods

Use a local checkout containing zstd-jni commit
`8250e09d6f63a70c0a27b766661cb46ca9166cf7` (tag `v1.5.7-4`) and the pinned,
unmodified 1.5.7-4 JAR. The builder clones the committed source into a
temporary directory, instruments the copy, compiles a separate ELF, and writes
the ELF and source-instrumentation hashes to a neighboring `.json` file. It
does not modify the checkout or the original JAR. For example:

```sh
out="$PWD/core/build/zstd-jni-audit/$GW_ABI"
mkdir -p "$out"
python3 jvm-jni/tests/borrowed/build_zstd_jni_audit.py \
  --source "$ZSTD_SOURCE" --cc aarch64-linux-gnu-gcc --out "$out/zstd-audit.so"
python3 jvm-jni/tests/borrowed/build.py --abi "$GW_ABI" --bamboo-profile "$BAMBOO_PROFILE" \
  --sdk "$GW_SDK" --jre "$JRE_HOME" --zstd "$ZSTD_JAR" \
  --debug-pointer-audit --zstd-debug-elf "$out/zstd-audit.so" --out "$out/jni-app"

GW_BORROWED_TEST_TIMEOUT=300 jvm-jni/tests/borrowed/run.sh \
  "$GW_ABI" "$ANDROID_SERIAL" "$out/jni-app/borrowed-sdk.apk" "$out/raw"
python3 jvm-jni/tests/borrowed/verify_zstd_jni_audit.py --critical-mode raw \
  "$out/raw/native.log"

python3 jvm-jni/tests/borrowed/build_zstd_jni_audit.py \
  --source "$ZSTD_SOURCE" --cc aarch64-linux-gnu-gcc --guarded-copy \
  --out "$out/zstd-audit-copy.so"
python3 jvm-jni/tests/borrowed/build.py --abi "$GW_ABI" --bamboo-profile "$BAMBOO_PROFILE" \
  --sdk "$GW_SDK" --jre "$JRE_HOME" --zstd "$ZSTD_JAR" \
  --debug-pointer-audit --zstd-debug-elf "$out/zstd-audit-copy.so" --out "$out/jni-app-copy"
GW_BORROWED_TEST_TIMEOUT=300 jvm-jni/tests/borrowed/run.sh \
  "$GW_ABI" "$ANDROID_SERIAL" "$out/jni-app-copy/borrowed-sdk.apk" "$out/copy"
python3 jvm-jni/tests/borrowed/verify_zstd_jni_audit.py --critical-mode copy \
  "$out/copy/native.log"
```

The diagnostic ELF records its critical-array mode at build time. The GNU
loader starts with its own environment, so setting a variable in ART has no
effect on Guest `getenv`.

`--zstd-debug-elf` requires the pinned 1.5.7-4 JAR and the test fixture's
`--debug-pointer-audit`. It replaces only the selected native resource in a
temporary test JAR and catalogs that ELF's hash. It runs the two codec load
cycles and boundary stress cases through the borrowed bridge, but intentionally
skips the unrelated generic JNI reference-lifecycle fixture; its PASS is not a
PASS of the full SDK suite. The diagnostic ELF uses `-O2` with debug symbols;
it is not identical to the original packaged binary and is unsuitable for
performance comparisons.

`ZSTD_JNI_AUDIT` records the JNI-returned direct-buffer base and the actual
`ZSTD_inBuffer`/`ZSTD_outBuffer` base, position, capacity and post-call state.
The verifier matches each direct guest pointer and offset to the live guarded
allocation in the host fixture. For array streams, the probe obtains lengths
before pinning and captures the `GetPrimitiveArrayCritical` result, VM
`isCopy` value, guest array reference, actual Zstd buffer, position, and
requested/actual release arguments. It writes the captured records only after
all pins for that JNI call have been released. The verifier checks pointer,
reference, mode and bounds consistency. The recorded `isCopy` is the VM's
reported value; it is distinct from the test's guarded-copy setting.

In guarded-copy mode, buffers and canaries are allocated before pinning; the
diagnostic copies the arrays into those buffers, passes the copies to Zstd,
checks the canaries, copies destination data back and then releases the original
pin. Both modes use the same seeded payloads, offsets and thread count, but
the guarded mode changes allocations, scheduling and memory addresses. A pass
or a difference is evidence for this test, not proof about the original binary
or a full Launcher workload. The trace covers `ZstdInputStream` and
`ZstdOutputStream` array streaming plus `ZstdCompressCtx` and
`ZstdDecompressCtx` direct streaming; it does not cover every zstd-jni API.

## Build and run on Android

Start from the normal prerequisites in [README.md](README.md): a matching
borrowed SDK, unpacked BambooJDK and Android SDK/NDK. For example, with
`GW_ABI`, `BAMBOO_PROFILE`, `ANDROID_SERIAL`, `GW_SDK`, `JRE_HOME`,
`ZSTD_JAR`, `JAVA_HOME`, `ANDROID_HOME` and `ANDROID_NDK_HOME` already set.
Use the matching ARM64 BambooJDK carrier JSON as `BAMBOO_PROFILE`.

```sh
out="$PWD/core/build/zstd-pointer-audit/$GW_ABI"
python3 jvm-jni/tests/borrowed/build.py --abi "$GW_ABI" --bamboo-profile "$BAMBOO_PROFILE" \
  --sdk "$GW_SDK" --jre "$JRE_HOME" --zstd "$ZSTD_JAR" \
  --debug-pointer-audit --out "$out/app"
GW_BORROWED_TEST_TIMEOUT=240 jvm-jni/tests/borrowed/run.sh \
  "$GW_ABI" "$ANDROID_SERIAL" "$out/app/borrowed-sdk.apk" "$out/results"
rg 'PTR_AUDIT|Zstd boundary streams' "$out/results/native.log"
```

`--debug-pointer-audit` compiles the test helper with `-DDEBUG`,
`-DGW_POINTER_AUDIT`, `-g`, and `-fno-omit-frame-pointer`. It does not rebuild
the Zstd JAR or the SDK. For a different CMake/ndk-build fixture, compiling
with `-DDEBUG` alone is insufficient: the helper and JNI registration must
also be included and called by that fixture. Do not add it to release builds.

The wrapper runs `adb install` and `adb shell am instrument -r -w
dev.glibcworker.borrowed/.Runner`, saves the test's private `native.log` and
crash log, and uninstalls its own test package. It refuses to replace an
existing installation. This runner is not an AndroidJUnitRunner; `-e class`
and JUnit test selectors do not apply to it. A real JUnit-based application
needs its own integration and runner before JUnit commands can be used.

For a separate test target that has already wired up the helper's JNI entry
points and lifecycle, the equivalent build settings are below. The current
helper is tailored to this fixture: `gw_audit_check` expects a direct-buffer
view starting eight bytes into its parent, with eight bytes after the view.
Adapt that contract before using different slices.

```cmake
target_sources(your_test_native PRIVATE pointer_audit.c)
target_compile_definitions(your_test_native PRIVATE DEBUG GW_POINTER_AUDIT)
target_compile_options(your_test_native PRIVATE -g -fno-omit-frame-pointer)
```

For ndk-build, add `pointer_audit.c` to `LOCAL_SRC_FILES` and add
`-DDEBUG -DGW_POINTER_AUDIT -g -fno-omit-frame-pointer` to `LOCAL_CFLAGS`.
In an independently integrated AndroidX JUnit application, use its actual
test package and class in the standard runner command, for example:

```sh
adb -s "$ANDROID_SERIAL" shell am instrument -r -w \
  -e class 'your.package.ZstdPointerAuditTest' \
  'your.package.test/androidx.test.runner.AndroidJUnitRunner'
```

Those package and class names are placeholders; they are not targets supplied
by this repository. Neither these flags nor that command instrument the Zstd
binary by themselves.

On ARM64, if LLDB can resolve the actual library's local Zstd symbols, a
breakpoint can observe the values received by Zstd itself. At entry to
`ZSTD_compressStream2`, `x1` points to the output buffer structure and `x2`
to the input buffer structure; each structure contains three 64-bit fields:
base pointer, size, and position. `ZSTD_decompressStream` uses the same
registers for its two buffer structures.

```lldb
breakpoint set --name ZSTD_compressStream2
continue
register read x0 x1 x2 x3
memory read --format x --size 8 --count 3 $x1
memory read --format x --size 8 --count 3 $x2
thread backtrace
```

Compare each actual base and position with the fixture's allocation ID and
computed pointer. This is an observation, not an automated assertion. The
function may be inlined, stripped or omitted from the loaded-module list by
the guest loader; use a matching unstripped diagnostic library and register
its load address with LLDB when necessary.

For a controlled comparison, keep the device and Android build, BambooJDK
archive and libjvm hash, Zstd JAR/native ELF hashes, payload and seed, buffer
offsets, thread count, and test duration fixed. Preserve the failing input and
logs. Record each SDK build's source revision, diff and hashes. Repeat the same
workload with one thread and with the failing thread count; change just one
bridge change at a time, in both directions. Run a no-bridge baseline only on a
compatible native library and VM, and record any ABI or allocator differences.
Then repeat in the Launcher with the same mod, world and workload: a fixture
pass does not establish that the full game is correct.

For suspected tagged pointers, log full 64-bit values (plus thread, allocation
identity and lifetime) at allocation, JNI return, guest use, release and free.
Compare raw values; an untagged comparison can conceal a changed top byte.
Never pass an artificially untagged or interior pointer to `free`. An optional
test-only comparison with Android heap pointer tagging disabled changes process
layout and allocator behavior, so a changed outcome is evidence for further
investigation, not proof that tags caused the defect.

To inspect a guard byte, attach LLDB to the debuggable test process with
matching unstripped libraries. Stop just after the relevant allocation and
before the corrupting call, and use the full live canary address reported by
the allocator. Replace the example address below:

```lldb
watchpoint set expression -w write -s 1 -- 0x0200001234567890
watchpoint list
continue
thread list
thread backtrace all
register read
disassemble --frame
memory read --size 1 --count 32 0x0200001234567890
```

The debugger/target must support hardware watchpoints; resources, supported
sizes and alignment are limited. Set the watchpoint before the write, and
recreate it after any free or reallocation. Depending on the architecture,
the reported PC can be after the writing instruction; inspect nearby
instructions and registers. If tagged addresses are rejected by the debugger,
use the target debugger's documented address handling for the watchpoint;
retain the original tagged value for allocation and deallocation.
