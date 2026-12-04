"""Exact test-owned JRE contracts for the embedded Snappy fixture."""

from apk_build import ARTIFACT, select

BAMBOO_ID = "bamboojdk-17-0c2fe2c-arm64-v8a"
BAMBOO_21 = "bamboojdk-21-92440dc-arm64-v8a"
BAMBOO_25 = "bamboojdk-25-a51da80-arm64-v8a"
POJAV_X86 = "pojav-17-ec28559-x86_64"
BAMBOO_JRES = {
    BAMBOO_ID: (
        17,
        5,
        "41a6cb62d4a0b89387b57c4a5a36e4a63cbf9f068a4e3f66ced639ea66e37480",
        "fdeb2cefb4b4dad07ab07f6bb72b79d8d81b2ed5de2e93f09fb99a0e5ad71fcf",
        "c4592c1cb08042d288d8021065525490a1ba1a86c11bfc68eed6ae9314da21d7",
    ),
    BAMBOO_21: (
        21,
        6,
        "9c133baaaf0638cdc44305a67b4625c5940b640a04efc4d66f28d66bda7ecebf",
        "17ad8d40f4100206fc6cfb579b02ebb988410d6f9f9df8d37a7b1f0b2fc92725",
        "68f0a3de6d7f7046132220ade7b210663bd305604c2f79dea13d887a9ad453d1",
    ),
    BAMBOO_25: (
        25,
        6,
        "1663e3e6d02566a6260a02780e784678c8b0c564366049970a36bfbbeef4e47e",
        "d3922c8a8a1163e25d3a66237218e21bf96a7f5623866f83bac51a065fd27dbe",
        "e239a867143931b36a49208a92ea6e010f44a5a5ecb58a286b403d23b2fa0456",
    ),
}
POJAV_JRES = {
    ARTIFACT: (
        "arm64-v8a",
        "a9e3a1008d6ca3ec5f6ea535ec44a725194b309e3420cb7e8dd5be6578637671",
    ),
    POJAV_X86: (
        "x86_64",
        "3661ec663202ccc7eb262ee86207665ddf290d85796f19a25a2246054c9e6884",
    ),
}
JRE_NAMES = (*BAMBOO_JRES, *POJAV_JRES)
DEFAULT_JRE = {"arm64-v8a": BAMBOO_ID}


def profile_for(name):
    if name in POJAV_JRES:
        abi, modules_sha256 = POJAV_JRES[name]
        return {**select(abi, name), "modules_sha256": modules_sha256}
    if name not in BAMBOO_JRES:
        raise ValueError(f"Unknown Snappy test artifact: {name}")

    major, family, libjava, libjvm, modules = BAMBOO_JRES[name]
    return {
        "id": name,
        "abi": "arm64-v8a",
        "major": major,
        "family": family,
        "startup": "public-layout",
        "libjava": {
            "path": "lib/libjava.so",
            "sha256": libjava,
        },
        "libjvm": {
            "path": "lib/server/libjvm.so",
            "sha256": libjvm,
        },
        "modules_sha256": modules,
    }
