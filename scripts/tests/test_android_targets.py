"""Check Android ABI selection without an SDK, NDK or generated build tree."""

import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
CATALOG = ROOT / "jvm-jni/tests/config"


class AndroidTargetTests(unittest.TestCase):
    def test_profile_selection(self):
        for target in ("scripts/target.py", "core/scripts/target.py"):
            for abi in (None, "arm64-v8a", "x86", "x86_64"):
                with self.subTest(target=target, abi=abi):
                    env = os.environ.copy()
                    if abi is None:
                        env.pop("GW_ABI", None)
                    else:
                        env["GW_ABI"] = abi
                    result = subprocess.run(
                        [sys.executable, ROOT / target, "--shell"],
                        env=env,
                        capture_output=True,
                        text=True,
                    )
                    if abi in (None, "arm64-v8a"):
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertIn("export GW_ABI=arm64-v8a", result.stdout)
                        self.assertIn(
                            "export GW_NDK_TRIPLET=aarch64-linux-android",
                            result.stdout,
                        )
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("Unsupported GW_ABI", result.stderr)
                        self.assertEqual(result.stdout, "")

    def test_artifacts_match_the_toolchain(self):
        profiles = json.loads((ROOT / "core/config/targets.json").read_text())
        self.assertEqual(set(profiles), {"arm64-v8a"})
        for name in ("targets.json", "native-jars-runtime.json"):
            catalog = json.loads((CATALOG / name).read_text())
            self.assertEqual(set(catalog), set(profiles), name)
        for jar in json.loads((CATALOG / "native-jars.json").read_text()):
            self.assertEqual(set(jar["targets"]), set(profiles), jar["id"])
        jres = json.loads((CATALOG / "android-jres.json").read_text())
        self.assertEqual({jre["abi"] for jre in jres}, set(profiles))
