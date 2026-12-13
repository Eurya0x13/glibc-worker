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

For a local BambooJDK build, unpack the archive into `JRE_HOME` and pass
the matching manifest to `build.py`. On ARM64 use
`--bamboo-profile /path/to/jre<major>-android-arm64.guest.json`, replacing
`<major>` with 8, 17, 21 or 25. JDK 8 uses `lib/aarch64` and `lib/rt.jar`.
Later releases use `lib` and `lib/modules`. For the x86_64 adapter use
the corresponding x86_64 manifest.
This option and `--artifact` are mutually exclusive. The test checks
libjava, libjvm and the class image against the supplied manifest.
It exports only the short symbol for two overloads with compatible ABIs.
For a manifest with `guest_runtime=1`, build the SDK with
`scripts/build-runtime.sh --module android-jni` using the same provider.
The test starts the bridge from libjava through `BambooJDK_StartGuestV1`
with `GW_HOST_VM_ADAPTER` clear. It rejects a packaged JvmAdapter and checks
the absence of its registration and profile exports. The functional run
expects a refused stop during JNI_OnLoad, successful retirement and a
terminal stop. Look for `adapter=0 duplicate_rejected=1` and
`stop=0 busy_checked=1`. The boundary-only benchmark skips the busy probe.
`GUEST_START` measures the runtime start function after VM creation and
signal preparation. `cpu_ns` covers only the caller. `process_cpu_ns`
includes the owner and other concurrent threads. Compare wall time and
process CPU in the boundary benchmark, which skips the invalid startup probe.

For `guest_hotspot_loader=1`, the fixture checks that the three JNI loader
entries and route state belong to the same libjvm. It checks an empty
route after rejected startup, a live direct route through a busy stop and
an empty route after explicit shutdown. The same ClassLoader loads a GNU
library and retries an unresolved native method after loading a platform
library. Both images must disappear on collection before the next cycle.
Artifact hashes are checked at packaging time. The direct loader does not
use the legacy adapter family or a private runtime fingerprint.

With `guest_owner=1`, libjava runs startup and shutdown on a dedicated
`BambooGuestOwner` daemon. The functional test first passes an invalid
configuration and retries after `EINVAL`. It checks that exactly one owner
is alive, runs the payload on the starting thread, and checks that the
owner is gone after shutdown. The owner test requests shutdown from another
attached pthread and checks for `EALREADY` on the original thread.
Look for distinct `starter_tid` and `stopper_tid` and `result=0`.
The benchmark keeps its original measurement thread across both VM versions.
Earlier manifests still need a dedicated lifecycle caller.

With `guest_detach=1` and an SDK exporting `gw_host_runtime_detach_v1`, the
functional test attaches the same native pthread four times. It checks two
Guest TLS values per attachment, detaches without an explicit release and
checks `JNI_EDETACHED`. Look for `BAMBOO_GUEST_DETACH` with `cycles=4`.
An older SDK prints `legacy_sdk=1` and skips automatic release. During
`JNI_OnLoad` an attempt to release the active carrier must return `EBUSY`.

With `guest_exit=1`, pass `-e guestExit destroy` to `am instrument` in a
fresh process to test shutdown after quiescing all Guest calls. The test
arms the one-shot stop request and checks that a second request returns
`EALREADY`. Expect `BAMBOO_GUEST_EXIT hook_before_stop=1` before
`FULL_HOST_SHUTDOWN`, followed by `BAMBOO_GUEST_EXIT destroy=0 stopped=1`.
The default run still checks explicit Stop and retry.

