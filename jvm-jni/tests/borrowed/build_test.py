"""Regression tests for matched BambooJDK Guest profiles."""

import json
import tempfile
import unittest
from pathlib import Path

from build import CARRIER_FEATURES, bamboo_profile


class BambooProfileTest(unittest.TestCase):
    def profile(self, major, **features):
        spec = dict(major=major, abi="arm64-v8a", **dict.fromkeys(CARRIER_FEATURES, 1),
                    libjava="a" * 64, libjvm="b" * 64, classes="c" * 64)
        spec.update(features)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "runtime.guest.json"
            path.write_text(json.dumps(spec))
            return bamboo_profile(path, "arm64-v8a")

    def test_vm_owned_layouts(self):
        for major in (8, 17, 21, 25):
            with self.subTest(major=major):
                profile = self.profile(major)
                lib = "lib/aarch64" if major == 8 else "lib"
                self.assertEqual(profile["major"], major)
                self.assertIsNone(profile["family"])
                self.assertEqual(profile["libjava"]["path"], lib + "/libjava.so")
                self.assertEqual(profile["libjvm"]["path"], lib + "/server/libjvm.so")
                self.assertEqual(profile["classes"]["path"],
                                 "lib/rt.jar" if major == 8 else "lib/modules")

    def test_required_capabilities(self):
        for feature in CARRIER_FEATURES:
            with self.subTest(feature=feature), self.assertRaisesRegex(ValueError, feature):
                self.profile(21, **{feature: 0})

    def test_reject_mismatched_manifests(self):
        for major, features in (
            (11, {}), (8, dict(abi="x86_64")), (25, dict(libjvm="0" * 63)),
            (17, dict(libjava="g" * 64)), (21, dict(classes=None)),
            (8, dict(guest_carrier_router=0, guest_env_router=1, family=1)),
        ):
            with self.subTest(major=major, features=features), self.assertRaises(ValueError):
                self.profile(major, **features)


if __name__ == "__main__":
    unittest.main()
