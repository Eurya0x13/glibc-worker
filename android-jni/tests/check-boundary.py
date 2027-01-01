"""Check the actual public-JNI artifacts for accidental private-JRE coupling."""

import argparse
import json
from pathlib import Path
import subprocess
from zipfile import ZipFile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--require-carrier", action="store_true")
parser.add_argument("--library", type=Path, required=True)
parser.add_argument("--helpers", type=Path, required=True)
parser.add_argument(
    "--output",
    type=Path,
    default=Path(__file__).resolve().parents[1]
    / "build/test-results/boundary.json",
)
args = parser.parse_args()
symbols = subprocess.check_output(
    ["readelf", "-Ws", str(args.library)], text=True
)
dynamic = subprocess.check_output(
    ["readelf", "-d", str(args.library)], text=True
)
for name in ("gw_jni_register_vm_adapter", "gw_host_lifecycle_register_adapter"):
    assert name not in symbols, name
carrier = "gw_jni_set_carrier_router_v1" in symbols
if args.require_carrier:
    assert carrier, "missing BambooJDK carrier router"
if carrier:
    for name in ("vm_compat_enter", "vm_compat_leave",
                 "fh_decode_method", "fh_add_entry_refs", "gw_entry_refs_", "gw_id_intern"):
        assert name not in symbols, name
assert "gw_jni_get_guest_stubs_v5" in symbols
for router in ("env", "peer", "slot", "array"):
    assert f"gw_jni_set_{router}_router_v1" not in symbols
assert "gw_loader_query" in symbols
assert "gw_jre17_adapter" not in symbols
assert "gw_jvm_jni_register" not in symbols
assert "gw_jvm_jni_set_profile" not in symbols
assert "libgw_jvm_jni" not in dynamic
assert b"jdk/internal/loader/NativeLibraries" not in args.library.read_bytes()
with ZipFile(args.helpers) as jar:
    classes = sorted(n for n in jar.namelist() if n.endswith(".class"))
    assert classes == [
        "dev/glibc/worker/BridgeTypes.class",
        "dev/glibc/worker/GuestImages$Configuration.class",
        "dev/glibc/worker/GuestImages$FileHasher.class",
        "dev/glibc/worker/GuestImages.class",
        "dev/glibc/worker/GuestLibraries.class",
    ], classes
args.output.parent.mkdir(parents=True, exist_ok=True)
result = {
    "result": "PASS",
    "bamboo_carrier": carrier,
    "private_jre_symbols": False,
    "private_jre_dependency": False,
    "helper_classes": classes,
}
args.output.write_text(json.dumps(result, indent=2) + "\n")
print("ANDROID_JNI_BOUNDARY result=PASS private_jre_dependency=0")