With `guest_inline_v5=1` and the `gw_jni_get_guest_stubs_v5` export,
expect `BAMBOO_GUEST_DISPATCH version=5` for VM-managed carrier state.
Use `-e guestInline v3` to select SDK-managed carrier state in the same APK.
When only SDK-managed inline dispatch is available, expect
`BAMBOO_GUEST_DISPATCH version=3`.
The functional build wraps the inline callbacks to verify actual entries,
matching exits and restoration of the enclosing carrier. It fills all
integer registers, reenters Java, checks exception identity and forces GC
inside a nested call. `BAMBOO_INLINE_WRAPPERS` counts generated wrappers.
`BAMBOO_INLINE_CALLS` counts executed calls. The timing build always uses
the original SDK callbacks. Use `-e guestInline off` for cached TLS without
inline calls or `-e guestTls off` for uncached wrappers. Start a fresh
process for each option.

For `guest_interpreter=1` and an SDK with inline dispatch, pass
`-e guestInterpreter on` to the functional build. This starts HotSpot with `-Xint -Xcheck:jni`.
Expect no compiled Guest wrappers and positive nested inline call counts.

For a manifest with `guest_tls=1` and the `gw_jni_get_guest_stubs_v2` export,
`BAMBOO_GUEST_DISPATCH version=2` confirms selection. Pass `-e guestTls off`
to run uncached wrappers in the same APK. Use a fresh process for each arm.
The VM-owned cache holds the native TLS address for that carrier. Releasing
and adopting a Guest context still clears and reinitializes the TLS contents.

For older integrated builds, look for `BAMBOO_GUEST_LOADER abi=1 descriptor=hotspot` and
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

Pass `--sqlite PATH` with the original Xerial sqlite-jdbc 3.41.2.2 JAR for
a functional run. The first two class loaders use `org.sqlite.lib.path`
and `org.sqlite.lib.name` to load the packaged GNU image with Android's
default `java.runtime.name`. Two more loaders exercise extraction by the
original JAR. Only those two temporarily set `java.runtime.name` to
`OpenJDK Runtime Environment` to select the GNU Linux resource. The test
checks that all three properties are restored after each load.

Each loader exercises transactions, rollback after a duplicate key, UTF-8 text and
blobs from one byte through 1 MiB. A Java SQL function reenters JNI and
requests GC. Each loader deregisters its driver, then the test checks
Guest handle retirement and image removal before loading again.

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
Use `--boundary-cost stages` for local frames, primitive fields, nested
critical arrays and four-level reentry. The `critical_pair` case acquires
two arrays, copies one byte, then releases them in reverse order. The
`stream_positions` case adds two long field reads before acquisition and
two writes after release. Java checks both positions and the copied byte
on every iteration. These cases measure the JNI operations in isolation
and do not measure compression throughput.

Use `--boundary-cost data` for static integer fields, one-element regions,
an integer array acquire and abort, object array reads and writes, and
byte array allocation. String cases cover UTF-16 and modified UTF-8,
including embedded NUL, critical access and string creation. Other cases
check global and weak global reference types, class lookup and instance
checks. The monitor case enters and exits the same Java monitor. The
exception case throws a preallocated throwable, fetches it, clears the
exception and returns the identical object. A scalar call serves as a
control. The warmup and all seven timed batches check every result.
The handles probe runs the same operations with CheckJNI, including a
null object element and recovery from an out-of-bounds region write.

Use `--boundary-cost elements` to measure byte and integer array copies
below, at and above the 1 KiB threshold, plus sizes up to 4 MiB. Abort
and copy-back run separately. The write case checks HotSpot's nonempty
array copy flag and verifies the changed and unchanged elements. Each batch
processes at most 128 MiB of input. Use the recorded call count for each
size when computing time per operation.

The same probe times `GetIntArrayRegion` and `SetIntArrayRegion` separately
at 1 KiB and 64 KiB. In `get_region_J_N_bytes` and `set_region_J_N_bytes`,
`J` is the Java array offset in elements and `N` is the native buffer
offset from an eight-byte boundary in elements. Each is zero or one.
Every call checks both ends. Each series also checks the complete range.

