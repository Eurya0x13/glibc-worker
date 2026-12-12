# Runtime bootstrap API

[English](../en/RUNTIME.md) | [简体中文](../zh/RUNTIME.md)

The installed `runtime_bridge.h` provides `gw_host_runtime_start` and
`gw_host_runtime_shutdown`. It uses the installed core domain target and the
normal JNI bridge; no experiment header or test executable is required.

The start configuration is versioned and explicit:

- `backend`: use `GW_EXECUTION_SAME_THREAD` (zero) for startup before the VM,
  or `GW_EXECUTION_BORROWED_CARRIER` for an existing ART process.
- `loader_path`, `library_path`, `service_path`: the matching packaged GNU
  runtime and service, deployed by the embedder.
- `bridge`: the existing image policy, JNI bridge flags and optional registered
  VM adapter.
- `signals`: the immutable ownership contract matching the already prepared
  Host signal router.

The private Host/Guest transport is version 29. Deploy the rebuilt Host and
Guest service together. An ordinary same-thread command hands its frame directly
to the other stack. A receiver takes the frame before dispatch so a reentrant
callback can use its own frame. Zig runs ordinary reverse JNI on the current
carrier's frame and restores the parent callback state. VM calls continue
through the real JNI table. Cross-thread, emergency, profiling, and native
recovery paths use the sequenced exchange. On Android x86_64 the normal signal
path shares the Linux signal
frame prefix. Native unwind requires matching complete contexts and rejects
the bionic/glibc layout difference with `EPROTO`.

The Host validates each native method descriptor at binding time and selects
a typed Guest call for common integer and reference signatures. The command
populates only the receiver and declared parameters. Other signatures use the
Guest libffi plan, as do calls in native-unwind builds. Both paths enter through
the same Host closure. Zig owns ordinary forward entry. It counts the active
trampoline, borrows the registration image and any independent provider, and
keeps the VM local frame through Guest execution and reentry. The VM owns the
JNI references. The Host promotes the return value, drops frame tokens, and
restores the parent state before releasing the borrows. The caller's carrier
stays attached until its thread-release operation. Native unwind and detailed
profiling retain their instrumented entry.
Guest callbacks pack only the slots their generated Host decoder consumes.
Their arguments, including copied `va_list` state, stay live until the reply.

## Borrowed carriers in an existing ART process

Use `borrowed/` in the SDK archive for the matching ABI. To build it locally,
build the [GNU carrier provider](../../../core/docs/en/BORROWED_CARRIER.md)
and pass its output directory as `GW_BORROWED_PROVIDER` to
`scripts/build-runtime.sh --module jvm-jni`. Use a separate `GW_RUNTIME_OUT`
for this package. Deploy both `libguest_service.so` and `libguest_dispatch.so`
from it. Include the GNU alias directory and the dispatcher's installed directory
in `library_path`.

On ARM64, build the provider with `--carrier-compat --sdk-runtime`. The SDK
builds glibc and GNU compiler runtime libraries with x18 reserved and checks
the resulting instructions during packaging. GCC's build needs the host GMP,
MPFR and MPC development packages. The package check covers bundled libraries.

Start the embedded HotSpot on a dedicated lifecycle thread and configure its
reviewed JVM adapter profile. Call `gw_host_runtime_start` with that VM's
`JNIEnv`, the borrowed carrier backend, the installed image catalog, zero
`guest_notification` and a null `signals` pointer. Use this backend with
modules and dependencies reviewed for the borrowed GNU TLS ABI, including
preservation of x18 on ARM64 in the default configuration. Scoped Guest
signal delivery and native recovery have a separate integration contract.

The GNU owner opens, resolves and closes ELF images. The calling VM thread
retains its bionic thread pointer while running JNI initialization, methods
and callbacks. Carriers have independent Guest stacks and logical TLS. The
registry expands in blocks and reuses retired slots. Ordinary JNI calls can
execute concurrently. Reentry on the current carrier uses nested call frames.
A symbol lookup uses the GNU owner and needs no carrier on the calling thread.

