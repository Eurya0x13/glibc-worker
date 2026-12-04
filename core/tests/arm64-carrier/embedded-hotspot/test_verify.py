"""The validator must reject stale startup records and mixed VM/PID samples."""

import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from run import PACKAGE, Device, main
from verify import phase_evidence, verify

NONCE = "52" * 16
SAMPLE = f"""ART_BEGIN nonce={NONCE} pid=101 name=Dalvik guest=true destroy=false
ART_NATIVE pid=101 tid=77 vm=0xa1 jni_owner=libart.so
HOTSPOT_START pid=101 tid=79
HOTSPOT_CREATED pid=101 tid=79 vm=0xb1 creator=/app/libjvm.so
GNU_START pid=101 carrier_tid=79 jni_hash=0xabc
HOTSPOT_CALLBACK pid=101 tid=79 vm=0xb1 jni_owner=/app/libjvm.so value=41
GNU_RETURN pid=101 tid=79 hash=44bc2cf5ad770999 logical_tls=1 leave=0 finish=0
HOTSPOT_DETACH pid=101 tid=79 status=0
GNU_REAP pid=101 status=1
ART_JNI_RESUMED pid=101 tid=77 vm=0xa1
ART_RESUMED pid=101 tid=77 name=Dalvik
RESULT=PASS pid=101 guest=true nonce={NONCE} status=0
"""


