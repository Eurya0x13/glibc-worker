# GNU private normal mutexes on borrowed ARM64 carriers

The `--carrier-libc` research variant admits the public GNU
`pthread_mutex_lock`, `pthread_mutex_trylock` and `pthread_mutex_unlock`
operations on a private, non-robust, non-PI normal mutex. A registered carrier
must hold the existing Guest entry gate. Host mutex objects continue to belong
to the Host libc.

On glibc 2.44 AArch64, the original lock and trylock read
`THREAD_GETMEM(THREAD_SELF, tid)` before recording the owner. The unpatched
two-thread control successfully acquired its first normal mutex but recorded a
different value from the kernel TID. The variant reads the published logical
TCB at these two sites. GNU's ordinary unregistered threads still use their
own TCB. All three public entries check the complete mutex kind for borrowed
callers before entering the native paths. The glibc single-thread shortcut
uses a global on AArch64. `__gw_domain_alloc` clears that global before any
carrier can register. The original atomic and futex operations therefore
handle contention. [Variant changes](../../../scripts/borrowed_runtime/mutex.py) · [Carrier mapping](../../../src/runtime/borrowed/carrier-tp.inc)

Other mutex kinds return `ENOTSUP` on these carrier operations. The existing
Guest build rejects robust mutex initialization outright. Timed locking,
condition-variable reacquisition, destruction while in use and direct calls to
glibc private mutex functions are outside this experiment.

## Run

Set `ANDROID_NDK_HOME` and build the isolated `--carrier-libc` variant. From
this directory, run:

```bash
./build.sh "$VARIANT" "$OUT"
./run.sh qemu-trace "$OUT"
ANDROID_SERIAL="$SERIAL" ./run.sh device "$OUT"
```

The QEMU control runs stock GNU Host pthreads with a separately mapped,
patched GNU owner. The device harness uses genuine bionic Host pthreads. Both
use the existing gate, alternating two reloadable Guest DSOs over eight waves.
Each DSO checks both uncontended trylocks, then arranges a contended handoff in
each direction. The holder verifies the GNU lock word reached the contended
state before releasing. Every owner is compared with `SYS_gettid`, and
the original GNU owner keeps a native ERRORCHECK mutex throughout. A supported
PI initialization permits additional carrier rejection checks, reported as
`pi_initialized=1`. Per-phase waits and the Host alarm bound each run.

The QEMU trace check matches `FUTEX_WAIT_PRIVATE` and `FUTEX_WAKE_PRIVATE`
arguments against each mutex address and carrier TID. It also requires one
successful mutex result per actual DSO unload. Android runs validate the
same lock-state and ownership assertions. The QEMU syscall counts are specific
to that execution.
