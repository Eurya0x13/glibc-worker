"""Exact artifacts for the isolated GNU allocator / HotSpot JNI test."""

import hashlib
import shutil
import subprocess
import zipfile

# The streaming JNI carrier and control used these exact GNU images.
# These pins apply only to the test APK. They add no production admission rule.
IMAGES = {
    "libtrial_libc.so": (
        "libc.so.6",
        "2e287bc16c19cae1d4d8e2b3a2b82e0922fa03a9adba2c1cec8c0cd126e5f312",
    ),
    "libtrial_loader.so": (
        "ld-linux-aarch64.so.1",
        "901b34394ba812982fb1ce4c6cea945c3e6f0337417a325d9abffdd5152227c6",
    ),
    "libtrial_lz4.so": (
        "libtrial_stream.so",
        "25f2e16f54b0232d281fc882ba88c3fb6a4d4ae80c9df35d3c3e19457be8b7cc",
    ),
}
LIBM_INPUT = "4fe7522faa94d23fd1ad300b336abc2a58dd3c805075fd34432455b5888ab3eb"
LIBM_PACKAGED = (
    "f06eac8b2985231357abe7a0310edbb1784c7e528a8101c8eb6ec8edef02a280"
)


def check(stream, expected, name):
    if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
        raise ValueError("Unverified stream probe artifact: " + name)


def stage_stream(provider, libm, destination):
    for name, (source, expected) in IMAGES.items():
        target = destination / name
        shutil.copyfile(provider / source, target)
        with target.open("rb") as copied:
            check(copied, expected, name)
    with libm.open("rb") as data:
        check(data, LIBM_INPUT, "unstripped GNU libm")
    target = destination / "libtrial_m.so"
    subprocess.run(
        ["aarch64-linux-gnu-strip", "--strip-debug", libm, "-o", target],
        check=True,
    )
    with target.open("rb") as copied:
        check(copied, LIBM_PACKAGED, target.name)


def verify_stream_apk(apk):
    required = {name: digest for name, (_, digest) in IMAGES.items()}
    required["libtrial_m.so"] = LIBM_PACKAGED
    with zipfile.ZipFile(apk) as bundle:
        names = bundle.namelist()
        for name, expected in required.items():
            member = "lib/arm64-v8a/" + name
            if names.count(member) != 1:
                raise ValueError(
                    "Missing or duplicate stream member: " + member
                )
            with bundle.open(member) as data:
                check(data, expected, name)
