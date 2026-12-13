"""Exact test-owned JRE contracts for the embedded Snappy fixture."""

from apk_build import ARTIFACT, select

BAMBOO_8 = "bamboojdk-8-c99cfa9-arm64-v8a"
BAMBOO_ID = "bamboojdk-17-ef766d3-arm64-v8a"
BAMBOO_17_V011 = "bamboojdk-17-bce66e3-arm64-v8a"
BAMBOO_21 = "bamboojdk-21-9f51230-arm64-v8a"
BAMBOO_21_V011 = "bamboojdk-21-060c4f7-arm64-v8a"
BAMBOO_25 = "bamboojdk-25-294a81f-arm64-v8a"
BAMBOO_JRES = {
    BAMBOO_8: (
        "arm64-v8a",
        8,
        1,
        "627141339b19a53372937dec9edbbe979e31d4cd2a3c5dd0e0e562241a41bb7a",
        "5348a4d28e4669b34013b18a0f09d76cadd16e4f2e801be6aa832ae7f3ba0647",
        "ac09773d56ed6f5fb1a75a103ccf748381c2cc91baa11db77cfc5e0da8bbe854",
    ),
    BAMBOO_ID: (
        "arm64-v8a",
        17,
        5,
        "8dbeddca205f71157e2909897834c756a61e25f49c4736037450dae99a2ee9d9",
        "d3f23e3426417366d73358d5aaad7709813c0fca994f0c5dd04753b7d45dc553",
        "718a6fc3f375ad2d8c7ebd06ad9ecceb90d15c7f0dcfada756a930553f6c6c79",
    ),
    BAMBOO_17_V011: (
        "arm64-v8a",
        17,
        5,
        "8dbeddca205f71157e2909897834c756a61e25f49c4736037450dae99a2ee9d9",
        "06deffaab192b58043b1efcbbda9b1a6755370274a45ed223e64d6d9cbf7ab05",
        "718a6fc3f375ad2d8c7ebd06ad9ecceb90d15c7f0dcfada756a930553f6c6c79",
    ),
    BAMBOO_21: (
        "arm64-v8a",
        21,
        6,
        "9c133baaaf0638cdc44305a67b4625c5940b640a04efc4d66f28d66bda7ecebf",
        "79ee7f45847f7edd728ecd28d22e7274097f944dd281d09d241e6125aa3e1958",
        "68f0a3de6d7f7046132220ade7b210663bd305604c2f79dea13d887a9ad453d1",
    ),
    BAMBOO_21_V011: (
        "arm64-v8a",
        21,
        6,
        "9c133baaaf0638cdc44305a67b4625c5940b640a04efc4d66f28d66bda7ecebf",
        "cd335e51549c5b9136fa5531860d50feeb850232720b18a31b142c1a4bb911af",
        "68f0a3de6d7f7046132220ade7b210663bd305604c2f79dea13d887a9ad453d1",
    ),
    BAMBOO_25: (
        "arm64-v8a",
        25,
        6,
        "5d0d9ab0baf08cc995ba275c689e6b5ae7717e8531187ef65d51e6723adc19d7",
        "d750dcc32dbec464d9185cd32d5ef444c3f1c73575b0472d1c4e76a1e1c36cb9",
        "e239a867143931b36a49208a92ea6e010f44a5a5ecb58a286b403d23b2fa0456",
    ),
}
POJAV_JRES = {
    ARTIFACT: (
        "arm64-v8a",
        "a9e3a1008d6ca3ec5f6ea535ec44a725194b309e3420cb7e8dd5be6578637671",
    ),
}
JRE_NAMES = (*BAMBOO_JRES, *POJAV_JRES)
DEFAULT_JRE = {"arm64-v8a": BAMBOO_ID}


def profile_for(name):
    if name in POJAV_JRES:
        abi, modules_sha256 = POJAV_JRES[name]
        return {
            **select(abi, name),
            "classes": {"path": "lib/modules", "sha256": modules_sha256},
        }
    if name not in BAMBOO_JRES:
        raise ValueError(f"Unknown Snappy test artifact: {name}")

    return bamboo_layout(name, *BAMBOO_JRES[name])


def bamboo_layout(name, abi, major, family, libjava, libjvm, classes):
    if abi != "arm64-v8a":
        raise ValueError("Android JRE requires arm64-v8a")
    boot_lib = "lib/aarch64" if major == 8 else "lib"
    return {
        "id": name,
        "abi": abi,
        "major": major,
        "family": family,
        "startup": "public-layout",
        "libjava": {
            "path": f"{boot_lib}/libjava.so",
            "sha256": libjava,
        },
        "libjvm": {
            "path": f"{boot_lib}/server/libjvm.so",
            "sha256": libjvm,
        },
        "classes": {
            "path": "lib/rt.jar" if major == 8 else "lib/modules",
            "sha256": classes,
        },
    }
