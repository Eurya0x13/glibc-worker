"""Install, verify, exercise and remove only the dedicated dual-VM test APK."""

import argparse
import hashlib
import json
import re
import shlex
import subprocess
import time
import uuid
import zipfile
from pathlib import Path

from post_vm_work import verify_device_work
from stream_profile import verify_stream_apk
from verify import verify

PACKAGE = "dev.glibcworker.dualvm"


class Device:
    def __init__(self, adb, serial, package=PACKAGE):
        self.prefix = [adb, "-s", serial]
        self.package = package

    def run(self, *args, check=True, timeout=25):
        proc = subprocess.run(
            self.prefix + list(args),
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
        value = proc.stdout.decode("utf-8", "replace").strip()
        if check and proc.returncode:
            raise RuntimeError(
                f"adb {args[0]} returned {proc.returncode}: {value}"
            )
        return value

    def installed_sha(self):
        paths = self.run("shell", "pm", "path", self.package, check=False)
        match = re.fullmatch(r"package:([^\s]+/base\.apk)", paths)
        if not match:
            raise ValueError(
                f"Unable to identify installed base APK: {paths!r}"
            )
        result = self.run("shell", "sha256sum " + shlex.quote(match[1])).split()
        if not result or not re.fullmatch(r"[a-f0-9]{64}", result[0]):
            raise ValueError("Cannot verify installed APK digest")
        return result[0]

    def logs(self, since):
        return self.run(
            "logcat",
            "-d",
            "-b",
            "all",
            "-T",
            since,
            "-v",
            "threadtime,usec",
            "GWDualVM:I",
            "libc:F",
            "DEBUG:F",
            "AndroidRuntime:E",
            "*:S",
        )

    def resume_frozen_start(self, observer, output, activity):
        deadline = time.monotonic() + 15
        while (
            observer.poll() is None
            and output.stat().st_size == 0
            and time.monotonic() < deadline
        ):
            pids = self.run("shell", "pidof", self.package, check=False).split()
            if len(pids) == 1 and pids[0].isdigit():
                groups = self.run(
                    "shell", "cat", f"/proc/{pids[0]}/cgroup", check=False
                )
                if any(
                    line.endswith(":freezer:/frozen")
                    for line in groups.splitlines()
                ):
                    launch = self.run(
                        "shell",
                        "am",
                        "start",
                        "-W",
                        "-n",
                        shlex.quote(activity),
                        check=False,
                        timeout=8,
                    )
                    return (
                        launch.startswith("Starting: Intent")
                        and "Exception" not in launch
                        and "Error:" not in launch
                    )
            time.sleep(0.2)
        return False

    def instrument(self, command, output, timeout, *, resume_activity=None):
        """Keep the shell watcher attached until Android reports its result."""
        timed_out = False
        groups = {}
        resumed = False
        with (
            output.open("wb") as stdout,
            subprocess.Popen(
                self.prefix + command, stdout=stdout, stderr=subprocess.STDOUT
            ) as observer,
        ):
            try:
                if resume_activity:
                    resumed = self.resume_frozen_start(
                        observer, output, resume_activity
                    )
                returncode = observer.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                timed_out = True
                try:
                    # Disconnecting the watcher can end the application.
                    # Read cgroup membership before terminating either process.
                    pids = self.run("shell", "pidof", self.package, check=False)
                    for pid in pids.split():
                        if pid.isdigit():
                            groups[pid] = self.run(
                                "shell",
                                "cat",
                                f"/proc/{pid}/cgroup",
                                check=False,
                            )
                finally:
                    observer.kill()
                    returncode = observer.wait()
                    self.run(
                        "shell", "am", "force-stop", self.package, check=False
                    )

        codes = re.findall(
            r"^INSTRUMENTATION_CODE: (-?\d+)\s*$",
            output.read_text(errors="replace"),
            re.MULTILINE,
        )
        return {
            "stdout": output.name,
            "exit_code": returncode,
            "result_codes": [int(code) for code in codes],
            "timed_out": timed_out,
            "timeout_cgroups": groups,
            "resumed_frozen_start": resumed,
        }

    def wait_activity(self, since, nonce, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            lines = self.logs(since)
            begin = re.search(
                r"ART_BEGIN nonce=" + nonce + r" pid=(\d+)", lines
            )
            if begin:
                if re.search(
                    r"RESULT=(?:PASS|FAIL)[^\n]*\bnonce=" + nonce, lines
                ):
                    return "process reported a result"
                if not re.search(
                    r"\b" + begin[1] + r"\b",
                    self.run("shell", "pidof", PACKAGE, check=False),
                ):
                    return "process exited"
            time.sleep(1)
        return "timeout"

    def one_run(self, mode, directory, timeout, instrumentation=False):
        nonce = uuid.uuid4().hex
        guest = mode != "dual"
        destroy = mode in ("destroy", "destroy-xrs")
        stream = mode == "stream"
        exceptions = mode == "exceptions"
        prime = mode == "mapped-control"
        mapped = prime or mode == "mapped-bus"
        retained = mode == "retained" or stream or exceptions or mapped
        reduced = mode == "destroy-xrs" or retained
        since = self.run("shell", "date", "+%s") + ".000"
        if not re.fullmatch(r"[0-9]{9,12}\.000", since):
            raise ValueError("Device clock inaccessible")
        flags = {
            "guest": guest,
            "destroy": destroy,
            "xrs": reduced,
            "retained": retained,
            "stream": stream,
            "exceptions": exceptions,
            "mapped": mapped,
            "prime": prime,
        }
        if instrumentation:
            # am instrument receives string extras. The log and on-disk trace
            # verifier stays active even when the instrumentation process exits.
            self.run("shell", "am", "force-stop", PACKAGE)
            command = ["shell", "am", "instrument", "-w", "-r"]
            flag_option = "-e"
        else:
            command = ["shell", "am", "start", "-S", "-n", PACKAGE + "/.Probe"]
            flag_option = "--ez"
        for key, enabled in flags.items():
            command.extend((flag_option, key, str(enabled).lower()))
        command.extend(("-e" if instrumentation else "--es", "nonce", nonce))
        observer = None
        if instrumentation:
            command.append(PACKAGE + "/.ProbeInstrumentation")
            observer = self.instrument(
                command, directory / (nonce + ".instrumentation.txt"), timeout
            )
            problem = (
                "instrumentation timeout"
                if observer["timed_out"]
                else "instrumentation returned"
            )
        else:
            self.run(*command)
            problem = self.wait_activity(since, nonce, timeout)

        lines = self.logs(since)
        begin = re.search(r"ART_BEGIN nonce=" + nonce + r" pid=(\d+)", lines)
        pid = begin[1] if begin else None
        (directory / (nonce + ".log")).write_text(lines + "\n")
        if pid:
            crash = self.run(
                "logcat", "-d", "-b", "crash", "-T", since, "--pid=" + pid
            )
            if crash:
                (directory / (nonce + ".crash.log")).write_text(crash + "\n")
        try:
            if observer and (
                observer["timed_out"]
                or observer["exit_code"]
                or observer["result_codes"] != [-1]
            ):
                raise ValueError(
                    "Expected exactly one successful instrumentation result (Activity.RESULT_OK)"
                )
            report = verify(
                lines.splitlines(),
                guest,
                nonce,
                destroy,
                reduced,
                retained,
                stream,
                exceptions,
                mapped,
                prime,
                "instrumentation" if instrumentation else "activity",
            )
            if destroy or retained:
                report["post_vm_work"] = verify_device_work(
                    self.prefix,
                    directory,
                    nonce,
                    lines.splitlines(),
                    report["pid"],
                )
        except (
            KeyError,
            ValueError,
            RuntimeError,
            OSError,
            subprocess.SubprocessError,
        ) as error:
            stages = [
                line.split("GWDualVM", 1)[-1]
                for line in lines.splitlines()
                if "GWDualVM" in line
                and pid
                and re.search(r"\bpid=" + pid + r"\b", line)
            ]
            return {
                "mode": mode,
                "nonce": nonce,
                "status": "FAIL",
                "pid": pid,
                "error": str(error),
                "observation": problem,
                "last_stage": stages[-1:],
                **({"instrumentation": observer} if observer else {}),
            }

        if observer:
            report["instrumentation"] = observer
        return {"mode": mode, "nonce": nonce, "status": "PASS", **report}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--serial", required=True)
    parser.add_argument(
        "--instrumentation",
        action="store_true",
        help="Run in the target application without opening an Activity",
    )
    parser.add_argument("--apk", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--mode",
        choices=[
            "dual",
            "triple",
            "destroy",
            "destroy-xrs",
            "retained",
            "stream",
            "exceptions",
            "mapped-bus",
            "mapped-control",
            "fault-suite",
            "compare",
            "all",
        ],
        default="all",
    )
    parser.add_argument("--timeout", type=int, default=75)
    parser.add_argument("--rounds", type=int, default=1)
    args = parser.parse_args()
    if args.rounds <= 0 or args.timeout <= 0:
        parser.error("rounds and timeout must be positive")
    if args.mode == "stream":
        try:
            verify_stream_apk(args.apk)
        except (OSError, ValueError, zipfile.BadZipFile) as error:
            parser.error(str(error))

    directory = args.output / uuid.uuid4().hex
    directory.mkdir(parents=True)
    with args.apk.open("rb") as apk:
        sha = hashlib.file_digest(apk, "sha256").hexdigest()
    device = Device(args.adb, args.serial)
    modes = ["dual", "triple", "destroy"] if args.mode == "all" else [args.mode]
    if args.mode == "fault-suite":
        modes = ["exceptions", "mapped-bus", "mapped-control"]
    if args.mode == "compare":
        modes = ["destroy", "destroy-xrs"]
    summary = {
        "apk_sha256": sha,
        "serial": args.serial,
        "entry": "instrumentation" if args.instrumentation else "activity",
        "runs": [],
    }
    installed = False
    try:
        print(f"Evidence: {directory}", flush=True)
        listed = device.run(
            "shell", "pm", "list", "packages", PACKAGE
        ).splitlines()
        if "package:" + PACKAGE in listed:
            raise ValueError("The dedicated test package is already installed")
        # Native pages are measured after installation. Incremental delivery can
        # fail with ETIME on Android even after base.apk hashes correctly.
        device.run(
            "install",
            "--no-incremental",
            "-t",
            str(args.apk),
            timeout=175,
        )
        if device.installed_sha() != sha:
            raise ValueError("Installed digest mismatch")
        installed = True
        print(f"Installed APK verified: {sha}", flush=True)
        for round_index in range(args.rounds):
            order = (
                modes[::-1]
                if args.mode == "compare" and round_index % 2
                else modes
            )
            for mode in order:
                row = device.one_run(
                    mode, directory, args.timeout, args.instrumentation
                )
                row["round"] = round_index + 1
                summary["runs"].append(row)
                print(
                    f"{mode} {row['status']} nonce={row['nonce']} pid={row['pid']}",
                    flush=True,
                )
    except (
        OSError,
        RuntimeError,
        ValueError,
        subprocess.SubprocessError,
    ) as error:
        summary["run_error" if installed else "setup_error"] = str(error)
        raise
    finally:
        if installed:
            try:
                if device.installed_sha() != sha:
                    raise ValueError("Package changed after install")
                result = device.run("uninstall", PACKAGE)
                if result != "Success":
                    raise ValueError(f"Uninstall failed: {result}")
                summary["cleanup"] = "uninstalled"
            except (
                OSError,
                ValueError,
                RuntimeError,
                subprocess.TimeoutExpired,
            ) as error:
                summary["cleanup"] = str(error)
        (directory / "results.json").write_text(
            json.dumps(summary, indent=2) + "\n"
        )
    return (
        0
        if summary.get("cleanup") == "uninstalled"
        and all(r["status"] == "PASS" for r in summary["runs"])
        else 1
    )


if __name__ == "__main__":
    raise SystemExit(main())