class EvidenceTests(unittest.TestCase):
    def test_install_rejection_is_preserved_without_running_a_sample(self):
        with tempfile.TemporaryDirectory() as tmp:
            apk = Path(tmp) / "fixture.apk"
            apk.write_bytes(b"fixture")
            out = Path(tmp) / "runs"
            argv = [
                "run.py",
                "--serial",
                "fixture",
                "--apk",
                str(apk),
                "--output",
                str(out),
            ]
            rejected = RuntimeError("INSTALL_FAILED_ABORTED")

            with (
                patch.object(sys, "argv", argv),
                patch.object(Device, "run", side_effect=["", rejected]) as adb,
                self.assertRaisesRegex(RuntimeError, "INSTALL_FAILED_ABORTED"),
            ):
                main()

            result = json.loads(next(out.glob("*/results.json")).read_text())
            self.assertEqual(result["setup_error"], str(rejected))
            self.assertEqual(result["runs"], [])
            self.assertEqual(
                [call.args[0] for call in adb.call_args_list],
                ["shell", "install"],
            )

    def test_exact_sample(self):
        self.assertEqual(verify(SAMPLE.splitlines(), True, NONCE)["pid"], 101)

    def test_instrumentation_requires_its_own_application_entry(self):
        lines = SAMPLE.splitlines()
        with self.assertRaises(ValueError):
            verify(lines, True, NONCE, entry="instrumentation")

        lines[0] += " entry=instrumentation"
        self.assertEqual(
            verify(lines, True, NONCE, entry="instrumentation")["entry"],
            "instrumentation",
        )
        with self.assertRaises(ValueError):
            verify(lines, True, NONCE, entry="activity")

    def test_instrumentation_watcher_retains_result_and_timeout_cgroups(self):
        device = Device("unused", "unused")
        device.prefix = [sys.executable, "-c"]
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "watcher.txt"
            row = device.instrument(
                ["print('INSTRUMENTATION_CODE: -1')"], output, 5
            )
            self.assertEqual(row["result_codes"], [-1])
            self.assertEqual(row["exit_code"], 0)
            self.assertFalse(row["timed_out"])

            # Only the child Python command is real. Mock the three device
            # queries so this proves timeout diagnostics without using ADB.
            device.run = Mock(side_effect=["336", "4:freezer:/frozen", ""])
            row = device.instrument(
                ["import signal; signal.pause()"], output, 0.1
            )
            self.assertTrue(row["timed_out"])
            self.assertEqual(row["result_codes"], [])
            self.assertEqual(
                row["timeout_cgroups"], {"336": "4:freezer:/frozen"}
            )
            self.assertEqual(
                [call.args for call in device.run.call_args_list],
                [
                    ("shell", "pidof", PACKAGE),
                    ("shell", "cat", "/proc/336/cgroup"),
                    ("shell", "am", "force-stop", PACKAGE),
                ],
            )

    def test_transport_delivers_begin_late(self):
        rows = [
            f"12-03 03:51:40.{i:06d} 101 77 I GWDualVM: {event}"
            for i, event in enumerate(SAMPLE.splitlines())
        ]
        late = rows[1:3] + rows[:1] + rows[3:]
        self.assertEqual(verify(late, True, NONCE)["pid"], 101)

        # A genuinely earlier callback has the earlier device timestamp.
        rows[5] = rows[5].replace("40.000005", "39.000005")
        with self.assertRaises(ValueError):
            verify(rows, True, NONCE)

    def test_incomplete_and_mixed_samples(self):
        wrong = [
            SAMPLE.replace(NONCE, "ea" * 16),
            SAMPLE.replace("CALLBACK pid=101", "CALLBACK pid=102"),
            SAMPLE.replace("tid=79 vm=0xb1", "tid=79 vm=0xa1"),
            SAMPLE.replace("carrier_tid=79", "carrier_tid=80"),
            SAMPLE.replace("44bc2cf5ad770999", "0"),
            SAMPLE.replace("logical_tls=1", "logical_tls=0"),
            SAMPLE.replace("GNU_REAP pid=101 status=1", ""),
            SAMPLE.replace(
                "ART_JNI_RESUMED pid=101 tid=77",
                "ART_JNI_RESUMED pid=101 tid=79",
            ),
            SAMPLE[: SAMPLE.index("RESULT=PASS")],
        ]
        for data in wrong:
            with self.subTest(data=data), self.assertRaises(ValueError):
                verify(data.splitlines(), True, NONCE)

    def test_destroy_requires_extra_evidence(self):
        with self.assertRaises(ValueError):
            verify(SAMPLE.splitlines(), True, NONCE, True)

    def test_retained_rejects_stale_or_reordered_hotspot(self):
        tid = 80
        challenge = 101 ^ (tid * 2) ^ 79 ^ 0x35180
        value = (challenge ^ 0xAD770999) & 0x7FFFFFFF
        work = f"POST_VM_WORK nonce={NONCE} pid=101 tid=78 collections=2 trace_bytes=64"
        attach = (
            f"HOTSPOT_REATTACH pid=101 tid={tid} vm=0xb1 initial=-2 status=0"
        )
        reused = f"HOTSPOT_REUSED pid=101 tid={tid} vm=0xb1 challenge={challenge} value={value} detach=0 final=-2"
        last = "ART_AFTER_REUSE pid=101 tid=77 vm=0xa1"
        data = SAMPLE.replace(
            "destroy=false", "destroy=false xrs=true retained=true"
        ).replace(
            "HOTSPOT_START pid=101 tid=79", "HOTSPOT_START pid=101 tid=79 xrs=1"
        )
        data = data.replace(
            "ART_RESUMED pid=",
            f"{work}\n{attach}\n{reused}\n{last}\nART_RESUMED pid=",
        )
        for stage, before in [
            ("vm_created", "GNU_START"),
            ("guest_opened", "HOTSPOT_CALLBACK"),
            ("payload_returned", "HOTSPOT_DETACH"),
        ]:
            data = data.replace(
                before,
                f"ACTION_PHASE pid=101 tid=79 stage={stage} previous={0:016x} initial={0:016x}\n{before}",
            )
        self.assertTrue(
            verify(data.splitlines(), True, NONCE, False, True, True)[
                "retained"
            ]
        )
        streamed_value = (challenge ^ 0xFD3FD3D0) & 0x7FFFFFFF
        digest = "dfbf8c98fd3fd3d0"
        stream_event = (
            f"GNU_STREAM_JNI pid=101 tid=79 one_shot={digest} digest={digest} "
            "updates=2 frees=1 heap_before=0 heap_after=3 heap_finished=4"
        )
        streaming = (
            data.replace("retained=true", "retained=true stream=true")
            .replace("GNU_RETURN pid=", stream_event + "\nGNU_RETURN pid=")
            .replace("44bc2cf5ad770999", digest)
            .replace(f"value={value}", f"value={streamed_value}")
        )
        phases = (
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
        trace = "\n".join(
            f"STREAM_TRACE pid=101 stage={stage} tp=1 self=1 cells=1 guest_errno={197 if i < 3 else 22 if i < 7 else 921} host_errno=22"
            for i, stage in enumerate(phases)
        )
        mixed = "STREAM_ISOLATION pid=101 tid=79 host=1 guest=1 java=54 guest_after=197"
        streaming = streaming.replace(
            stream_event, f"{trace}\n{mixed}\n{stream_event}"
        )
        self.assertTrue(
            verify(
                streaming.splitlines(), True, NONCE, False, True, True, True
            )["stream"]
        )
        for bad_stream in (
            data,
            streaming.replace("updates=2", "updates=1"),
            streaming.replace("frees=1", "frees=0"),
            streaming.replace("after_one_shot tp=1", "after_one_shot tp=0"),
            streaming.replace(
                "after_free tp=1 self=1 cells=1 guest_errno=921",
                "after_free tp=1 self=1 cells=1 guest_errno=197",
            ),
            streaming.replace("guest_after=197", "guest_after=22"),
            streaming.replace("heap_after=3", "heap_after=0"),
            streaming.replace("heap_finished=4", "heap_finished=3"),
            streaming.replace("one_shot=" + digest, "one_shot=0"),
            streaming.replace(f"value={streamed_value}", f"value={value}"),
        ):
            with self.subTest(stream=bad_stream), self.assertRaises(ValueError):
                verify(
                    bad_stream.splitlines(),
                    True,
                    NONCE,
                    False,
                    True,
                    True,
                    True,
                )

        invalid = [
            data.replace("tid=80", "tid=79"),
            data.replace(attach, attach.replace("vm=0xb1", "vm=0xa1")),
            data.replace(f"value={value}", f"value={value + 1}"),
            data.replace("final=-2", "final=0"),
            data.replace(f"{work}\n{attach}", f"{attach}\n{work}"),
            data.replace(last, ""),
        ]
        for bad in invalid:
            with self.subTest(data=bad), self.assertRaises(ValueError):
                verify(bad.splitlines(), True, NONCE, False, True, True)

    def test_phase_words_and_reverted_action(self):
        evidence = {
            "ART_BEGIN": {"pid": "101", "xrs": "true"},
            "HOTSPOT_START": {"tid": "79", "xrs": "1"},
            "DESTROY_SIGNALS": {
                "vs_art": "0000000000000000",
                "vs_active": "0000000000000002",
            },
        }
        lines = []
        changes = {
            "vm_created": ("0,0,0,0", "123,4,0,0"),
            "post_destroy": ("123,4,0,0", "0,0,0,0"),
        }
        for index, stage in enumerate(
            (
                "vm_created",
                "guest_opened",
                "payload_returned",
                "pre_destroy",
                "post_destroy",
            )
        ):
            if stage in changes:
                old, new = changes[stage]
                lines.append(
                    f"ACTION_CHANGE pid=101 stage={stage} signal=2 old={old} new={new}"
                )
            previous = int(stage in changes) * 2
            initial = 0 if index == 4 else 2
            lines.append(
                f"ACTION_PHASE pid=101 tid=79 stage={stage} previous={previous:016x} initial={initial:016x}"
            )
        stages = phase_evidence(lines, evidence, True, True, True)
        self.assertEqual(stages["post_destroy"]["initial"], "0000000000000000")
        cases = [
            lines[:-1],
            [r.replace("old=123,4", "old=123,0") for r in lines],
            [r.replace("tid=79", "tid=88") for r in lines],
            [r for r in lines if "signal=2" not in r],
        ]
        for invalid in cases:
            with self.subTest(lines=invalid), self.assertRaises(ValueError):
                phase_evidence(invalid, evidence, True, True, True)
        with self.assertRaises(ValueError):
            phase_evidence(lines, evidence, True, True, False)


if __name__ == "__main__":
    unittest.main()