`BOUNDARY_ARRAY_THREADS,side,workers,trial,calls,wall_ns,cpu_ns` records
five trials on 1, 4, 8 and 20 warmed carriers. Each uses an independent
32-element int array and verifies the carrier ID and the data written
back. Divide the wall time and the sum of worker CPU times by the total
call count to distinguish throughput from CPU cost. Thread startup,
attachment and teardown happen outside the timed trials.

Use `--boundary-cost bindings` to register 2,112 different native functions
on one class, verify every target, unregister and repeat. The generated
class and C table are included only in this probe. The first pass times
calls across 1 to 1,984 targets and the last 64 entries beyond the ARM64
stub capacity. Both sides execute the same Java switches. Each `BANK` row
contains the side, zero-based pass, method count, Bionic allocator bytes
before registration, after registration and after the pass, then elapsed
and calling-thread CPU nanoseconds for registration. These allocator readings
cover the whole process and do not measure resident memory. The last reading
also includes allocations made while executing the methods.

Use `--boundary-cost signatures` to separate native dispatch from Java
callbacks. The first four cases return a double, mix argument types, fill
the ARM64 argument registers or return the last reference. Three more
cases pass a seventh integer argument, a ninth double or eleven mixed
stack arguments. The callback cases call a static Java method with a
`jvalue` array and a `va_list`, a virtual method with varargs and a
nonvirtual method returning an object. Method lookup runs
before timing. Both Bionic and Guest run seven checked batches per case
after warmup. Repeat with `--boundary-cost handles` for CheckJNI coverage
of the same signatures, including a null nonvirtual result.

Use `--boundary-cost zstd --zstd PATH` for the pinned original Guest Zstd
JAR. The benchmark writes and reads a deterministic 256 KiB stream in
1, 8 and 64 byte chunks and an 8 MiB stream in 4096 byte chunks. Each
case runs two warmups and seven measured round trips on the same thread.
Timing includes stream close. Construction, checksums and equality checks
run outside the timed region. Each `ZSTD_STREAM` row records direction,
chunk bytes, batch, uncompressed bytes, data calls, wall and thread CPU
nanoseconds, voluntary and involuntary switches, compressed bytes and CRC32.
The run must finish with `Zstd benchmark image retired`. Compare matching
chunk sizes and payloads across builds. This synthetic input measures the
original codec and JNI together.

When the ARM64 BambooJDK profile advertises `guest_env_router=1`, run
`am instrument` with one of these options. Use the same APK and a fresh
process for each mode. Check `BAMBOO_JNI_MODE` in the native log.

| Option | Guest environment | References | Expected log field |
| --- | --- | --- | --- |
| `-e guestJni compat` | Private | SDK tokens | `version=0` |
| `-e guestJni env` | HotSpot | SDK tokens | `version=16` |
| `-e guestJni handles` | HotSpot | VM handles | `version=17` |

Use `--boundary-cost handles` for a CheckJNI identity probe. It compares the
entry JNIEnv with GetEnv, both forms of repeated AttachCurrentThread and a
Host method on the same carrier. It exercises a cached IsSameObject pointer,
local frame promotion and strong and weak globals across Java reentry and a
GC request. Then two different receivers alternate on one call site.
`BOUNDARY_HANDLES` reports adjacent equal bit patterns for incoming receivers
and NewLocalRef results. Only integers survive each invocation. No expired
reference is used in a JNI call. The counts describe slot reuse, not object
identity or speed. Use `guestInterpreter=on` to repeat with the interpreter
on BambooJDK profiles supporting that mode.

The same probe holds six nested native and Java frames while a second
thread requests GC and walks the carrier stack three times. It checks
that a pending exception reaches the caller unchanged and that the next
callback can still promote a local reference. Look for `BOUNDARY_NESTED`
on both sides. `BOUNDARY_CRITICAL` checks nested primitive array access
with non-null copy flags, a writable destination and an aborted read-only
source at sizes from 1 byte to 1 MiB.

