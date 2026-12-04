"""Exact test-owned JRE contracts for the ARM64 embedded Snappy fixture."""

from apk_build import ARTIFACT, select

BAMBOO_ID = "bamboojdk-17-0c2fe2c-arm64-v8a"
JRE_NAMES = (BAMBOO_ID, ARTIFACT)


def profile_for(name):
    if name == ARTIFACT:
        return {
            **select("arm64-v8a", name),
            "modules_sha256": "a9e3a1008d6ca3ec5f6ea535ec44a725194b309e3420cb7e8dd5be6578637671",
        }
    if name != BAMBOO_ID:
        raise ValueError(f"Unknown Snappy test artifact: {name}")

    # 17.0.19 backports the three-boolean NativeLibraries.load. Its Cleaner
    # keeps loadedLibraryNames locked across the native unload call.
    return {
        "id": BAMBOO_ID,
        "abi": "arm64-v8a",
        "major": 17,
        "family": 5,
        "startup": "public-layout",
        "libjava": {
            "path": "lib/libjava.so",
            "sha256": "41a6cb62d4a0b89387b57c4a5a36e4a63cbf9f068a4e3f66ced639ea66e37480",
        },
        "libjvm": {
            "path": "lib/server/libjvm.so",
            "sha256": "fdeb2cefb4b4dad07ab07f6bb72b79d8d81b2ed5de2e93f09fb99a0e5ad71fcf",
        },
        "modules_sha256": "c4592c1cb08042d288d8021065525490a1ba1a86c11bfc68eed6ae9314da21d7",
    }
