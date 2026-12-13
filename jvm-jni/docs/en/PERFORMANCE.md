# Same-process JNI performance

[English](../en/PERFORMANCE.md) | [简体中文](../zh/PERFORMANCE.md)

Use the [borrowed-carrier benchmark](../../tests/borrowed/README.md)
for current ARM64 BambooJDK measurements.

## Historical Android comparison

The [archived runner](https://github.com/Eurya0x13/glibc-worker/tree/3cbc9d8550da2e5b0e8746fb6d2e5544be166939/jvm-jni/tests) compared direct bionic JNI and same-thread
GNU JNI in fresh processes under the application UID. It verified the native
build and APK digest, alternated the backends and logged thermal state around
each sample. Its private adapter and release binaries differ from the current
BambooJDK runtime. Use the report tool below to recheck saved captures.

## Workloads and accounting

Both paths build the same workload source: scalar return, one Java callback,
four nested Java/native callbacks, summing 128-byte and 64-KiB arrays obtained
with GetByteArrayElements, and a 10,000-step native integer recurrence. The
ordinary reference builds the same fixture source with the Android compiler and
bypasses the Guest loader. Different compilers/libcs make it a reference floor,
not an exact algebraic subtraction of bridge instructions.

Both JNI fixture builds use `-O3`.

Each case creates one or eight calling Java threads, warms each with eight
batches, and takes thirty batches of 256 calls (64 for the large array).
The process CPU/switch window starts after all callers finish warmup and ends
when all finish their batches. It includes all process threads, including
Guest workers, VM background work, latch coordination and scheduling;
it is not CPU attributed exclusively to bridge functions. Aggregate wall time
per completed call is an inverse throughput metric at eight threads, not
individual request latency. Initialization and ClassLoader cleanup are outside
these windows.

A separate phase takes 512 individually clocked calls per caller. Their P99
includes clock instrumentation and mobile scheduling variability. This differs
from the median of amortized batch timings; it is not a P99 computed from batch
averages. Concurrent callers can finish at different times, so concurrency is
not held constant at the very end of either phase.

Return values/checksums are verified; the runner also requires the requested
Guest/direct loader, successful ClassLoader unload, zero live modules/closures,
VM destruction and the Host signal route. CheckJNI, JFR, forced signal
probes and forced GC are excluded from timed work. Forced GC is used only
after measurement to verify unload. The VM retains the fixture's explicit
Xbatch/non-tiered compilation and low compilation threshold; this is a controlled
bridge benchmark, not a replication of arbitrary launcher JVM flags.

## Evidence

Every run directory under `jvm-jni/build/tests/system-load/arm64-v8a/performance`
contains native identities, APK hash, device state, compressed unedited output,
and incremental structured summaries. Comparisons use paired ratios and report
how many pairs improve and retain raw outliers.

To generate a report from a completed capture:

```sh
python3 jvm-jni/tests/same-thread/report-performance.py "$CAPTURE" \
  --output jvm-jni/build/tests/system-load/arm64-v8a/performance-report
```

## 4 KiB zstd-jni round trip

The Linux control uses the original zstd-jni JAR. Run on native ARM64 Linux
with a reviewed JDK 17, the NDK JNI header, GNU libffi and matched runtime.

```sh
python3 android-jni/tests/same-thread/build.py --abi arm64-v8a \
  --linux --jni-header android-jni/build/jni-include/jni.h \
  --jdk "$JAVA_HOME" --runtime "$GW_TEST_DOMAIN_RUNTIME" --system-load --jvm-family 5
python3 jvm-jni/tests/scripts/prepare-zstd.py --fetch-only
python3 jvm-jni/tests/same-thread/system-load.py \
  --jdk "$JAVA_HOME" --build jvm-jni/build/tests/system-load/arm64-v8a \
  --zstd-roundtrip jvm-jni/vendor/zstd-jni-1.5.7-6.jar
```

Each call compresses 4 KiB at level 1, decompresses the result, and checks
every byte. The allocating Java APIs, context creation, and GC contribute to
the elapsed time. The first 100 and next 400 calls are recorded separately to
show startup. Three warmup batches of 4,096 calls and four measured batches of
4,096 calls then execute the same loop.

The printed directory contains both raw streams and `zstd.json`. Each window
has monotonic timestamps and a HotSpot compilation event count. A compilation
event in a measured window leaves the median unset and makes the run exit
unsuccessfully. GC pauses remain included. Compare fresh processes in
alternating order and keep an identical-binary control for small changes.
