"""Regression tests for matched BambooJDK Guest profiles."""

import json
import tempfile
import unittest
from pathlib import Path

from build import bamboo_profile


class BambooProfileTest(unittest.TestCase):
    def profile(self, major, **features):
        spec = dict(major=major, abi="arm64-v8a", guest_loader=1,
                    libjava="a" * 64, libjvm="b" * 64, classes="c" * 64)
        spec.update(features)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "runtime.guest.json"
            path.write_text(json.dumps(spec))
            return bamboo_profile(path, "arm64-v8a")

    def test_vm_owned_layouts(self):
        for major in (8, 17, 21, 25):
            with self.subTest(major=major):
                profile = self.profile(major, guest_runtime=1, guest_owner=1,
                                       guest_env_router=1, guest_peer_router=1)
                lib = "lib/aarch64" if major == 8 else "lib"
                self.assertEqual(profile["major"], major)
                self.assertIsNone(profile["family"])
                self.assertEqual(profile["libjava"]["path"], lib + "/libjava.so")
                self.assertEqual(profile["libjvm"]["path"], lib + "/server/libjvm.so")
                self.assertEqual(profile["classes"]["path"],
                                 "lib/rt.jar" if major == 8 else "lib/modules")

    def test_adapter_requires_reviewed_signature(self):
        for major, family in ((8, 1), (17, 5), (21, 6), (25, 6)):
            with self.subTest(major=major):
                self.assertEqual(self.profile(major, family=family)["family"], family)
                with self.assertRaisesRegex(ValueError, "family"):
                    self.profile(major, family=4)

    def test_reject_mismatched_manifests(self):
        for major, features in (
            (11, {}), (8, dict(abi="x86_64")), (25, dict(libjvm="0" * 63)),
            (17, dict(guest_owner=1, guest_peer_router=1)),
            (21, dict(guest_env_router=1)), (8, dict(guest_tls=1)),
        ):
            with self.subTest(major=major, features=features), self.assertRaises(ValueError):
                self.profile(major, guest_runtime=1, **features)


if __name__ == "__main__":
    unittest.main()
