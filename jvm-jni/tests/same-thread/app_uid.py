"""Run an installed native fixture under its Android application UID."""

import hashlib
import shlex
import subprocess
import tarfile
import tempfile
import zipfile
from pathlib import Path

PACKAGE = "dev.glibc.worker.domains.bootstrap"
ENTRY = Path(__file__).resolve().parent / "android/app-uid.sh"


def digest_file(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def installed_paths(adb, apk, abi):
    installed = (
        subprocess.check_output(
            [*adb, "shell", "pm", "path", PACKAGE], text=True
        )
        .strip()
        .removeprefix("package:")
    )
    apk_sha256 = digest_file(apk)
    installed_sha256 = subprocess.check_output(
        [*adb, "shell", "sha256sum", installed], text=True
    ).split()[0]
    if installed_sha256 != apk_sha256:
        raise SystemExit("Installed APK differs from the build")

    isa = {"arm64-v8a": "arm64", "x86_64": "x86_64"}[abi]
    return str(Path(installed).parent / "lib" / isa), apk_sha256


def app_command(adb, *command):
    return [*adb, "shell", "-T", shlex.join(["run-as", PACKAGE, *command])]


def stage_assets(adb, apk, destination):
    with tempfile.TemporaryFile() as archive:
        with (
            zipfile.ZipFile(apk) as bundle,
            tarfile.open(fileobj=archive, mode="w") as payload,
        ):
            for entry in bundle.infolist():
                if entry.is_dir() or not entry.filename.startswith("assets/"):
                    continue
                name = entry.filename.removeprefix("assets/")
                if Path(name).is_absolute() or ".." in Path(name).parts:
                    raise ValueError(f"Invalid fixture asset path: {name}")
                metadata = tarfile.TarInfo(name)
                metadata.size = entry.file_size
                with bundle.open(entry) as contents:
                    payload.addfile(metadata, contents)
            payload.add(ENTRY, arcname=ENTRY.name)
        archive.seek(0)

        subprocess.run(
            app_command(adb, "tar", "-xf", "-", "-C", destination),
            stdin=archive,
            check=True,
        )


def run_fixture(
    adb,
    apk,
    native_dir,
    profile,
    fixture,
    timeout,
    log_path,
    *,
    benchmark="",
    threads=8,
):
    uid = int(subprocess.check_output(app_command(adb, "id", "-u"), text=True))
    if uid < 10000:
        raise SystemExit(f"Expected an Android application UID, got {uid}")

    storage = subprocess.check_output(
        app_command(adb, "pwd"), text=True
    ).strip()
    stage = subprocess.check_output(
        app_command(adb, "mktemp", "-d", storage + "/cache/gw-domain-XXXXXX"),
        text=True,
    ).strip()

    try:
        stage_assets(adb, apk, stage)
        with log_path.open("wb") as log:
            result = subprocess.run(
                app_command(
                    adb,
                    "/system/bin/timeout",
                    "-s",
                    "KILL",
                    str(timeout),
                    "/system/bin/sh",
                    stage + "/" + ENTRY.name,
                    stage,
                    native_dir,
                    profile.get("deployment", "installed"),
                    fixture,
                    benchmark,
                    str(threads),
                ),
                stdout=log,
                stderr=subprocess.STDOUT,
                timeout=timeout + 15,
                check=False,
            )
        return uid, result.returncode
    finally:
        subprocess.run(app_command(adb, "rm", "-rf", stage), check=True)
