"""Reject exception evidence from the wrong lifecycle stage, VM or thread."""

import copy
import unittest

from verify import mapped_actions, verify_managed, verify_mapped


class ManagedEvidenceTest(unittest.TestCase):
    def test_each_phase_is_linked_to_its_vm_and_thread(self):
        evidence = {
            "ART_NATIVE": {"pid": "100", "tid": "101", "vm": "0xa"},
            "HOTSPOT_CREATED": {"pid": "100", "tid": "102", "vm": "0xb"},
            "HOTSPOT_REATTACH": {"pid": "100", "tid": "103", "vm": "0xb"},
        }
        stages = [
            ("art_before", 101, "0xa", 1, 1),
            ("hotspot_first", 102, "0xb", 2, 1),
            ("art_live", 101, "0xa", 1, 2),
            ("hotspot_reattached", 103, "0xb", 2, 2),
            ("art_final", 101, "0xa", 1, 3),
        ]
        for index, (phase, tid, vm, domain, call) in enumerate(stages, 1):
            seed = (100 ^ tid ^ (index * 131)) & 0x7FFF
            evidence["CASE_" + phase] = {
                "pid": "100",
                "tid": str(tid),
                "vm": vm,
                "division": "32",
                "null": "32",
                "bounds": "32",
                "seed": str(seed),
                "continued": str(33 * seed + 512),
                "call": str(call),
                "domain": str(domain),
                "disposition_delta": "0000000000000000",
            }
        verify_managed(evidence)
        for stage, field, wrong in [
            ("art_live", "division", "31"),
            ("art_live", "null", "31"),
            ("hotspot_first", "bounds", "31"),
            ("art_final", "continued", "0"),
            ("hotspot_reattached", "tid", "102"),
            ("hotspot_first", "vm", "0xa"),
            ("hotspot_first", "domain", "1"),
            ("art_final", "call", "1"),
            ("art_final", "disposition_delta", "unavailable"),
        ]:
            bad = copy.deepcopy(evidence)
            bad["CASE_" + stage][field] = wrong
            with (
                self.subTest(stage=stage, field=field),
                self.assertRaises(ValueError),
            ):
                verify_managed(bad)

    def test_mapped_file_rejects_other_results_and_vm(self):
        evidence = {
            "HOTSPOT_CREATED": {"pid": "100", "vm": "0xb", "tid": "102"},
            "MAPPED_BEGIN": {
                "pid": "100",
                "vm": "0xb",
                "tid": "102",
                "bus_entry": "123400",
            },
            "MAPPED_RESULT": {
                "pid": "100",
                "vm": "0xb",
                "tid": "102",
                "bus_entry": "123400",
                "disposition_delta": "0000000000000000",
                "matched": "1",
                "before": "90",
                "truncated": "0",
                "caught": "java.lang.InternalError",
                "after": "107",
            },
        }
        verify_mapped(evidence)
        for field, value in (
            ("caught", "java.lang.NullPointerException"),
            ("truncated", "1"),
            ("after", "90"),
            ("tid", "103"),
            ("vm", "0xa"),
        ):
            bad = copy.deepcopy(evidence)
            bad["MAPPED_RESULT"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                verify_mapped(bad)

    def test_primer_records_changes_in_the_correct_interval(self):
        identity = {"pid": "100", "tid": "101", "vm": "0xb"}
        snapshot = {**identity, "bus_entry": "4000"}
        prime_end = {
            **snapshot,
            "disposition_delta": "2000000000000000",
            "value": "90",
        }
        end = {
            **snapshot,
            "disposition_delta": "0000000000000000",
            "action_details": "1",
            "matched": "1",
            "before": "90",
            "after": "107",
            "truncated": "0",
            "caught": "java.lang.InternalError",
        }
        evidence = {
            "HOTSPOT_CREATED": identity,
            "MAPPED_PRIME_BEGIN": snapshot,
            "MAPPED_PRIME_RESULT": prime_end,
            "MAPPED_BEGIN": snapshot,
            "MAPPED_RESULT": end,
        }
        action = (
            "MAPPED_ACTION pid=100 tid=101 vm=0xb stage=prime signal=62 old_entry=0 "
            "new_entry=19adc resolved=1 base=10000 offset=9adc image=/app/libnio.so"
        )
        lines = [
            "MAPPED_PRIME_BEGIN pid=100",
            action,
            "MAPPED_PRIME_RESULT pid=100",
            "MAPPED_BEGIN pid=100",
            "MAPPED_RESULT pid=100",
        ]
        verify_mapped(evidence, True)
        self.assertEqual(
            mapped_actions(lines, evidence, True)["prime"][62]["offset"], "9adc"
        )
        for bad_lines in (
            lines[:1] + lines[2:],
            lines[:1] + [action] + lines[1:],
            lines[:1]
            + [action.replace("stage=prime", "stage=fault")]
            + lines[2:],
            lines[:1] + [action.replace("tid=101", "tid=102")] + lines[2:],
            lines[:1]
            + [action.replace("offset=9adc", "offset=9a64")]
            + lines[2:],
        ):
            with self.assertRaises(ValueError):
                mapped_actions(bad_lines, evidence, True)
        for key, field, value in (
            ("MAPPED_PRIME_RESULT", "value", "0"),
            ("MAPPED_BEGIN", "bus_entry", "7000"),
            ("MAPPED_RESULT", "bus_entry", "7000"),
            ("MAPPED_PRIME_BEGIN", "vm", "0xa"),
        ):
            bad = copy.deepcopy(evidence)
            bad[key] = {**bad[key], field: value}
            with self.assertRaises(ValueError):
                verify_mapped(bad, True)


if __name__ == "__main__":
    unittest.main()
