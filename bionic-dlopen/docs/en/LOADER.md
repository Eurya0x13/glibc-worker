# C loading backend contract

[English](../en/LOADER.md) | [简体中文](../zh/LOADER.md)

`include/dlopen_backend.h` is JNI-independent. The backend owns Host logical state; caller-provided transport performs actual GNU loading/execution in the correct Guest domain.

## Initialization

Provide transport, image resolver and optional observer through `gw_dlopen_configure`, then activate when Guest can serve. Function pointers, image_context and observer_context must remain valid through stop. Per-call `void *` contexts for open/find/close are borrowed and may be NULL; this layer stores no JNIEnv. Multiple independent runtimes cannot currently be configured in one process.

Transport load/close/find/current-module does not prescribe JavaVM, JNIEnv or JNI descriptors. Upper adapters interpret metadata/binding descriptions; the resolver owns path deployment policy. This layer neither validates arbitrary function prototypes nor generates arbitrary ABI trampolines.

## Operations

Query `gw_dlopen_query(GW_DLOPEN_ABI_V1, sizeof(struct gw_dlopen_api_v1))`, checking NULL/version/size. Open returns a generation-tagged logical handle, never a system dlopen pointer. Find returns an entry satisfying the caller/transport ABI contract.

AUTO routes to Guest when a `DT_NEEDED` entry exactly matches a bundled glibc
SONAME or when ELF metadata requires a `GLIBC_*` symbol version. The bundled names
are `libc.so.6`, `libdl.so.2`, `libm.so.6`, `libpthread.so.0`, `librt.so.1`, and
the target GNU loader's SONAME. A sole dependency on `libdl.so.2` is sufficient;
`libdl.so` alone is not a GNU marker.

AUTO inspects only the requested ELF. For example, if an entry DSO imports
only `libhelper.so` and has no GNU version requirement, AUTO returns
`GW_PASS` even when the helper imports GNU `libm.so.6`. Opening that helper
directly selects Guest. An Android build of the helper importing only
`libm.so` with Android symbol versions returns `GW_PASS`. A C caller that has
verified the entry's GNU ABI can open it with `GW_OPEN_GUEST` and let the
Guest loader resolve its dependencies. The JVM adapter uses AUTO.

Explicit GUEST needs caller-confirmed ABI. GW_PASS permits platform handling.
GW_ERROR must not trigger a bionic retry. owns_handle also recognizes retired
Guest tags to prevent wrong fallback.

The same device/inode cannot have duplicate active opens. Safe load-failure rollback restores state; generations reject stale handles after reuse. Capacity is fixed at 64 modules, not an unlimited runtime namespace.

While an image is loading, only its synchronous transport load thread can
enter its execution scope. Transferable pins and other threads are admitted
after commit. A transport withdrawing provisional entries or closing a
failed image must call `gw_dlopen_begin_load_rollback` first. This revokes
the initialization thread's admission and checks for outstanding borrows.
On failure, retain the image and any published entries and report the error.
A successfully authorized rollback still returns a failed open.

## Concurrency and close

Pair `gw_dlopen_scope_enter/leave` while executing module code or servicing synchronous callbacks. Scopes belong to the current Host thread and must return there before exit. Failed enter has no matching leave; recursion returns each count. Closing any held ancestor returns GW_E_BUSY before CLOSING, without teardown/quarantine. Find automatically scopes transport lookup but does not permanently pin its returned entry.

`gw_dlopen_enter/leave` supplies transferable lifetime pins, not execution ownership. Borrow kinds are accounted separately. scope_leave on stale, unheld or another thread's scope returns zero unchanged. A pin holder closing its own target still waits; return it first or arrange another thread's return. Pins do not prevent self-wait.

Holding any execution scope while closing a target with active scopes/pins returns BUSY. Unborrowed targets may close; scope-free lifecycle threads may wait. BUSY schedules no retry. Leave the callback/scope before closing; do not spin inside it.

