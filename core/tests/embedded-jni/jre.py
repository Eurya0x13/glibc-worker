"""Exact test-owned JRE contracts for the embedded Snappy fixture."""

from apk_build import ARTIFACT, select

BAMBOO_8 = "bamboojdk-8-741ea6b-arm64-v8a"
BAMBOO_ID = "bamboojdk-17-0c2fe2c-arm64-v8a"
BAMBOO_21 = "bamboojdk-21-92440dc-arm64-v8a"
BAMBOO_25 = "bamboojdk-25-a51da80-arm64-v8a"
BAMBOO_X86_8 = "bamboojdk-8-656dbb2-x86_64"
BAMBOO_X86_17 = "bamboojdk-17-13c0548-x86_64"
BAMBOO_X86_21 = "bamboojdk-21-2b40181-x86_64"
BAMBOO_X86_25 = "bamboojdk-25-335e10f-x86_64"
POJAV_X86 = "pojav-17-ec28559-x86_64"
BAMBOO_JRES = {
    BAMBOO_8: (
        "arm64-v8a",
        8,
        1,
        "28b50a73fcad605f1470f110e110e51227985949f02d13387e08269e674e3193",
        "a4e7d7bd33fd54ca98caf253944a82614ca63878fcb020286ea363efe3e5e9ba",
        "883d54ba31ff0c6503fdef4b33c84ede996b98ad62c774c3258298f0b5694c78",
    ),
    BAMBOO_ID: (
        "arm64-v8a",
        17,
        5,
        "41a6cb62d4a0b89387b57c4a5a36e4a63cbf9f068a4e3f66ced639ea66e37480",
        "fdeb2cefb4b4dad07ab07f6bb72b79d8d81b2ed5de2e93f09fb99a0e5ad71fcf",
        "c4592c1cb08042d288d8021065525490a1ba1a86c11bfc68eed6ae9314da21d7",
    ),
    BAMBOO_21: (
        "arm64-v8a",
        21,
        6,
        "9c133baaaf0638cdc44305a67b4625c5940b640a04efc4d66f28d66bda7ecebf",
        "17ad8d40f4100206fc6cfb579b02ebb988410d6f9f9df8d37a7b1f0b2fc92725",
        "68f0a3de6d7f7046132220ade7b210663bd305604c2f79dea13d887a9ad453d1",
    ),
    BAMBOO_25: (
        "arm64-v8a",
        25,
        6,
        "1663e3e6d02566a6260a02780e784678c8b0c564366049970a36bfbbeef4e47e",
        "d3922c8a8a1163e25d3a66237218e21bf96a7f5623866f83bac51a065fd27dbe",
        "e239a867143931b36a49208a92ea6e010f44a5a5ecb58a286b403d23b2fa0456",
    ),
    BAMBOO_X86_8: (
        "x86_64",
        8,
        1,
        "ad09faa1a1e6b132eecdb25658b925114512b93e4a3a15c89b05bc504625b17e",
        "b7e6cac3dc29b9ef4ab297af15a42dc4eac09fe6049b88a6be26c6d410e77570",
        "2529923c0356ffcda46af0cc9fb00b5cfefa50de8a78660362439161999f87ef",
    ),
    BAMBOO_X86_17: (
        "x86_64",
        17,
        5,
        "13897d72b1a446017adb62f220fc69f51f225d6301bdb69b8448e51ceccd6220",
        "eda930d39d0dc927143089f5f6486615698601745845e357b0cdb8e4b41f50ff",
        "00e529360be835c3909081f6bb1c3d980f8b98474be17e57fbeba6f3b7e14b13",
    ),
    BAMBOO_X86_21: (
        "x86_64",
        21,
        6,
        "3ef309d4fd5311d90422fb411b0263ba8cde1b6dfa39348a673bbf22cc2e55dc",
        "7815527cc4dc6c3227926c9b36e43c1125dcc3765ead8c221a599702dd040bd9",
        "ba4e4c82ee8412d6e211fd22919755cdbd8466206e35920ad4c8bc2211c6c3a5",
    ),
    BAMBOO_X86_25: (
        "x86_64",
        25,
        6,
        "af4d3c3e426b33eb3877049d3571aa6f94ca832a2a46b7a912fdaa2021abe544",
        "2ab66d5d5cd6d2fd309a3147fb18e142ff23a3535276d4b091348043e7c58ca4",
        "e720b29bf107a649e006d29149cfb46503b9784617cea99ca818c5e1a96c4be2",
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
DEFAULT_JRE = {"arm64-v8a": BAMBOO_ID, "x86_64": BAMBOO_X86_17}


def profile_for(name):
    if name in POJAV_JRES:
        abi, modules_sha256 = POJAV_JRES[name]
        return {
            **select(abi, name),
            "classes": {"path": "lib/modules", "sha256": modules_sha256},
        }
    if name not in BAMBOO_JRES:
        raise ValueError(f"Unknown Snappy test artifact: {name}")

    abi, major, family, libjava, libjvm, classes = BAMBOO_JRES[name]
    boot_lib = "lib"
    if major == 8:
        boot_lib = "lib/aarch64" if abi == "arm64-v8a" else "lib/amd64"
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
