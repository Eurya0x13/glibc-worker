# Managed frames and native continuations

[English](../en/NONLOCAL_VM.md) | [简体中文](../zh/NONLOCAL_VM.md)

Restoring native registers cannot perform Java stack cleanup. When both native
entries use bridge-owned JNI scopes, the bridge can detect a native transfer and
let the VM unwind managed frames before replaying the original continuation.

## JNI-mediated recovery

The embedded fixture loads a separate GNU JNI DSO linked against `libc.so.6`
and, on ARM64, `ld-linux-aarch64.so.1`. It uses the ordinary JNI interface, `sigsetjmp`,
fortified `siglongjmp`, `getcontext` and `setcontext`. It never registers a
recovery callback or passes the destination to a bridge function. The GNU hooks
associate captured addresses with live bridge scopes. A transfer within the
current scope runs natively. A transfer to an ancestor reaches the current
bridge checkpoint first. The JNI table tracks the DSO's array elements,
monitors and local frames and releases them in reverse order. The native entry
then returns a fresh private throwable to Java, so HotSpot runs `finally` and
releases Java monitors. When the same throwable reaches the outer
`CallStaticVoidMethod`, the bridge replays the original Guest transfer.
Swallowing or replacing the throwable cancels the pending transfer. A
replacement exception stays pending for the caller.
[JNI exception rules](https://docs.oracle.com/en/java/javase/17/docs/specs/jni/design.html#exceptions-and-error-codes)

The callback matrix covers `CallStaticVoidMethod`, `CallStaticBooleanMethod`,
`CallVoidMethod` and `CallObjectMethod` with variadic, V and A arguments.
It checks boolean results and object identity on normal return. A separate
Java thread reacquires the two Java monitors and the JNI monitor after each
case. The embedded tests also exercise process-directed signals before and
after the matrix and make a further call through the original Snappy JNI DSO.

### Resumable Guest stacks

An outer Guest frame can park on an independent stack before the callback
enters Java. The inner native entry saves its own continuation, resumes the
parked outer Guest frame and receives control back on the original thread.
Both Java frames resume after the native call with their monitors held. Once
Java has returned, the outer Guest resumes the parked function again. Its
normal return follows its original `uc_link`. The inner and outer callers use
distinct `ucontext_t` return buffers.

On AArch64 a fresh descending stack from `makecontext` can start at the aligned
one-past-end address. The bridge accepts this value for the initial stack
pointer of a constructed context. Saved execution points must lie inside the
stack. Re-saving an outer continuation from a nested scope updates the live
owner's record. A context overlapping live Java frames returns `EXDEV` before
the switch. The regression counts this separately from successful resumes.

## Reproducible control

Run with an explicitly selected Linux JDK containing a compiler, headers and
`lib/server/libjvm.so`:

```sh
python3 jvm-jni/tests/nonlocal-vm/run.py --jdk /path/to/reviewed-jdk17
```

The reproducer does not load glibc-worker or a second libc. It embeds the
selected HotSpot and registers two ordinary native methods. Java enters a
monitor, calls native code, and has a `finally` block. Native code either
returns, throws a Java exception and returns, or transfers directly to a live
native checkpoint using `siglongjmp`, `setcontext` or an assembly register restore.

An independently attached waiter then attempts to acquire the same monitor.
Another attached observer checks its actual JVMTI thread state. Consequently,
the failure observation is `BLOCKED_ON_MONITOR_ENTER`, not an inference from a
timed-out sleep. Both interpreter and default execution run in separate child
processes. An abandoned VM is process-disposed; that is never reported as
successful VM destruction or bridge compatibility.

On the selected JDK17, ordinary return and Java exception controls run the
`finally`, release the monitor, let the waiter proceed and destroy the VM.
Direct native transfers reach their native targets but skip the `finally` and
leave the waiter blocked on the monitor. Structured results and hashes are
written under `jvm-jni/build/tests/nonlocal-vm/`. The result demonstrates what
an unmediated transfer does to a stock HotSpot activation.

## Project responsibilities

Valid native cross-domain recovery remains a first-release requirement,
including nested transfers and bridge-owned JNI resource cleanup. An otherwise
valid native target must not be replaced by quarantine merely because it
crosses libc domains. The abandoned suffix must not contain Java/VM frames.
Java callers outside that suffix must remain usable after recovery.

Normal JNI callbacks, native returns, Java exception propagation, references,
monitor operations through JNI and VM thread state on supported paths remain
compatibility obligations. The bridge must not break these paths. A native
jump is not a Java exception; the bridge does not make one transparently execute
Java `finally` blocks or release monitors in skipped Java frames.

Destructive native jumps and resumable native contexts still need different
lifetime protocols. Excluding managed-frame abandonment does not remove the
required native `siglongjmp`/`setcontext` work or establish that it is complete.

HotSpot's [`JavaCallWrapper`](https://github.com/openjdk/jdk17u/blob/master/src/hotspot/share/runtime/javaCalls.cpp)
normally coordinates frame anchors, handles and thread transitions on return.
The [JNI exception contract](https://docs.oracle.com/en/java/javase/17/docs/specs/jni/design.html#exceptions-and-error-codes)
propagates pending Java exceptions when a native call returns. Neither source
supplies a generic cross-managed-frame `setcontext` recovery interface.