The handles probe also checks every integer after region and elements
copies at 19 lengths, including zero. Both endpoints vary independently
across four offsets. Guard elements catch writes outside the region.

`BOUNDARY_COPIES` holds 17 integer array copies at each of 1,024, 1,028,
4,096, 16,384 and 16,388 bytes, plus nine copies at 1 MiB. In each group
the producer commits both endpoints, edits the native copies and exits.
After a GC request another thread returns the copies in reverse order.
The probe verifies distinct live buffers, both endpoints, unchanged
interior elements, abort behavior and the exception pending during the
last write-back.

The handles probe also checks all eight primitive field types, reflected
IDs, cached slots across a separately attached GNU thread and virtual
thread detection on routed JDK 21 and 25. `BOUNDARY_JNI` reports the Java
release and verifies the exact JNI revision and `GetEnv` results on each
side. JDK 25 also checks `GetStringUTFLengthAsLong` with empty and modified
UTF-8 strings. Private Guest environments stop at JNI 10.
`BOUNDARY_MATRIX` runs the shared
conformance fixture on both sides with all 90 method invocation forms,
three constructors, 18 instance and static fields and eight primitive
array types, including commit and abort. `BOUNDARY_ARGUMENTS` exercises all six
explicit ARM64 integer registers and eight floating-point registers, null
and non-null reference returns, and a 17-parameter Java callback using an
argument array, `va_list` and ellipsis.
`BOUNDARY_STACK_ARGS` checks integer and floating-point register overflow,
signed narrow values, nulls, a throwable and nested callbacks that request
GC while references remain live on the native argument stack. A synchronized
native method checks monitor ownership in the callback, then checks release
after both normal and exceptional returns. A generated static method checks
255 parameters, ending with a null and the reference returned to Java.

`BOUNDARY_SERVICES` exercises recursive monitor entry, release with an
exception pending and throwable identity. It registers a method on a
dedicated class twice, calling it and checking that unregistration makes
it unavailable after each registration. On JNI 9 or later it compares
`GetModule` with Java's `Class.getModule()`.

Add `--jvmti-header /path/to/jvmti.h`
from the matching JDK to replace, chain and restore `GetLongField`,
`CallStaticLongMethodA`, `CallStaticLongMethodV`, `GetIntArrayElements`,
`ReleaseIntArrayElements`, `MonitorEnter` and `MonitorExit` on the live VM.
Expect `BOUNDARY_JVMTI calls=1 restored=1` on each side. Only reads on the
test receiver count. The `other_reads` field records unrelated reads on the
same thread while the table is installed. Bionic and Guest
with VM handles report `static_a=1 static_v=1`. The Guest token path
decodes both calls into argument arrays and reports `static_a=2 static_v=0`.
Each side must also report `get=1 release=1` for the small integer array and
`enter=1 exit=1` for the monitor pair.

The same GNU pthread attaches in daemon and regular mode in successive
cycles. Each cycle checks repeated attachment, thread name, daemon state,
environment identity and detached GetEnv. With `guest_peer_router=1` on both
sides and routing enabled, expect `BOUNDARY_PEER,guest,host_env=true`.
Handle mode also checks the supplied thread group. On a VM advertising
`guest_process_init=1`, the probe loads `UNIXProcess` on JDK 8 or
`ProcessImpl` on later releases after startup and then
executes Guest JNI calls to check that the signal snapshot remains valid.
Keep these checks separate from normal JIT timing with `--boundary-cost stages`.

The normal SDK run records batch wall time, caller CPU time and scheduler
switches. A diagnostic SDK with stage counters bound to the adopted carrier
also records sampled bridge stages and per-API dispatch counts. Counter
snapshots place warmup in its own window so first-use symbol lookup is visible.
Keep each SDK's measurements with its own results. The APK uses the fixture's
foreground activity during measurement so the OS can keep its process runnable.
