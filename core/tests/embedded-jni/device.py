"""Run Snappy loader controls and bundled JNI overloads in fresh Android installations."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "arm64-carrier/embedded-hotspot"))
from artifact import NATIVES
from jre import BAMBOO_JRES, DEFAULT_JRE, JRE_NAMES, profile_for
from run import Device

PACKAGE = "dev.glibcworker.embeddedload"
NATIVE_ARCH = {"arm64-v8a": "aarch64", "x86_64": "x86_64"}
WAIT_SYSCALLS = {"arm64-v8a": ("98", "73"), "x86_64": ("202", "271")}
BORROWED_TLS_MODELS = ["gd", "tlsdesc-static", "tlsdesc-dynamic"]
CARRIER_FAULTS = {
    "segv": 11,
    "bus": 7,
    "ill": 4,
    "trap": 5,
    "fpe": 8,
    "sys": 31,
}
WORKER_MODES = (
    "worker-pinned",
    "worker-pthread-exit",
    "worker-unpinned",
    "worker-async",
)
CODEC_MODES = ("zstd", "lz4")
ERRORS = (OSError, RuntimeError, ValueError, subprocess.SubprocessError)
WORK = (
    "decoded=7 exception=java.io.IOException error=FAILED_TO_UNCOMPRESS(5) "
    "callback=SnappyNative.throw_error retry=7"
)
COUNTERS = (
    "distinct_vms=1 loads=1 finds=7 calls=3/2/3 exceptions=1 tls_checks=16 "
    "finished=1 unloads=1 active=0 peak=1"
)


def started_pid(raw, nonce, mode):
    match = re.findall(
        rf"^INSTRUMENTATION_STATUS: art_begin=ART_BEGIN nonce={nonce} "
        rf"mode={mode} pid=([1-9][0-9]*)$",
        raw,
        re.MULTILINE,
    )
    if len(match) != 1:
        raise ValueError("Expected one ART start with this nonce and mode")
    return int(match[0])


def verify_private_wait(pid, carrier, logs, abi):
    waits = re.findall(
        rf"\bJVM_PRIVATE_WAIT pid={pid} tid={carrier} name=(\w+) syscall=(\d+) "
        r"baseline_ms=([1-9][0-9]*) elapsed_ms=([1-9][0-9]*) observed=1$",
        logs,
        re.MULTILINE,
    )
    futex, ppoll = WAIT_SYSCALLS[abi]
    if [(name, syscall) for name, syscall, _, _ in waits] != [
        ("sleep", futex),
        ("monitor", futex),
        ("latch", futex),
        ("socket", ppoll),
    ]:
        raise ValueError("Missing interrupted JVM private waits")

    raw_socket = re.findall(
        rf"\bHOST_SOCKET_WAIT pid={pid} tid={carrier} adapted=0 result=-1 "
        r"errno=4 elapsed_ms=([1-9][0-9]*) observed=1$",
        logs,
        re.MULTILINE,
    )
    adapted_socket = re.findall(
        rf"\bHOST_SOCKET_WAIT pid={pid} tid={carrier} adapted=1 result=0 "
        r"errno=\d+ elapsed_ms=([1-9][0-9]*) observed=1$",
        logs,
        re.MULTILINE,
    )
    if len(raw_socket) != 1 or len(adapted_socket) != 1:
        raise ValueError("Missing native EINTR and adapted socket timeout")

    return {
        "jvm_private_waits": {
            name: {
                "syscall": int(syscall),
                "baseline_ms": int(base),
                "elapsed_ms": int(elapsed),
            }
            for name, syscall, base, elapsed in waits
        },
        "native_socket_eintr_ms": int(raw_socket[0]),
        "adapted_socket_timeout_ms": int(adapted_socket[0]),
    }


def verify_result(row, raw, logs):
    if (
        row["observer"]["timed_out"]
        or row["observer"]["exit_code"] != 0
        or row["observer"]["result_codes"] != [-1]
    ):
        raise ValueError("Expected one successful instrumentation completion")
    pid, nonce, mode = row["pid"], row["nonce"], row["mode"]
    abi = row["abi"]
    arch = NATIVE_ARCH[abi]
    lines = [
        line
        for line in raw.splitlines()
        if line.startswith("INSTRUMENTATION_RESULT: embedded=")
    ]
    prefix = (
        f"INSTRUMENTATION_RESULT: embedded=nonce={nonce} pid={pid} art_tid="
    )
    if mode in WORKER_MODES:
        return verify_worker(row, lines, logs, prefix)
    if mode in CODEC_MODES:
        return verify_codec(row, lines, logs, prefix)

    work, counters = WORK, COUNTERS
    if mode == "bundled":
        work += (
            f" resource=Linux/{arch} extracted_sha256="
            + NATIVES[arch][1]
            + " heap=7/7 direct=7/7 overload_exceptions=2 roundtrips=257/1048576"
        )
        if row["linux_resource"]:
            work += f" selected={arch}"
        counters = (
            "distinct_vms=1 loads=1 finds=4095 calls=3/2/3/3/5/4/2/3/5/4/2/2 "
            "exceptions=3 tls_checks=76 finished=1 unloads=1 active=0 peak=1"
        )
        if (
            row.get("carrier_java")
            or row.get("carrier_wait")
            or row.get("carrier_compat")
            or row.get("carrier_recovery")
        ):
            counters = (
                "distinct_vms=1 loads=1 finds=4095 calls=4/2/3/3/5/4/2/3/5/4/2/2 "
                "exceptions=4 tls_checks=78 finished=1 unloads=1 active=0 peak=1"
            )
    pattern = (
        re.escape(prefix)
        + r"([1-9][0-9]*) "
        + re.escape(f"mode={mode} {work} carrier_tid=")
        + r"([1-9][0-9]*) cleanup_tid=([1-9][0-9]*) "
        + re.escape(counters)
        + r" resident=([01]) stale=1 errors=0"
        + (
            r" owner_calls=16 owner_tid=([1-9][0-9]*) owner_x18=([0-9]+)"
            if mode == "bundled"
            else r" owner_calls=0 owner_tid=(0) owner_x18=(0)"
        )
        + r" ie=1 le=1 dynamic_tls=3"
    )
    result = re.fullmatch(pattern, lines[0]) if len(lines) == 1 else None
    if not result:
        raise ValueError(
            "Unexpected nonce, mode, Snappy result or Guest lifecycle counters"
        )
    art_tid, carrier, cleanup, resident, owner_tid, x18 = map(
        int, result.groups()
    )
    if mode == "bundled" and (
        owner_tid in {art_tid, carrier, cleanup}
        or (not 2 <= x18 <= 16 if abi == "arm64-v8a" else x18 != 0)
    ):
        raise ValueError("Missing GNU owner execution or x18 clobber evidence")
    if len({art_tid, carrier, cleanup}) != 3:
        raise ValueError(
            "Expected independent ART, workload and cleanup threads"
        )

    signal = {}
    if row["carrier_signal"]:
        captured = re.findall(
            rf"\bCARRIER_SIGNAL pid={pid} tid={carrier} pc=([1-9a-f][0-9a-f]*) "
            r"tp=1 platform=1 errno=1 mask=1 altstack=1 host_winch=2 reply=83$",
            logs,
            re.MULTILINE,
        )
        if len(captured) != 1:
            raise ValueError("Missing Guest signal over interrupted Host code")
        signal = {"interrupted_host_pc": "0x" + captured[0]}
    if row.get("carrier_java"):
        java_mode = row["carrier_java"]
        captured = re.findall(
            rf"\bCARRIER_JAVA pid={pid} tid={carrier} mode={java_mode} pc=([1-9a-f][0-9a-f]*) "
            r"code=([1-9a-f][0-9a-f]*)-([1-9a-f][0-9a-f]*) checksum=([0-9a-f]{16}) "
            r"tp=1 platform=1 errno=1 mask=1 altstack=1 host_winch=2 guest_jni=1 reply=83$",
            logs,
            re.MULTILINE,
        )
        if len(captured) != 1:
            raise ValueError("Missing Guest delivery during Java execution")
        pc, begin, end, checksum = captured[0]
        if not int(begin, 16) <= int(pc, 16) < int(end, 16):
            raise ValueError(
                "Signal frame PC is outside the reported Java code"
            )
        if checksum != "b5d68e358b1e759e":
            raise ValueError("Unexpected Java computation after Guest delivery")
        signal = {
            "interrupted_java_pc": "0x" + pc,
            "java_code_range": ["0x" + begin, "0x" + end],
            "java_checksum": checksum,
            "post_signal_guest_jni": True,
        }
    if row.get("carrier_wait"):
        marker = (
            f"CARRIER_WAIT pid={pid} tid={carrier} cases=22 guest=16 host=13 "
            "readiness=3 guest_jni=1 reply=83"
        )
        if logs.count(marker) != 1:
            raise ValueError(
                "Missing Host wait recovery and native EINTR evidence"
            )
        signal = {
            "host_wait_cases": 22,
            "hidden_guest_deliveries": 16,
            "visible_host_deliveries": 13,
            "readiness_returns": 3,
            "post_signal_guest_jni": True,
            **verify_private_wait(pid, carrier, logs, abi),
        }
    if row.get("carrier_compat") or row.get("carrier_recovery"):
        marker = (
            f"CARRIER_SIGNAL_IO pid={pid} tid={carrier} pending=1 sigwait=1 "
            "sigwaitinfo=1 sigtimedwait=1 sigsuspend=1 fd_ready=3 "
            "read_eintr=1 read_restart=1 poll_eintr=1 host_mask=1"
        )
        if logs.count(marker) != 1:
            raise ValueError(
                "Missing Guest signal wait and descriptor evidence"
            )
        row["guest_signal_io"] = {
            "consuming_waits": ["sigwait", "sigwaitinfo", "sigtimedwait"],
            "sigsuspend": True,
            "readiness": ["poll", "select", "epoll"],
            "signalfd_restart": True,
            "signalfd_eintr": True,
            "poll_eintr_with_sa_restart": True,
            "host_kernel_mask_preserved": True,
        }
    if row.get("carrier_compat"):
        marker = (
            f"CARRIER_COMPAT pid={pid} tid={carrier} directed=3 queued=1 "
            "native_jumps=2 host_context_rejected=1 read_restart=2 "
            "raw_ppoll_eintr=1 process=4 process_rt=3 process_host=1 "
            "guest_jni=1 reply=83"
        )
        if logs.count(marker) != 1:
            raise ValueError(
                "Missing native wait, nonlocal or Guest queue evidence"
            )
        signal = {
            "directed_signals": 3,
            "verified_rt_payloads": 1,
            "native_jumps": 2,
            "rejected_host_context": True,
            "native_read_restarts": 2,
            "raw_ppoll_eintr": True,
            "guest_process_deliveries": 4,
            "ordered_process_realtime": 3,
            "native_host_process_deliveries": 1,
            "post_signal_guest_jni": True,
        }
    if row.get("carrier_recovery"):
        marker = (
            f"CARRIER_RECOVERY pid={pid} tid={carrier} native=2 managed=24 "
            "cancelled=2 normal=13 parked=2 suspended=2 overlap_rejected=2 variants=12 "
            "finally_pairs=45 jni_release=28 monitors=47 "
            "process_batches=2 guest_jni=1 reply=83"
        )
        if logs.count(marker) != 1:
            raise ValueError("Missing JNI and managed recovery evidence")
        signal = {
            "native_recoveries": 2,
            "managed_recoveries": 24,
            "cancelled_recoveries": 2,
            "normal_returns": 13,
            "detached_swap_cases": 2,
            "suspended_guest_frame_resumptions": 2,
            "inner_and_outer_java_continuations": 19,
            "overlapping_swap_rejections": 2,
            "jni_call_variants": 12,
            "java_finally_pairs": 45,
            "jni_release_batches": 28,
            "jni_resources_released": 84,
            "monitor_reacquisitions": 47,
            "guest_process_signal_batches": 2,
            "post_signal_guest_jni": True,
        }
    if row["carrier_fault"]:
        number = CARRIER_FAULTS[row["carrier_fault"]]
        captured = re.findall(
            rf"\bCARRIER_FAULT pid={pid} tid={carrier} signum={number} "
            r"pc=([1-9a-f][0-9a-f]*) source=(native-fault|self-queued-control) "
            r"guest=1 host=1 external=1 restored=1 reply=83$",
            logs,
            re.MULTILINE,
        )
        if len(captured) != 1:
            raise ValueError(
                "Missing synchronous Guest/Host fault chain result"
            )
        pc, source = captured[0]
        if source != "native-fault" and not (
            abi == "arm64-v8a" and row["carrier_fault"] == "fpe"
        ):
            raise ValueError("Expected a kernel-generated synchronous fault")
        signal = {
            "guest_fault_pc": "0x" + pc,
            "fault_signum": number,
            "fault_source": source,
            "kernel_fault_verified": source == "native-fault",
        }
        if abi == "arm64-v8a" and row["carrier_fault"] == "fpe":
            capabilities = re.findall(
                rf"\bCARRIER_FPE_CAPS pid={pid} tid={carrier} ioe=([01]) ioc=([01])$",
                logs,
                re.MULTILINE,
            )
            expected = ("1", "0") if source == "native-fault" else ("0", "1")
            if capabilities != [expected]:
                raise ValueError("Missing ARM64 floating-point trap capability")
            signal["fpcr_invalid_trap"] = expected[0] == "1"
            signal["fpsr_invalid_status"] = expected[1] == "1"
        if row["carrier_fault"] == "bus":
            downstream = re.findall(
                rf"\bHOTSPOT_FAULT pid={pid} tid={carrier} signum=7 handled=1 downstream=([01])$",
                logs,
                re.MULTILINE,
            )
            if len(downstream) != 1:
                raise ValueError("Missing recovered HotSpot mapping fault")
            signal["hotspot_bus_recovered"] = True
            signal["hotspot_bus_host_witness"] = downstream[0] == "1"
        if re.search(r"Warning: SIG\w+ handler modified", logs):
            raise ValueError("HotSpot detected a replaced VM handler")

    entry = 2 if mode == "logical" else 1
    expected = (
        f"LOAD_ENTRY pid={pid} tid={carrier} entry={entry} expected={entry}"
    )
    observed = re.findall(r"\bLOAD_ENTRY [^\r\n]*", logs)
    if observed != [expected]:
        raise ValueError(
            f"Expected exactly one {mode} load on the workload carrier"
        )

    image = {}
    if mode == "bundled":
        basename = r"snappy-[\w.]+-[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}-libsnappyjava\.so"
        extracted = re.findall(
            rf"EXTRACTED_IMAGE pid={pid} tid={carrier} name=({basename}) "
            r"extracted_dev=(\d+) extracted_ino=(\d+) installed_dev=(\d+) installed_ino=(\d+)$",
            logs,
            re.MULTILINE,
        )
        if len(extracted) != 1 or extracted[0][1:3] == extracted[0][3:5]:
            raise ValueError(
                "Expected a newly extracted release DSO with its own inode"
            )
        name, ex_dev, ex_ino, apk_dev, apk_ino = extracted[0]
        image = {
            "extracted_file": name,
            "extracted_dev_ino": [int(ex_dev), int(ex_ino)],
            "installed_dev_ino": [int(apk_dev), int(apk_ino)],
        }

    art_vm, hotspot, heap_tag = vm_identity(row, logs, carrier)
    for operation, tid in (("install", carrier), ("restore", cleanup)):
        marker = (
            f"VM_ADAPTER pid={pid} tid={tid} hotspot={hotspot} "
            f"operation={operation} status=1 code=0 diagnostic="
        )
        if logs.count(marker) != 1:
            raise ValueError(
                f"Missing successful JRE adapter {operation} for this VM"
            )

    family = profile_for(row["artifact"])["family"]
    named_lock = family == 6
    lock = "NAME_LOCK" if named_lock else "MONITOR"
    marker = f"VM_UNLOAD_{lock} pid={pid} tid={cleanup} hotspot={hotspot} "
    entered = marker + "stage=entered"
    restored = f"VM_ADAPTER pid={pid} tid={cleanup} hotspot={hotspot} operation=restore "
    exited = marker + "stage=exited status=0"
    if not (
        logs.count(entered) == logs.count(exited) == 1
        and logs.index(entered) < logs.index(restored) < logs.index(exited)
    ):
        raise ValueError(
            "Expected the JRE unload lock to enclose adapter restore"
        )
    return {
        **image,
        **signal,
        "art_tid": art_tid,
        "carrier_tid": carrier,
        "cleanup_tid": cleanup,
        "art_vm": art_vm,
        "hotspot_vm": hotspot,
        "vm_unload_lock": {1: "vector-monitor", 6: "library-name"}.get(
            family, "set-monitor"
        ),
        "tagged_host_allocation": heap_tag == "1",
        "load_entry": entry,
        "resident": resident,
        "owner_tid": owner_tid,
        "owner_x18_changes": x18,
        "borrowed_tls_models": BORROWED_TLS_MODELS,
        "fixed_tls": {"ie": True, "le": True},
        "result": lines[0][len("INSTRUMENTATION_RESULT: embedded=") :],
    }


def vm_identity(row, logs, carrier):
    pid, artifact, jit = row["pid"], row["artifact"], row["jit"]
    family = profile_for(artifact)["family"]
    vms = re.findall(
        rf"VM_CREATED pid={pid} tid={carrier} art=(0x[0-9a-f]+) hotspot=(0x[0-9a-f]+) "
        rf"family={family} jre={re.escape(artifact)} jit={jit} heap_tag=([01])\s*$",
        logs,
        re.MULTILINE,
    )
    if len(vms) != 1:
        raise ValueError("Missing matching release HotSpot JRE startup")
    art, hotspot, heap_tag = vms[0]
    if min(int(v, 16) for v in (art, hotspot)) == 0 or art == hotspot:
        raise ValueError("Expected two distinct nonzero VM handles")
    return art, hotspot, heap_tag


def verify_codec(row, lines, logs, prefix):
    pid, mode = row["pid"], row["mode"]
    pattern = (
        re.escape(prefix)
        + rf"([1-9][0-9]*) mode={mode} roundtrip_bytes=4096 compressed_bytes=([0-9]+) "
        + r"carrier_tid=([1-9][0-9]*) cleanup_tid=0 distinct_vms=1 loads=2 .* "
        + r"finished=1 unloads=2 active=0 peak=1 resident=0 stale=1 errors=0 .*"
    )
    result = re.fullmatch(pattern, lines[0]) if len(lines) == 1 else None
    if not result:
        raise ValueError("Expected a same-process codec reload and two unloads")
    art_tid, compressed, carrier = map(int, result.groups())
    if art_tid == carrier or not 0 < compressed < 4096:
        raise ValueError("Unexpected codec carrier identity or compressed size")

    art_vm, hotspot, heap_tag = vm_identity(row, logs, carrier)
    entry = 3 if mode == "zstd" else 4
    route = f"LOAD_ENTRY pid={pid} tid={carrier} entry={entry} expected={entry}"
    if logs.count(route) != 2:
        raise ValueError("Missing automatic System.load from the original JAR")
    images = re.findall(
        rf"EXTRACTED_IMAGE pid={pid} tid={carrier} name=([^ ]+) "
        r"extracted_dev=\d+ extracted_ino=\d+ installed_dev=\d+ installed_ino=\d+",
        logs,
    )
    filename = (
        r"libzstd-jni-1\.5\.7-6[0-9]+\.so"
        if mode == "zstd"
        else r"liblz4-java-[0-9]+\.so"
    )
    if (
        len(set(images)) != 2
        or len(images) != 2
        or not all(re.fullmatch(filename, name) for name in images)
    ):
        raise ValueError("Expected two distinct JAR-extracted release images")

    calls, owner_calls = (5, 2) if mode == "zstd" else (3, 0)
    retired = re.findall(
        rf"CODEC_RETIRED pid={pid} tid={carrier} mode={mode} round=([12]) "
        rf"handle=(\d+) ticket=(\d+) closer=(\d+) calls={calls} "
        rf"owner_calls={owner_calls} owner_tid=(\d+) resident=0 stale=1$",
        logs,
        re.MULTILINE,
    )
    if [int(cycle[0]) for cycle in retired] != [1, 2]:
        raise ValueError("Missing both native retirement acknowledgements")
    first, second = (list(map(int, cycle)) for cycle in retired)
    if (
        first[1] == second[1]
        or not 0 < first[2] < second[2]
        or any(cycle[3] in (0, carrier, art_tid) for cycle in (first, second))
    ):
        raise ValueError(
            "Expected a fresh module and carrier ticket after unload"
        )
    if (
        mode == "zstd"
        and (first[4] != second[4] or first[4] in (0, carrier, art_tid))
    ) or (mode == "lz4" and (first[4] or second[4])):
        raise ValueError("Unexpected native GNU owner use")

    return {
        "art_tid": art_tid,
        "carrier_tid": carrier,
        "art_vm": art_vm,
        "hotspot_vm": hotspot,
        "tagged_host_allocation": heap_tag == "1",
        "extracted_images": images,
        "handles": [first[1], second[1]],
        "carrier_tickets": [first[2], second[2]],
        "compressed_bytes": compressed,
        "roundtrip_bytes": 4096,
        "jni_calls_per_cycle": calls,
        "owner_tid": first[4],
        "result": lines[0][len("INSTRUMENTATION_RESULT: embedded=") :],
    }


def verify_worker(row, lines, logs, prefix):
    pinned = row["mode"] != "worker-unpinned"
    order = "closing" if pinned else "stale"
    asynchronous = row["mode"] == "worker-async"
    count = 2 if asynchronous else 1
    pattern = (
        re.escape(prefix)
        + r"([1-9][0-9]*) "
        + f"mode={row['mode']} "
        + r"worker_tid=([1-9][0-9]*) callback_tid=([1-9][0-9]*) "
        + f"reply=83 before_callback={order} worker_joined=1 image_released=1 "
        + f"pin_auto={int(pinned)} key_dtor=1 guest_winch={count} "
        + f"host_winch={count} async={int(asynchronous)} "
        + r"carrier_tid=([1-9][0-9]*) cleanup_tid=([1-9][0-9]*) "
        + "distinct_vms=1 loads=1 finds=0 calls=0/0/0 exceptions=0 tls_checks=0 "
        + f"finished=1 unloads=1 active=0 peak=1 resident={int(not pinned)} "
        + "stale=1 errors=0 owner_calls=0 owner_tid=0 owner_x18=0 ie=1 le=1 dynamic_tls=3"
    )
    result = re.fullmatch(pattern, lines[0]) if len(lines) == 1 else None
    if not result:
        raise ValueError("Unexpected GNU worker result or image close order")
    art_tid, worker, callback, carrier, closer = map(int, result.groups())
    if len({art_tid, worker, callback, carrier, closer}) != 5:
        raise ValueError("Expected distinct ART, GNU worker and bionic threads")

    art_vm, hotspot, heap_tag = vm_identity(row, logs, carrier)
    return {
        "art_tid": art_tid,
        "art_vm": art_vm,
        "hotspot_vm": hotspot,
        "tagged_host_allocation": heap_tag == "1",
        "carrier_tid": carrier,
        "worker_tid": worker,
        "callback_tid": callback,
        "closer_tid": closer,
        "before_callback": order,
        "image_ref_during_close": not pinned,
        "automatic_pin": pinned,
        "pthread_exit": row["mode"] == "worker-pthread-exit",
        "key_destructor": True,
        "directed_guest_winch": True,
        "host_winch": True,
        "guest_async_handlers": count if asynchronous else 0,
        "host_handler_count": count,
        "borrowed_tls_models": BORROWED_TLS_MODELS,
        "result": lines[0][len("INSTRUMENTATION_RESULT: embedded=") :],
    }


def await_log_end(capture, logger, marker):
    deadline = time.monotonic() + 3
    fd = capture.fileno()
    while logger.poll() is None and time.monotonic() < deadline:
        size = os.fstat(fd).st_size
        if marker in os.pread(fd, 65536, max(0, size - 65536)):
            return
        time.sleep(0.03)


def exercise(device, row, directory, timeout, *, resume_activity=None):
    mode, nonce = row["mode"], row["nonce"]
    since = device.run("shell", "date", "+%s") + ".000"
    if not re.fullmatch(r"[0-9]{9,12}\.000", since):
        raise ValueError("Device clock inaccessible")
    command = [
        "shell",
        "am",
        "instrument",
        "-w",
        "-r",
        "-e",
        "mode",
        mode,
        "-e",
        "nonce",
        nonce,
        PACKAGE + "/.Runner",
    ]
    if row["linux_resource"]:
        command[-1:-1] = ["-e", "linux-resource", "true"]
    if row["carrier_signal"]:
        command[-1:-1] = ["-e", "carrier-signal", "true"]
    if row.get("carrier_java"):
        command[-1:-1] = ["-e", "carrier-java", row["carrier_java"]]
    if row.get("carrier_wait"):
        command[-1:-1] = ["-e", "carrier-wait", "true"]
    if row.get("carrier_compat"):
        command[-1:-1] = ["-e", "carrier-compat", "true"]
    if row.get("carrier_recovery"):
        command[-1:-1] = ["-e", "carrier-recovery", "true"]
    if row["carrier_fault"]:
        command[-1:-1] = [
            "-e",
            "carrier-fault",
            str(CARRIER_FAULTS[row["carrier_fault"]]),
        ]
    output = directory / (mode + ".instrumentation.txt")
    log_options = [
        "-b",
        "main",
        "-b",
        "crash",
        "-v",
        "threadtime,usec",
        "GWEmbedded:I",
        "GWSnappyVM:I",
        "GWHotSpot:I",
        "libc:F",
        "*:S",
    ]
    # Capture evidence while the app runs. A busy device can discard its
    # main buffer entries before instrumentation returns.
    with tempfile.TemporaryFile() as capture:
        with subprocess.Popen(
            device.prefix + ["logcat", "-T", since, *log_options],
            stdout=capture,
            stderr=subprocess.STDOUT,
        ) as logger:
            try:
                row["observer"] = device.instrument(
                    command, output, timeout, resume_activity=resume_activity
                )
                raw = output.read_text(errors="replace")
                row["pid"] = started_pid(raw, nonce, mode)
                complete = row["observer"]["result_codes"] == [-1]
                finished = f"GWEmbedded: pid={row['pid']} mode={mode} "
                if complete:
                    # The app logs its final counters before reporting success.
                    # Wait for this record to reach the live reader.
                    await_log_end(capture, logger, finished.encode())
            finally:
                logger.terminate()

        capture.seek(0)
        pid = str(row["pid"]).encode()
        lines = [
            line for line in capture if line.split(maxsplit=3)[2:3] == [pid]
        ]
    logs = b"".join(lines).decode(errors="replace").rstrip("\n")
    if complete and finished not in logs:
        # The live reader can miss records while instrumentation completes.
        # Check the PID and nonce independently of the reader's time filter.
        dump = device.run(
            "logcat",
            "-d",
            f"--pid={row['pid']}",
            *log_options,
            check=False,
            timeout=10,
        )
        start = (
            f"GWEmbedded: ART_BEGIN nonce={nonce} mode={mode} pid={row['pid']}"
        )
        if start in dump and finished in dump:
            logs = dump

    logfile = directory / (mode + ".log")
    logfile.write_text(logs + "\n")
    row["pid_log"] = logfile.name
    if complete and finished not in logs:
        raise ValueError("Instrumentation finished without a complete PID log")

    row.update(verify_result(row, raw, logs))


def installed_run(device, apk, sha, row, directory, timeout, resume_activity):
    installed = False
    try:
        listed = device.run(
            "shell", "pm", "list", "packages", PACKAGE
        ).splitlines()
        if "package:" + PACKAGE in listed:
            raise ValueError("Dedicated package already installed")
        result = device.run(
            "install",
            "--no-incremental",
            "--no-streaming",
            "-t",
            str(apk),
            timeout=175,
        )
        if "Success" not in result.splitlines():
            raise ValueError(f"APK installation not confirmed: {result}")
        installed = True
        row["installed_sha256"] = device.installed_sha()
        if row["installed_sha256"] != sha:
            raise ValueError("Installed base.apk differs from local APK")
        exercise(
            device, row, directory, timeout, resume_activity=resume_activity
        )
        row["status"] = "PASS"
    except ERRORS as error:
        row["error"] = str(error)
    finally:
        if installed:
            try:
                if device.installed_sha() != sha:
                    raise ValueError("Package changed, cannot verify ownership")
                if device.run("uninstall", PACKAGE) != "Success":
                    raise ValueError("Uninstall not confirmed")
                row["cleanup"] = "uninstalled"
            except ERRORS as error:
                row["status"] = "FAIL"
                row["cleanup"] = str(error)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", choices=NATIVE_ARCH, default="arm64-v8a")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--apk", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument(
        "--mode",
        choices=[
            "absolute",
            "logical",
            "bundled",
            "both",
            "all",
            "workers",
            *CODEC_MODES,
            *WORKER_MODES,
        ],
        default="all",
    )
    parser.add_argument("--adb", default="adb")
    parser.add_argument(
        "--artifact",
        choices=JRE_NAMES,
        help="Reviewed JRE artifact matching the requested ABI",
    )
    parser.add_argument("--jit-stress", action="store_true")
    carrier = parser.add_mutually_exclusive_group()
    carrier.add_argument("--carrier-signal", action="store_true")
    carrier.add_argument("--carrier-wait", action="store_true")
    carrier.add_argument("--carrier-compat", action="store_true")
    carrier.add_argument("--carrier-recovery", action="store_true")
    carrier.add_argument(
        "--carrier-java",
        choices=["compiled", "interpreted"],
        nargs="?",
        const="compiled",
    )
    carrier.add_argument("--carrier-fault", choices=CARRIER_FAULTS)
    parser.add_argument(
        "--linux-resource",
        action=argparse.BooleanOptionalAction,
        help="Select the packaged Linux JNI resource",
    )
    parser.add_argument("--timeout", type=int, default=100)
    parser.add_argument(
        "--resume-frozen-start",
        action="store_true",
        help="bring the test activity forward if its startup is frozen",
    )
    args = parser.parse_args()
    artifact_id = args.artifact or DEFAULT_JRE.get(args.abi)
    if not artifact_id:
        parser.error("Specify a reviewed JRE with --artifact for this ABI")
    if profile_for(artifact_id)["abi"] != args.abi:
        parser.error("The JRE artifact must match --abi")
    if args.timeout <= 0:
        parser.error("timeout must be positive")
    if (
        args.carrier_signal
        or args.carrier_java
        or args.carrier_fault
        or args.carrier_wait
        or args.carrier_compat
        or args.carrier_recovery
    ) and args.mode != "bundled":
        parser.error("Carrier probes require --mode bundled")
    jit = "stress" if args.jit_stress else "tiered"
    if args.carrier_java == "interpreted":
        jit = "interpreted"
    linux_resource = args.linux_resource
    if linux_resource is None:
        linux_resource = artifact_id in BAMBOO_JRES or args.abi == "x86_64"

    with args.apk.open("rb") as source:
        sha = hashlib.file_digest(source, "sha256").hexdigest()
    directory = args.output / uuid.uuid4().hex
    directory.mkdir(parents=True)
    device = Device(args.adb, args.serial, PACKAGE)
    if device.run("shell", "getprop", "ro.product.cpu.abi") != args.abi:
        parser.error("The selected device must match --abi")
    summary = {
        "apk_sha256": sha,
        "package": PACKAGE,
        "serial": args.serial,
        "runs": [],
    }
    modes = ["absolute", "logical"] if args.mode == "both" else [args.mode]
    if args.mode == "all":
        modes = ["bundled", "absolute", "logical"]
    if args.mode == "workers":
        modes = WORKER_MODES
    pids = set()
    print(f"Evidence: {directory}", flush=True)
    activity = (
        PACKAGE + "/.Runner$Foreground" if args.resume_frozen_start else None
    )
    for mode in modes:
        row = {
            "mode": mode,
            "nonce": uuid.uuid4().hex,
            "artifact": artifact_id,
            "abi": args.abi,
            "jit": jit,
            "linux_resource": linux_resource and mode == "bundled",
            "carrier_signal": args.carrier_signal,
            "carrier_java": args.carrier_java,
            "carrier_wait": args.carrier_wait,
            "carrier_compat": args.carrier_compat,
            "carrier_recovery": args.carrier_recovery,
            "carrier_fault": args.carrier_fault,
            "status": "FAIL",
            "cleanup": "not installed",
        }
        summary["runs"].append(row)
        installed_run(
            device, args.apk, sha, row, directory, args.timeout, activity
        )
        if row.get("pid") in pids:
            row.update(
                status="FAIL",
                error="Different runs reported the same process ID",
            )
        if "pid" in row:
            pids.add(row["pid"])
        (directory / "results.json").write_text(
            json.dumps(summary, indent=2) + "\n"
        )
        print(
            f"{mode} {row['status']} cleanup={row['cleanup']} pid={row.get('pid')}",
            flush=True,
        )
        if row["cleanup"] != "uninstalled":
            break
    return int(
        len(summary["runs"]) != len(modes)
        or any(row["status"] != "PASS" for row in summary["runs"])
    )


if __name__ == "__main__":
    raise SystemExit(main())
