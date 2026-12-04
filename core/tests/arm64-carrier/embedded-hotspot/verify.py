"""Validate one run's evidence from filtered or threadtime Android logcat."""

import argparse
import json
import re
from pathlib import Path


def event_lines(lines):
    """Order logcat records by their device timestamps, keeping ties stable."""
    records = []
    for line in lines:
        if "GWDualVM: " not in line:
            continue
        fields = line.split(maxsplit=2)
        if len(fields) < 3 or not re.fullmatch(r"\d\d-\d\d", fields[0]):
            return lines
        records.append((fields[0], fields[1], line))

    # Plain fixtures have no logcat envelope. A capture crossing a date change
    # keeps transport order, since threadtime omits the year.
    if not records or len({day for day, _, _ in records}) != 1:
        return lines
    return [row[2] for row in sorted(records, key=lambda row: row[1])]


def phase_evidence(lines, evidence, guest, destroy, reduced):
    """Reconstruct the initial/current actions from the recorded raw words."""
    pid = evidence["ART_BEGIN"]["pid"]
    tid = evidence["HOTSPOT_START"]["tid"]
    if evidence["ART_BEGIN"].get("xrs") != str(reduced).lower() or evidence[
        "HOTSPOT_START"
    ].get("xrs") != str(int(reduced)):
        raise ValueError("Wrong JNI invocation mode")
    expected = [
        "vm_created",
        *(["guest_opened"] if guest else []),
        "payload_returned",
    ]
    if destroy:
        expected += ["pre_destroy", "post_destroy"]
    stages = {}
    initial = {}
    current = {}
    changes = {}
    for line in lines:
        event = re.search(r"\b(ACTION_CHANGE|ACTION_PHASE) ", line)
        if not event:
            continue
        data = dict(re.findall(r"(\w+)=([^\s]+)", line[event.end() :]))
        if data.get("pid") != pid:
            raise ValueError("Signal evidence PID mismatch")
        stage = data["stage"]
        if len(stages) >= len(expected) or expected[len(stages)] != stage:
            raise ValueError("Signal evidence stage out of order")
        if event[1] == "ACTION_CHANGE":
            n = int(data["signal"])
            if n < 1 or n > 64 or n in changes:
                raise ValueError("Invalid or repeated signal number")
            old = tuple(int(x, 16) for x in data["old"].split(","))
            new = tuple(int(x, 16) for x in data["new"].split(","))
            if (
                len(old) != 4
                or len(new) != 4
                or old == new
                or current.get(n, old) != old
            ):
                raise ValueError("Inconsistent ARM64 action snapshot words")
            initial.setdefault(n, old)
            current[n] = new
            changes[n] = data
            continue

        previous_mask = sum(1 << (n - 1) for n in changes)
        initial_mask = sum(
            1 << (n - 1) for n in current if initial[n] != current[n]
        )
        if (
            data.get("tid") != tid
            or f"{previous_mask:016x}" != data["previous"]
            or f"{initial_mask:016x}" != data["initial"]
        ):
            raise ValueError(
                "Signal disposition summary disagrees with raw records"
            )
        stages[stage] = {
            "previous": data["previous"],
            "initial": data["initial"],
            "changes": changes,
        }
        changes = {}
    if changes or list(stages) != expected:
        raise ValueError("Missing signal measurement phase")
    if destroy and (
        stages["post_destroy"]["initial"]
        != evidence["DESTROY_SIGNALS"]["vs_art"]
        or stages["post_destroy"]["previous"]
        != evidence["DESTROY_SIGNALS"]["vs_active"]
    ):
        raise ValueError("Shutdown disposition snapshots disagree")
    return stages


def stream_tls_evidence(lines, evidence):
    stages = (
        "before_java",
        "before_one_shot",
        "after_one_shot",
        "after_init",
        "after_update_1",
        "after_update_2",
        "after_digest",
        "after_free",
        "after_java",
    )
    traces = []
    for line in lines:
        marker = re.search(r"\bSTREAM_TRACE ", line)
        if marker:
            traces.append(
                dict(re.findall(r"(\w+)=([^\s]+)", line[marker.end() :]))
            )
    if tuple(t.get("stage") for t in traces) != stages:
        raise ValueError("Missing or out-of-order streaming TLS observation")
    post_init = int(traces[3]["guest_errno"])
    pid = evidence["ART_NATIVE"]["pid"]
    for i, t in enumerate(traces):
        if (
            t["pid"] != pid
            or (t["tp"], t["self"], t["cells"]) != ("1", "1", "1")
            or int(t["guest_errno"])
            != (197 if i < 3 else (post_init if i < 7 else 921))
        ):
            raise ValueError(
                "Guest TLS or errno changed outside the verified init boundary"
            )
    isolation = evidence["STREAM_ISOLATION"]
    if (
        isolation["host"],
        isolation["guest"],
        isolation["java"],
        isolation["guest_after"],
        isolation["tid"],
    ) != ("1", "1", "54", "197", evidence["HOTSPOT_START"]["tid"]):
        raise ValueError(
            "Independent errno writes or managed round trip failed"
        )
    return {"after_init": post_init, "samples": traces}


