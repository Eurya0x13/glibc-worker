"""Check that cold compilation is visible and cannot be counted as steady state."""

import json
import unittest

from zstd_roundtrip import analyze


class TimingWindows(unittest.TestCase):
    def capture(self, events):
        lines = [
            'JNI_DOMAIN_SELECTION {"requested":"domain","backend":"domain"}',
            'SYSTEM_BENCH_RESULT {"result":"PASS","direct":false,"loads":1,"unloads":1}',
            'SYSTEM_LOAD_LIFECYCLE {"vm_destroyed":true}',
        ]
        for i, calls in enumerate([100, 400] + [4096] * 7):
            window = [calls, (i + 1) * 100, (i + 1) * 100 + 90]
            lines.append("ZSTD_ROUNDTRIP " + json.dumps(window))

        lines.extend(f"[{t}ns][jit,compilation] example" for t in events)
        return "\n".join(lines)

    def test_keep_startup_separate(self):
        summary = analyze(self.capture([210, 350, 590]))
        self.assertEqual(summary["status"], "steady")
        self.assertEqual(summary["windows"][1]["jit_events"], 1)
        self.assertEqual(summary["median_ns_per_roundtrip"], 90 / 4096)

    def test_compilation_in_measured_window_preserves_all_samples(self):
        summary = analyze(self.capture([210, 600]))
        self.assertEqual(len(summary["windows"]), 9)
        self.assertEqual(summary["windows"][5]["jit_events"], 1)
        self.assertIsNone(summary["median_ns_per_roundtrip"])

    def test_missing_or_unaligned_clocks(self):
        for events in ([], [99999]):
            with self.subTest(events=events), self.assertRaises(ValueError):
                analyze(self.capture(events))


if __name__ == "__main__":
    unittest.main()