An allowed close blocks new borrows, waits for existing returns and calls transport unload. There is no full wait graph or automatic tracking of background work/cached entries. Caller duties cover pin-only cycles, teardown and arbitrary waits; see [execution scopes](EXECUTION_SCOPES.md).

Stop returns busy while modules are loading, live or closing, or an open
or close probe still uses the transport. A blocked close probe keeps this
lease even if another thread closes the last image. All observer events,
including reservation failures, run under the module lock. Observers must
return promptly and cannot call back into the loader. After successful
stop, the caller can release the configuration contexts. Error objects
belong to the caller, and paths and symbols are borrowed for the call.

## Unrecoverable cleanup

When transport cannot confirm rollback/unload safety, call `gw_dlopen_quarantine()`. It is irreversible, observable through `gw_dlopen_is_quarantined()`, and does not kill the process. Stop using the Guest bridge and discard its process; no same-process reconfiguration/recovery.

After quarantine, Guest open/find/close, activate/configure/stop return GW_ERROR/GW_E_QUARANTINED and enter rejects borrows. Waiting closers wake and exit without teardown. Failed transactions retain LOADING/CLOSING slots/resources without handle reuse; old borrows may leave. Ordinary platform handles may still PASS; GNU files never fall back to bionic.

Transport must retain images, entries and contexts possibly referenced by VM/Guest threads. Quarantine is not a sandbox, background-thread termination or call cancellation; synchronization duties remain.

## Validation

CTest loader_contract covers transactions/generations/busy close/stop; execution_scopes covers ancestors, recursion, 64-module borrows, ownership, pin/scope separation and cross-thread close; close_waits covers two/three-thread cycles, pin waits and unborrowed targets; quarantine_0..3 covers failed load/close, waiting pin/scope closers, terminal quarantine and retention. These do not independently establish dual libc. Run the metadata fixtures directly:

```sh
python3 tests/elf_route.py --output build/elf-route.json
```

Pass `--libraries /path/to/test-dsos` to add real ELF artifacts, and set `GW_ABI=arm64-v8a` for ARM64 inputs. Zig safety checks cover classification and ASan/UBSan apply to the C harness. Integration hosts validate Guest execution and lifecycle.

### Optional Linux dual-libc test

Run from the repository root with `CORE_CMAKE_DIR` set to the target's installed directory containing `GlibcWorkerCoreConfig.cmake`. Supplying `GW_ROUTE_TEST_LOADER` enables this test. Its directory must contain the matching `libc.so.6` and `libm.so.6`.

```sh
runtime=$(python3 core/scripts/build-domain-runtime.py --abi x86_64)
out=bionic-dlopen/build/route-runtime
cmake -S bionic-dlopen -B "$out" -DBUILD_TESTING=ON \
  -DGlibcWorkerCore_DIR="$CORE_CMAKE_DIR" \
  -DGW_ROUTE_TEST_LOADER="$runtime/ld-linux-x86-64.so.2"
cmake --build "$out" --target route_runtime_host
ctest --test-dir "$out" --no-tests=error -R '^explicit_guest_dependency_runtime$' --output-on-failure
```

The same test passed on native x86_64 Linux and GNU/Linux AArch64 under QEMU user mode. For the latter, use a separate Linux AArch64 cross-build with its matching core install, `--abi arm64-v8a`, `ld-linux-aarch64.so.1`, and `CMAKE_CROSSCOMPILING_EMULATOR='qemu-aarch64;-L;/usr/aarch64-linux-gnu'` (adjust the GNU sysroot for your toolchain).

The unmarked entry returns `GW_PASS` in AUTO and stays loaded through the platform loader. Four explicit `GW_OPEN_GUEST` cycles open the same file under the separate GNU loader, verify the entry, helper and `cos` provider by device and inode, call the function, and close all three Guest images. Each retired handle is rejected while the Host entry remains callable. This covers the public C path with a test transport in one Linux process. Android VM and launcher integration have separate tests.