def verify_retained(evidence, nonce, creator_tid, stream):
    if (
        evidence["ART_BEGIN"].get("retained") != "true"
        or evidence["ART_BEGIN"].get("destroy") != "false"
    ):
        raise ValueError("Expected a retained HotSpot launch")
    attach = evidence["HOTSPOT_REATTACH"]
    reuse = evidence["HOTSPOT_REUSED"]
    art = evidence["ART_NATIVE"]
    work = evidence["POST_VM_WORK"]
    end = evidence["ART_AFTER_REUSE"]
    tid = attach["tid"]
    hotspot = evidence["HOTSPOT_CREATED"]["vm"]
    if (
        tid in (creator_tid, art["tid"])
        or int(tid) <= 0
        or attach["vm"] != hotspot
        or reuse["vm"] != hotspot
    ):
        raise ValueError("Second carrier/VM identity mismatch")
    if (
        attach["initial"] != "-2"
        or attach["status"] != "0"
        or reuse["tid"] != tid
        or reuse["detach"] != "0"
        or reuse["final"] != "-2"
    ):
        raise ValueError("Second thread did not attach and detach cleanly")
    expected = int(art["pid"]) ^ (int(tid) * 2) ^ int(creator_tid) ^ 0x35180
    if int(reuse["challenge"]) != expected or int(reuse["value"]) != (
        (expected ^ (0xFD3FD3D0 if stream else 0xAD770999)) & 0x7FFFFFFF
    ):
        raise ValueError(
            "Existing HotSpot class state or challenge response mismatch"
        )
    if (
        work["nonce"] != nonce
        or int(work["collections"]) < 1
        or int(work["trace_bytes"]) <= 0
    ):
        raise ValueError("ART work was not observed before reattachment")
    if end["tid"] != art["tid"] or end["vm"] != art["vm"]:
        raise ValueError("Control did not return to the original ART thread")


def verify_managed(evidence):
    cases = (
        ("art_before", "ART_NATIVE", 1, 1),
        ("hotspot_first", "HOTSPOT_CREATED", 2, 1),
        ("art_live", "ART_NATIVE", 1, 2),
        ("hotspot_reattached", "HOTSPOT_REATTACH", 2, 2),
        ("art_final", "ART_NATIVE", 1, 3),
    )
    for index, (stage, owner, domain, call) in enumerate(cases, 1):
        row = evidence["CASE_" + stage]
        identity = evidence[owner]
        if (row["pid"], row["vm"], row["tid"]) != (
            identity["pid"],
            identity["vm"],
            identity["tid"],
        ):
            raise ValueError("Exception control ran on another VM or thread")
        seed = (int(row["pid"]) ^ int(row["tid"]) ^ (index * 131)) & 0x7FFF
        if (
            int(row["seed"]) != seed
            or int(row["continued"]) != 33 * seed + 512
            or int(row["domain"]) != domain
            or int(row["call"]) != call
            or any(row[k] != "32" for k in ("division", "null", "bounds"))
            or not re.fullmatch(r"[0-9a-f]{16}", row["disposition_delta"])
        ):
            raise ValueError(
                "Managed exceptions, continuation or observation incomplete"
            )