With the [shared environment and VM handles](README.md#optional-bamboojdk-21-jni-routing),
HotSpot keeps the original JNI handles live through each call. On ARM64 the
bridge counts integer and floating-point arguments separately at binding time.
When an argument exceeds its register bank, the full entry copies just the
outgoing stack slots onto the aligned Guest stack, in order. Reference slots
carry the original handles. Each reentry uses space below the suspended Guest
frame. The bridge reserves 16 KiB below the argument area for native entry.
Insufficient space raises `StackOverflowError` before calling the target.

In token mode, incoming references use slots in the caller's frame. Nested
calls can resolve a live outer token. Deleting a local or returning from its
entry invalidates its token. Signatures with stack arguments in this mode
and bindings without a free ARM64 stub use the libffi path.

ELF constructors, destructors and symbol resolvers run on the GNU owner.
They must finish independently of JNI and threads waiting for Guest symbol
resolution. Use `JNI_OnLoad` and `JNI_OnUnload` for VM work on a carrier.

Load and unload require exclusive access so the owner can refresh logical TLS
without interrupting another carrier's call. Ordinary calls publish activity
on their own carrier. The loader checks those records before entering an
exclusive transaction. A conflicting JNI entry can
throw a Java state exception, while a conflicting loader transaction returns
`GW_E_BUSY`. Allocation failures retain their separate capacity status.

Quiesce callers and use `gw_host_runtime_release_thread` on each calling
thread before detaching it. On ClassLoader unload, the backend marks the image
closing and a daemon attached to HotSpot completes `JNI_OnUnload` and teardown
outside the JVM's loader monitor. A reload of the same image can retry after
the pending close. Shut down the SDK from the lifecycle thread once pending
unloads have finished. If `gw_host_runtime_release_thread` returns `EBUSY`
during that cleanup, retry after the loader transaction finishes.

### ARM64 Guest code that uses x18

Select `GW_HOST_RUNTIME_CONFIG_V3` and set `borrowed_options` to
`GW_HOST_BORROWED_X18` with `GW_EXECUTION_BORROWED_CARRIER`. Apply this option
after ART and HotSpot have installed their final kernel signal actions. The
SDK reads those actions at runtime and restores the suspended Host's `x18`
before invoking them. JNI callbacks use the normal borrowed domain switch.
No changes to the Guest DSO or device-specific signal profiles are needed.
The embedded VM supplies the Android platform register at each native entry.
The SDK restores the value saved with that specific Host continuation.

The launcher holds the [kernel action contract](../../../core/docs/en/SIGNAL_BOOTSTRAP.md#arm64-borrowed-carriers-that-use-x18)
until the SDK has shut down. Keep the involved handler images mapped and the
carrier's alternate signal stack stable during its admission. Existing
one-shot kernel handlers cause this option to return `ENOTSUP`. A change that
replaces an owned kernel entry is detected at carrier admission or shutdown
and requires discarding the process. Guest-controlled kernel signal changes,
signal-handler JNI reentry and unmanaged non-local transfers across the
borrowed boundary fall outside this contract.

## Same-thread startup before the VM

The selected VM comes from the real `JNIEnv` supplied by the launcher.
Before loading the VM, initialize the [Host signal bootstrap](../../../core/docs/en/SIGNAL_BOOTSTRAP.md)
from the native executable. Once any optional channels have been configured,
populate `signals` with `gw_host_signal_contract_init()`. Start verifies the
Host registrations and the ownership contract before admitting Guest code.

Use a dedicated bootstrap/lifecycle thread. Its context zero serves the Guest
supervisor's control channel. Application native calls run on other attached VM
threads. Each receives its own adopted Guest domain.

Start returns zero or an errno value. Before launching GNU code, Host opens
the service, checks its private transport version in an ELF note and passes
the same open file to the loader through `/proc/self/fd`. The supervisor
starts with catchable signals blocked. It verifies the shared layout,
required capabilities and patched libc ABI before registering its Host-facing
signal entry and applying the inherited mask. A failure after bridge
initialization begins quarantines the runtime and retains its resources; the
caller must discard the process rather than retry initialization.
Validation failures that leave the bridge in `GW_HOST_NEW` permit a corrected
retry. The runtime claims the bridge before creating a dispatcher or enabling
Guest fault routing, so a rejected configuration cannot leave either side
effect behind. Overlapping start and shutdown calls return `EBUSY` before
touching the transport. Terminal failures after the bridge claim retain helpers.

Before starting GNU code, startup creates the real Host dispatcher described by
the [signal relay contract](../../../core/docs/en/HOST_SIGNAL_RELAY.md). A routed
Host arrival on a genuine GNU pthread waits for that dispatcher to finish its
handler. The relay preserves this explicit change of handler thread; the
dispatcher is not implicitly attached to the VM and must not invoke JNI from a
signal handler. If the embedder already started the dispatcher, startup borrows
it and shutdown leaves it running. Otherwise startup owns it and shutdown joins
it after Guest control stops. Pending relay work refuses shutdown in either
case. The external owner joins a borrowed dispatcher after runtime shutdown and
before restoring the router. External senders must already be quiescent.

Shutdown requires the lifecycle owner, stopped producers, quiesced native work
and closed modules. It does not cancel native calls, destroy the VM or unload
saved stacks/TLS/code. Idle VM bindings and the GNU supervisor remain pinned.
Open Guest signal descriptors and active Host descriptor waits return `EBUSY`
before bridge shutdown commits. Closing the last descriptor reference allows
another shutdown attempt. After a successful shutdown, another shutdown call
returns `EALREADY`.
Before acknowledging STOP, the supervisor joins its workers, blocks every
catchable signal through the native kernel mask and revokes its Host signal
registry entry. It then parks permanently in a native futex and never polls
application commands again. Host checks the acknowledged mask before stopping
its dispatcher. This prevents an idle GNU supervisor from entering a native
Host handler after router restoration. `SIGKILL`/`SIGSTOP` retain native kernel
semantics; this is not complete VM/ART recipient quiescence or permission to
unmap the GNU runtime. The diagnostic thread name is `gw-guest-owner`.
The readiness, descriptor preflight and STOP-acknowledgement waits each use a
15-second monotonic deadline. After bridge shutdown commits, a failed STOP or
owned relay join
returns terminal `EIO` with its remaining resources pinned.
The matching private transport supports descriptor preflight and the
quiescent STOP acknowledgement. An older service is rejected before activation.
The bridge's [lifecycle contract](LIFECYCLE.md) applies to both backends.

`build-guest.sh` builds the GNU Guest JNI service with `-O3`.
`scripts/package-runtime.sh` stages it with the adoption-enabled libc and a
`domain-runtime.json` manifest. Native loop optimizations in a Guest module
are selected when compiling the module's own DSO.
`GW_DOMAIN_RUNTIME` can select an explicitly built matching runtime directory.
The package script rejects a manifest with the wrong ABI or adoption version.

Both JNI backends reuse Guest libffi call interfaces for repeated native
method descriptors. The cache holds up to 64 immutable interfaces in 32
two-entry buckets. Each hit requires an exact descriptor match. If both
entries are occupied or another thread is publishing an entry, the call
prepares its interface on its own stack. Entries hold only Guest ABI types,
so unloading a module releases its native methods as usual.

### Packaged glibc library names

The package validates the architecture and exact `DT_SONAME` of each bundled
Guest library. The `glibc_aliases` object in `domain-runtime.json` records the
ABI names and their packaged files. For example, `libdl.so.2` maps to
`libguest_dl.so` on both ABIs. Use `compat/glibc-libs` in `library_path` for an
unpacked compatibility package. Keep its relative symlinks when relocating
the package.

`libgcc_s.so.1` maps to the bundled `libguest_unwind.so`. Official SDK
archives also include `libguest_stdcpp.so` with the `libstdc++.so.6` alias.
Use the same setting when building a local package.

```sh
GW_PACKAGE_LIBSTDCXX=1 scripts/build-runtime.sh --module jvm-jni
```

Both compiler libraries come from the selected GNU toolchain for the target
ABI. Packaging checks their `DT_NEEDED` entries against the bundled libraries,
and the GNU loader checks required symbol versions when loading a module.
If you set `GW_DOMAIN_RUNTIME` when packaging the C++ library, use a runtime
built from this SDK so the loader can verify its own SONAME as a dependency.

The archive includes the matching glibc runtime, including the resolver,
vector math, NSS and compatibility libraries. It omits the optional
allocator debugger.
Read `glibc-libs.tsv` for the exact SONAMEs for an ABI. The `compat/gconv/`
directory contains the matching character conversion modules and configuration.
To use those modules, deploy that directory intact and set the Guest
`GCONV_PATH` before the first `iconv_open`.

For an APK, deploy the matching `libguest_*.so` files as installed native
libraries and keep their bytes unchanged during packaging. Include the
ABI-matched `glibc-libs.tsv` as an asset. Before starting the runtime, call
`GuestLibraries.prepare(privateStorage, nativeLibraryDir, catalogStream)` from
the Host. The helper checks the installed files against the asset and creates
reusable links in app-private storage. Use the returned directory in
`library_path` and use the installed loader and service for `loader_path` and
`service_path`. The latter paths can still use the packaged filenames.

GNU lookup resolves bare names, including `DT_NEEDED`, through the search
path. For a path-based open, use an existing alias entry, such as
`<alias-directory>/libdl.so.2`. The built-in aliases use the complete ABI
names. App-supplied dependencies use the normal GNU search rules in the
directories and RUNPATHs supplied by the embedder or the dependency.

The Android x86_64 smoke suite starts HotSpot under the installed test APK's
application UID. It uses `System.load` on a DSO with only `libdl.so.2` in
`DT_NEEDED` and checks that the cold load maps the packaged `libguest_dl.so`.
The control DSO depends only on bionic `libdl.so` and records zero Guest
loads. Both fixtures use unversioned dependencies.
[Smoke runner](../../../jvm-jni/tests/smoke/run.sh)

When resolving `DT_NEEDED` for a Guest DSO with a RUNPATH or an applicable
RPATH, the bundled loader checks the configured search paths in GNU order before
reusing an already loaded dependency by name. If the search selects a different
file, loading fails before the new image's constructors run. The diagnostic
identifies the resident file, the candidate and their requesters when known.
The full message goes to Guest stderr if it exceeds the bridge's diagnostic
buffer. Requests that resolve to the same device and inode, or have no
candidate on those paths, can share the resident dependency.

Run the regression against the packaged loader and helper JAR. It checks cold
`libgcc_s.so.1` resolution and exercises C++ string allocation and exception
unwinding when the package includes `libstdc++.so.6`. It also checks that
the loader's own alias works and a separate copy under that name is rejected. Add
`--runner qemu-aarch64` for an arm64-v8a package on an x86_64 machine with the
GNU cross compiler installed.

```sh
python3 android-jni/tests/runtime-aliases.py --package "$GW_PACKAGE" \
  --helpers "$GW_PACKAGE/glibc-bridge-helpers.jar"
```

`tests/runtime_sdk.py` builds a consumer using only installed CMake packages and
headers. It checks the same-thread default and rejection of the retired backend, JNI load/callback/array/TLS paths,
lifecycle and rejection of an ordinary libc. All dependency paths are explicit
command-line arguments. Shutdown tests inspect the supervisor's actual kernel
signal mask and futex wait through `/proc/self/task`, in addition to the API
result. No production runtime path depends on these `/proc` observations.
Its build logs, manifest and structured results live in
`android-jni/build/tests/runtime-sdk/`. `tests/runtime_sdk_android.py` repeats the
installed-package checks on ARM64 with an explicitly supplied reviewed JRE
startup fixture/profile; this test does not move VM creation into android-jni.
Android results live in `android-jni/build/tests/runtime-sdk-android/`.

The ordinary service enforces Host signal reservations. Independent Guest
delivery across libc domains requires the explicit configuration below.
See [core signal ownership](../../../core/docs/en/DOMAINS.md).

The opt-in unwind service uses owning-Guest [action snapshots](../../../core/docs/en/SIGNAL_ACTIONS.md)
for synchronous faults. Re-registering a handler no longer allocates a pinned
record. An in-flight delivery retains its own complete action copy.

With the opt-in native unwind build, a V2 config can set `guest_notification`
to an explicitly unused public RT number. An occupied number fails admission.
The matching Guest service reserves real pthread
identities before clone, publishes their TID before returning from create,
and routes tagged packets to the owning GNU signal entry. Ordinary Host
packets still use the Host dispatcher. Cancellation and credential handlers
for GNU channels 63/64 keep their native registration. STOP checks that all
application recipients have retired before releasing the Guest registry.

The same-thread backend also requires the deferred Host signal channel and
native unwind interposition to be ready at bootstrap. Its Guest recipient
uses the actual adopted GNU TCB while the carrier executes Java, waits in
Host libc or runs a routed Host handler. Nested entry uses the most recent
Guest frame and records the live stack boundary before the switch. See
[Guest asynchronous entry](../../../core/docs/en/GUEST_ASYNC_ENTRY.md).

Tagged sends, dispositions and blocked-set consumption use the matching Guest
libc ABI. Guest signalfd supports readiness, descriptor aliases and concurrent
close. Job-control sends keep native Linux behavior, with shared Host-owned
dispositions. A Guest attempt to change a job-control disposition returns
`EBUSY`. The signal waiting contract covers Host timeout and restart behavior,
including the native limits of private and direct syscalls. See
[signal waiting](../../../core/docs/en/SIGNAL_WAITING.md).

Supported native transfers restore saved contexts and reconcile abandoned
bridge-owned JNI resources. The contract requires valid native targets and
preserves surviving Java frames. See
[nonlocal recovery](../../../core/docs/en/NONLOCAL_RECOVERY.md) and
[installed SDK tests](SDK_TESTS.md).