def mapped_actions(lines, evidence, prime):
    """Check one action detail per changed signal inside its measured interval."""
    actions = {"fault": {}}
    if prime:
        actions["prime"] = {}
    hot = evidence["HOTSPOT_CREATED"]
    window = None
    for line in lines:
        marker = re.search(
            r"\bMAPPED_(PRIME_BEGIN|PRIME_RESULT|BEGIN|RESULT|ACTION) ", line
        )
        if not marker:
            continue
        event = marker[1]
        if event in ("PRIME_BEGIN", "BEGIN"):
            window = "prime" if event == "PRIME_BEGIN" else "fault"
            continue
        if event in ("PRIME_RESULT", "RESULT"):
            window = None
            continue
        row = dict(re.findall(r"(\w+)=([^\s]+)", line[marker.end() :]))
        if (
            window not in actions
            or row["stage"] != window
            or any(row[key] != hot[key] for key in ("pid", "tid", "vm"))
        ):
            raise ValueError(
                "Mapped disposition detail outside its thread or interval"
            )
        number = int(row["signal"])
        if not 1 <= number <= 64 or number in actions[window]:
            raise ValueError("Invalid or duplicate mapped disposition detail")
        entry, base, offset = (
            int(row[key], 16) for key in ("new_entry", "base", "offset")
        )
        old_entry = int(row["old_entry"], 16)
        if row["resolved"] == "1":
            if (
                base <= 0
                or entry < base
                or offset != entry - base
                or not row["image"].startswith("/")
            ):
                raise ValueError("Mapped handler image and offset disagree")
        elif row["resolved"] == "0":
            if (
                base
                or offset
                or row["image"]
                != {0: "default", 1: "ignore"}.get(entry, "unknown")
            ):
                raise ValueError("Malformed unresolved mapped handler")
        else:
            raise ValueError("Invalid mapped handler resolution status")
        if number == 7:
            begin, end = (
                ("MAPPED_PRIME_BEGIN", "MAPPED_PRIME_RESULT")
                if window == "prime"
                else ("MAPPED_BEGIN", "MAPPED_RESULT")
            )
            if (old_entry, entry) != tuple(
                int(evidence[k]["bus_entry"], 16) for k in (begin, end)
            ):
                raise ValueError("SIGBUS detail and stage snapshots disagree")
        actions[window][number] = row
    for stage, rows in actions.items():
        end = "MAPPED_RESULT" if stage == "fault" else "MAPPED_PRIME_RESULT"
        if sum(1 << (n - 1) for n in rows) != int(
            evidence[end]["disposition_delta"], 16
        ):
            raise ValueError(
                "Mapped action details do not cover the stage delta"
            )
    return actions


def verify_mapped(evidence, prime=False):
    start, completion = evidence["MAPPED_BEGIN"], evidence["MAPPED_RESULT"]
    hot = evidence["HOTSPOT_CREATED"]
    observations = [start, completion]
    if prime:
        cold, primed = (
            evidence["MAPPED_PRIME_BEGIN"],
            evidence["MAPPED_PRIME_RESULT"],
        )
        if (
            primed["value"] != "90"
            or primed["bus_entry"] != start["bus_entry"]
            or completion.get("action_details") != "1"
        ):
            raise ValueError(
                "Healthy mapping did not establish the prefault snapshot"
            )
        observations += [cold, primed]
    for begin, end in zip(observations[::2], observations[1::2]):
        if not re.fullmatch(r"[0-9a-f]{16}", end["disposition_delta"]):
            raise ValueError("Missing mapped disposition delta")
        if begin["bus_entry"] != end["bus_entry"] and not int(
            end["disposition_delta"], 16
        ) & (1 << 6):
            raise ValueError(
                "Changed SIGBUS entry missing from the disposition delta"
            )
    for observation in observations:
        if (observation["pid"], observation["vm"], observation["tid"]) != (
            hot["pid"],
            hot["vm"],
            hot["tid"],
        ):
            raise ValueError("Mapped file case ran on the wrong VM or thread")
        if not re.fullmatch(r"[0-9a-f]+", observation["bus_entry"]):
            raise ValueError("SIGBUS disposition observation missing")
    if (
        completion["matched"],
        completion["before"],
        completion["truncated"],
        completion["caught"],
        completion["after"],
    ) != ("1", "90", "0", "java.lang.InternalError", "107"):
        raise ValueError(
            "Mapped file result did not reproduce the checked Java behavior"
        )


def verify(
    lines,
    guest,
    nonce,
    destroy=False,
    reduced=None,
    retained=False,
    stream=False,
    exceptions=False,
    mapped=False,
    prime=False,
    entry=None,
):
    fields = [
        "ART_BEGIN",
        "ART_NATIVE",
        *(["CASE_art_before"] if exceptions else []),
        "HOTSPOT_START",
        "HOTSPOT_CREATED",
        *(["CASE_hotspot_first"] if exceptions else []),
        *(["MAPPED_PRIME_BEGIN", "MAPPED_PRIME_RESULT"] if prime else []),
        *(["MAPPED_BEGIN", "MAPPED_RESULT"] if mapped else []),
        *(["GNU_START"] if guest else []),
        "HOTSPOT_CALLBACK",
        *(["STREAM_ISOLATION", "GNU_STREAM_JNI"] if stream else []),
        *(["GNU_RETURN"] if guest else []),
        "HOTSPOT_DETACH",
        *(
            ["DESTROY_BEGIN", "DESTROY_RETURN", "DESTROY_SIGNALS"]
            if destroy
            else []
        ),
        *(["GNU_REAP"] if guest else []),
        "ART_JNI_RESUMED",
        *(["CASE_art_live"] if exceptions else []),
        *(
            [
                "POST_VM_WORK",
                "HOTSPOT_REATTACH",
                *(["CASE_hotspot_reattached"] if exceptions else []),
                "HOTSPOT_REUSED",
                "ART_AFTER_REUSE",
                *(["CASE_art_final"] if exceptions else []),
            ]
            if retained
            else []
        ),
        "ART_RESUMED",
        "RESULT",
    ]
    markers = ["MANAGED_EXCEPTION", *fields] if exceptions else fields
    event = re.compile(r"\b(" + "|".join(markers) + r")(?==| )")
    groups = []
    current = None
    sample = []
    for line in event_lines(lines):
        if current is not None:
            sample.append(line)
        found = event.search(line)
        if not found:
            continue
        key = found.group()
        data = dict(re.findall(r"(\w+)=([^\s]+)", line[found.start() :]))
        if key == "MANAGED_EXCEPTION":
            key = "CASE_" + data.get("stage", "")
        if key == "ART_BEGIN":
            current = (
                []
                if data.get("guest") == str(guest).lower()
                and data.get("nonce") == nonce
                else None
            )
            if current is not None:
                sample = [line]
        if current is None:
            continue
        current.append((key, data))
        if key == "RESULT":
            groups.append((current, sample))
            current = None
    if current is not None:
        raise ValueError("Latest matching run has no final ART result")
    if not groups:
        raise ValueError("No completed run for selected mode")
    group, sample = groups[-1]
    if [k for k, _ in group] != fields:
        raise ValueError("Unexpected/missing cross-VM events")
    evidence = dict(group)
    actual_entry = evidence["ART_BEGIN"].get("entry", "activity")
    if entry is not None and actual_entry != entry:
        raise ValueError("Application entry mismatch")
    if reduced is not None and (
        evidence["ART_BEGIN"].get("prime", "false") != str(prime).lower()
        or evidence["ART_BEGIN"].get("mapped", "false") != str(mapped).lower()
        or evidence["ART_BEGIN"].get("exceptions", "false")
        != str(exceptions).lower()
        or evidence["ART_BEGIN"].get("destroy") != str(destroy).lower()
        or evidence["ART_BEGIN"].get("stream", "false") != str(stream).lower()
        or evidence["ART_BEGIN"].get("retained", "false")
        != str(retained).lower()
    ):
        raise ValueError("Activity lifecycle mode mismatch")
    pid = evidence["ART_BEGIN"]["pid"]
    if int(pid) <= 0 or {d["pid"] for _, d in group} != {pid}:
        raise ValueError("PID mismatch")
    if any(
        evidence[k]["name"] != "Dalvik" for k in ("ART_BEGIN", "ART_RESUMED")
    ):
        raise ValueError("Unexpected Android VM")
    art = evidence["ART_NATIVE"]
    hot = evidence["HOTSPOT_CREATED"]
    callback = evidence["HOTSPOT_CALLBACK"]
    if (
        evidence["ART_JNI_RESUMED"]["vm"] != art["vm"]
        or evidence["ART_JNI_RESUMED"]["tid"] != art["tid"]
    ):
        raise ValueError("Final ART JNI call on mismatched VM or thread")
    if int(art["vm"], 16) == int(hot["vm"], 16) or callback["vm"] != hot["vm"]:
        raise ValueError("Invocation VM or HotSpot callback VM mismatch")
    if not hot["creator"].endswith("/libjvm.so") or callback["value"] != "41":
        raise ValueError("Missing Pojav invocation/callback evidence")
    tid = evidence["HOTSPOT_START"]["tid"]
    if callback["tid"] != tid or hot["tid"] != tid or art["tid"] == tid:
        raise ValueError("VM launch/callback threads differ")
    if (
        evidence["HOTSPOT_DETACH"]["status"] != "0"
        or evidence["HOTSPOT_DETACH"]["tid"] != tid
    ):
        raise ValueError("HotSpot carrier failed to detach")
    if destroy:
        returned = evidence["DESTROY_RETURN"]
        if (
            returned["status"] != "0"
            or returned["tid"] != tid
            or evidence["DESTROY_BEGIN"]["tid"] != tid
        ):
            raise ValueError("DestroyJavaVM failed to return on the carrier")
        for name in ("vs_art", "vs_active"):
            if not re.fullmatch(
                r"[0-9a-f]{16}", evidence["DESTROY_SIGNALS"][name]
            ):
                raise ValueError("Missing disposition comparison")
    if guest:
        if evidence["GNU_REAP"]["status"] != "1":
            raise ValueError("GNU owner did not reap the joined carrier")
        gnu = evidence["GNU_RETURN"]
        if (
            evidence["GNU_START"]["carrier_tid"] != tid
            or gnu["tid"] != tid
            or gnu["hash"]
            != ("dfbf8c98fd3fd3d0" if stream else "44bc2cf5ad770999")
            or gnu["logical_tls"] != "1"
            or gnu["leave"] != "0"
            or gnu["finish"] != "0"
        ):
            raise ValueError("GNU JNI result, TLS, or carrier cleanup mismatch")
    if stream:
        if not retained:
            raise ValueError("Streaming requires the retained VM round trip")
        expected = {
            "one_shot": "dfbf8c98fd3fd3d0",
            "digest": "dfbf8c98fd3fd3d0",
            "updates": "2",
            "frees": "1",
            "heap_before": "0",
            "heap_after": "3",
            "heap_finished": "4",
            "tid": tid,
        }
        if any(
            evidence["GNU_STREAM_JNI"].get(k) != v for k, v in expected.items()
        ):
            raise ValueError(
                "Streaming JNI digest, lifecycle, or allocator state mismatch"
            )
    if mapped:
        if not retained or stream or exceptions:
            raise ValueError(
                "Mapped-file case requires a dedicated retained VM run"
            )
        verify_mapped(evidence, prime)
    if exceptions:
        if not retained or stream:
            raise ValueError(
                "Exceptions control requires the retained GNU-VM test"
            )
        verify_managed(evidence)
    if retained:
        if not guest or destroy or reduced is not True:
            raise ValueError("Invalid retained test configuration")
        verify_retained(evidence, nonce, tid, stream)
    result = evidence["RESULT"]
    if (
        result["RESULT"] != "PASS"
        or result["status"] != "0"
        or result["nonce"] != nonce
    ):
        raise ValueError("Final Android assertion failed")
    report = {
        "pid": int(pid),
        "hotspot_tid": int(tid),
        "guest": guest,
        "retained": retained,
        "stream": stream,
        "exceptions": exceptions,
        "mapped": mapped,
        "mapped_prime": prime,
        "entry": actual_entry,
        "events": evidence,
    }
    if mapped and evidence["MAPPED_RESULT"].get("action_details") == "1":
        report["mapped_actions"] = mapped_actions(sample, evidence, prime)
    if stream:
        report["stream_tls"] = stream_tls_evidence(sample, evidence)
    if reduced is not None:
        report["reduced_signals"] = reduced
        report["signal_phases"] = phase_evidence(
            sample, evidence, guest, destroy, reduced
        )
    if destroy:
        delta = int(evidence["DESTROY_SIGNALS"]["vs_art"], 16)
        report["initial_dispositions_restored"] = delta == 0
        report["signals_changed_from_initial_art"] = [
            number for number in range(1, 65) if delta & (1 << (number - 1))
        ]
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--guest", action="store_true")
    parser.add_argument("--nonce", required=True)
    parser.add_argument("--destroy", action="store_true")
    parser.add_argument("--invocation", choices=["normal", "xrs"])
    parser.add_argument("--retained", action="store_true")
    parser.add_argument("--stream", action="store_true")
    parser.add_argument("--instrumentation", action="store_true")
    parser.add_argument("--exceptions", action="store_true")
    mapping = parser.add_mutually_exclusive_group()
    mapping.add_argument("--mapped-bus", action="store_true")
    mapping.add_argument("--mapped-control", action="store_true")
    args = parser.parse_args()
    print(
        json.dumps(
            verify(
                args.log.read_text().splitlines(),
                args.guest,
                args.nonce,
                args.destroy,
                None if args.invocation is None else args.invocation == "xrs",
                args.retained,
                args.stream,
                args.exceptions,
                args.mapped_bus or args.mapped_control,
                args.mapped_control,
                "instrumentation" if args.instrumentation else None,
            ),
            indent=2,
        )
    )
