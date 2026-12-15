"""Rehearse the ILCE-6400 FW 2.00 joint SD boot on copies of one camera's /setting and /etc.

The gate before the supervised camera test (spec #65 in markwhat1/a6400-wifi, decision 8). From the
repository root, on a clean commit:

    python -m tools.research.a6400_sd_boot_rehearsal [--images DIR] [--out DIR]

One run builds the joint package, checks that it unpacks within the camera's 1 MiB ``/tmp_bt``, extracts
``nflasha2.img`` (vfat ``/setting``) and ``nflasha10.img``
(vfat ``/etc``) with ``7z``, and takes the trees through the camera test: ``backup-etc``, the backup
receipt gate, the lock left by an install whose worker died (on its own copy of the trees), an inert
install, marker removal, starts without and with the card, the two-strike stop
and its supervised reset, the strike clear, log rotation, the repair of an empty and of a missing
``/etc/ld.so.preload`` (each on its own copy of the trees) and uninstall. It then runs the WiFiSync
adapter shim (``autostart_no_cfg``) and the Unicorn core test (auto-on). The installer runs through its
public CLI with ``--transport debugger``; its command prefix is this module's ``fake-debugger``
command, which serves the trees and runs the generated worker with ``sh``. The installed SD worker runs
in ``tests/mlv2_sd_boot_harness.py``. No camera, card or network.

The result is ``<out>/result-<date>.md``. It reads FAIL from the moment a run starts until every step
has passed, and earlier results move to ``<out>/superseded/``, so an old PASS never stands in for this
run. A PASS names the commit and the hashes of the only artifacts it covers. Exit 0 is PASS, 1 is FAIL,
2 is a refused command line.

Inputs and setup: ``7z``, ``gcc``, ``uv``, the ARM cross toolchain that ``scripts/spec65_pytest.sh``
finds (``SPEC65_ARMTC_ENV``), the camera's ``libc-2.11.2.so`` with its ``ld-linux.so.3`` (the same
script's ``SPEC65_COMPACT_LIBC`` names the default path and is the override; without them the build step
fails), and the two flash images.

Python because it is orchestration around the Python installer and the Python worker harness
(``tools/AGENTS.md``).
"""

from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import errno
import hashlib
import json
import os
import re
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tarfile
import time
import traceback
import uuid
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Protocol

from project_paths import PROJECT_ROOT
from tests import mlv2_sd_boot_harness as harness
from tools.research import a6400_sd_boot_install as installer
from tools.research import package_mlv2_sd as packager

MODULE = "tools.research.a6400_sd_boot_rehearsal"
DEFAULT_IMAGES = Path("/mnt/c/a6400/flash-image/in")
DEFAULT_OUT = Path.home() / "Claude-Code/_scratch/a6400-office/spec31/rehearsal"
SETTING_IMAGE = "nflasha2.img"
ETC_IMAGE = "nflasha10.img"
# SMOD v2 header flags RELOC | AUTO_ON | SUBMENU (mlv2.h).
WIFISYNC_AUTO_ON_FLAGS = 0x2C
# Run from the repository root; a test replaces it with a deliberately broken installer.
INSTALLER_COMMAND = (sys.executable, "-m", "tools.research.a6400_sd_boot_install")
# The worker writes its receipt before it gives up the lock, so a run can return first.
UNLOCK_SECS = 10.0
# A camera folder that holds this subfolder gets its ``mv`` (STOP_MV) ahead of the host's. Only the
# dead-run-lock step makes one, on its own copy, and it removes it once the worker is stopped.
STOP_DIR = "stop-worker"
STOP_SECS = 60.0
KILL_SECS = 10.0
COMPANIONS = {installer.HOOK_NAME, installer.SCRIPT_NAME, installer.READER_NAME}
DEBUGGER_EXE = installer.DEBUGGER_EXE
DEBUGGER_LINE = installer.DEBUGGER_PRELOAD_ENTRY.encode("ascii") + b"\n"
CLEAR_SECS = 60
LOG_LIMIT = 8192
SAFE_PATH = "/usr/bin:/bin"
OWNER_FLAGS = [
    "--owner-authorized-sd-boot",
    "--confirm-firmware-200",
    "--permit-control-pipe",
]
# The camera test runbook's own exec commands, rehearsed here as written there.
MARKER_REMOVE_COMMAND = (
    "rm /setting/disable_sd_boot && sync && [ ! -e /setting/disable_sd_boot ]"
    " && echo MARKER_REMOVED"
)
MARKER_CREATE_COMMAND = (
    "echo 1 > /setting/disable_sd_boot && sync && [ -f /setting/disable_sd_boot ]"
    " && echo MARKER_PRESENT"
)
STRIKE_RESET_COMMAND = (
    "echo 0 > /setting/mlv2_sd_strikes.tmp"
    " && mv -f /setting/mlv2_sd_strikes.tmp /setting/mlv2_sd_strikes"
    " && sync && cat /setting/mlv2_sd_strikes"
)
RUNBOOK_COMMANDS = (MARKER_REMOVE_COMMAND, MARKER_CREATE_COMMAND, STRIKE_RESET_COMMAND)
# mods/wifisync/test_adapter_shim.c, t_sd_autostart.
AUTOSTART_SHIM_CHECKS = (
    "sd_autostart_cfg_missing_refused",
    "sd_autostart_with_cfg_starts",
    "sd_autostart_cfg_empty_refused",
    "sd_autostart_cfg_read_failed_refused",
    "sd_autostart_sta_overlay_only_refused",
    "sd_autostart_refused_then_off_on_hotspot",
    "no_sd_managed_no_cfg_hotspot",
)
STAND_INS = (
    (
        "the camera: directories on this PC's file system, not mounted vfat, so file modes, name "
        "case and free space are not tested, and the worker's mount check is skipped"
    ),
    "the USB debugger: this module's fake-debugger command, with the daemon's five-second limit",
    "/version.txt and the debugger's info text: the values the installer expects",
    "the /etc partition that backup-etc reads: 12,582,912 synthetic bytes",
    "the preload hook: a host model of sd_boot_hook.c's checks; the built ARM hook did not run",
    (
        "/tmp_bt: a directory with no size limit; the tmp-bt-fit step computes the peak, and counts only "
        "the worker's files, not the firmware's; the installer's lock sits there too, and its check that "
        "/tmp_bt is in RAM is skipped"
    ),
    "BusyBox: the host's dash and coreutils, limited to applets the camera has",
    (
        "the dead install worker: a stand-in mv stopped it with SIGSTOP just before its rename onto "
        "/etc/ld.so.preload, the installer was ended with SIGTERM, and the worker was then killed with "
        "SIGKILL; its process entry was this PC's /proc, and a worker that dies anywhere else was not tried"
    ),
    (
        "the damaged preload: a file emptied or removed on this PC while the fake debugger still answers; "
        "a camera restarted with such a file does not start the debugger, and this repair cannot reach it"
    ),
    "the card reader and guard: scripts; the built ARM reader and guard did not run",
    "im.elf, /proc, the card device and the clock: the harness's files and fake time",
    "WiFiSync in the Unicorn scenario: a stub mod; the adapter shim runs the real source on the host",
)


class StepFailed(Exception):
    """A rehearsal step saw something other than what the spec requires."""


def expect(ok: bool, message: str) -> None:
    if not ok:
        raise StepFailed(message)


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


# Fake debugger: the command prefix the installer is given.

_CAMERA_PATH = re.compile(r"(?<![\w./-])/(tmp/jiritsu|tmp_bt|setting|etc)(?=[/\s]|$)")
_NONCE = re.compile(r"(?<![0-9a-f])[0-9a-f]{32}(?![0-9a-f])")
_WORKER_STAT = re.compile(r"/proc/[0-9]+/stat")
# The line an install prints, from which a person copies repair-preload's two values.
_SAVED_PRELOAD = re.compile(
    r"^original /etc/ld\.so\.preload saved as (.+) \(\d+ bytes, sha256 ([0-9a-f]{64})\)$",
    re.MULTILINE,
)
# The command a person copies from a run that did not give up its lock, or was refused by one.
_CLEAR_LOCK = re.compile(r"--mode clear-lock --lock-nonce ([0-9a-f]{32})(?![0-9a-f])")
_INFO = (
    "A6400_USB_DEBUG_V1\nprotocol=2\npid={pid}\nuid=0\neuid=0\ngid=0\n"
    "transport=usb_extcmd\ntransports=usb_extcmd,a6400_dbg\nfeature=0x23\n"
)


# The worker's last step before its rename onto ld.so.preload ends here: it is stopped, as if it hung,
# and this process waits beside it. When the rehearsal is gone it kills the worker, so that not even a
# killed rehearsal leaves a stopped process behind.
STOP_MV = """#!/bin/sh
for target; do :; done
case "$target" in
*/etc/ld.so.preload)
    worker=$PPID
    kill -STOP "$worker"
    while [ -d "/proc/$worker" ] && [ -d /proc/{owner} ]; do sleep 0.2; done
    kill -KILL "$worker" 2>/dev/null
    exit 1 ;;
esac
exec /usr/bin/mv "$@"
"""


def arm_worker_stop(camera: Path, owner: int) -> None:
    """The next worker on ``camera`` stops before it renames the preload, for as long as ``owner`` lives."""
    folder = camera / STOP_DIR
    folder.mkdir()
    (folder / "mv").write_text(STOP_MV.format(owner=owner), encoding="ascii")
    (folder / "mv").chmod(0o755)


def lock_environment(camera: Path) -> tuple[str, str]:
    """The variable that only ``_fake_exec`` sets, and to a path inside this one camera folder."""
    return "MLV2_TEST_LOCK", str(camera / installer.LOCK_PATH.lstrip("/"))


def exec_processes(camera: Path) -> list[int]:
    """The live processes that a fake exec on ``camera`` started, stopped ones included."""
    mark = "=".join(lock_environment(camera)).encode()
    found = []
    for entry in Path("/proc").iterdir():
        # A process may end while it is looked at, and another user's cannot be read.
        with contextlib.suppress(OSError):
            if entry.name.isdigit() and mark in (entry / "environ").read_bytes().split(
                b"\0"
            ):
                found.append(int(entry.name))
    return found


def kill_exec_processes(camera: Path) -> None:
    deadline = time.monotonic() + KILL_SECS
    while left := exec_processes(camera):
        expect(time.monotonic() < deadline, f"processes {left} outlived SIGKILL")
        for pid in left:
            with contextlib.suppress(ProcessLookupError):
                os.kill(pid, signal.SIGKILL)
        time.sleep(0.05)


def _fake_exec(camera: Path, command: str) -> int:
    """Run one exec on the trees. Only the installer's own commands and the runbook's are known."""
    found = _NONCE.search(command)
    nonce = found.group() if found else ""
    known = list(RUNBOOK_COMMANDS)
    if nonce:
        worker = installer.stage_paths(nonce)["worker"]
        known += [
            installer.stage_command(nonce),
            installer.launch_command(worker, nonce),
            installer.unlock_command(nonce, claimed=True),
            installer.unlock_command(nonce, claimed=False),
        ]
    if command not in known:
        print(f"Debugger: fake debugger refuses exec {command!r}", file=sys.stderr)
        return 1
    paths = installer.stage_paths(nonce) if nonce else {"dir": "", "done": ""}
    stage = camera / paths["dir"].lstrip("/")
    env = {
        # The host's own tools by their system path, only ever on this run's trees.
        "PATH": SAFE_PATH,
        "LC_ALL": "C",
        "MLV2_TEST_NO_BUSYBOX": "1",
        "MLV2_TEST_SKIP_MOUNT_CHECK": "1",
        "MLV2_TEST_SETTING_ROOT": str(camera / "setting"),
        "MLV2_TEST_ETC_ROOT": str(camera / "etc"),
        "MLV2_TEST_STAGE_DIR": str(stage),
        "MLV2_TEST_DONE_FILE": str(camera / paths["done"].lstrip("/")),
        "MLV2_TEST_OUT_LOG": str(stage / "worker.log"),
        **dict([lock_environment(camera)]),
    }
    if (camera / STOP_DIR).is_dir():
        env["PATH"] = f"{camera / STOP_DIR}:{SAFE_PATH}"
    # This PC has no /bin/busybox: its own tools stand in, as MLV2_TEST_NO_BUSYBOX does in the worker.
    local = _CAMERA_PATH.sub(
        lambda m: f"{camera}/{m.group(1)}", command.replace("/bin/busybox ", "")
    )
    # a6400_usb_debugd.c execute(): a new process group, killed if the shell or its output pipe is
    # still open after five seconds.
    proc = subprocess.Popen(
        ["/bin/sh", "-c", local],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )
    try:
        output, _ = proc.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGKILL)
        proc.communicate()
        print("Debugger: Camera error -110: exec timed out", file=sys.stderr)
        return 1
    print(output.decode("utf-8", "replace"), end="")
    return proc.returncode


def fake_debugger(argv: list[str]) -> int:
    """``fake-debugger CAMERA_DIR <subcommand>``: ``tools.camera_debugger``'s output for four commands."""
    camera = Path(argv[0])
    with (camera / "debugger-calls.jsonl").open("a", encoding="utf-8") as log:
        log.write(json.dumps(argv[1:]) + "\n")
    parser = argparse.ArgumentParser(prog="fake-debugger")
    sub = parser.add_subparsers(dest="operation", required=True)
    sub.add_parser("info")
    sub.add_parser("exec").add_argument("command")
    push = sub.add_parser("push")
    push.add_argument("local", type=Path)
    push.add_argument("remote")
    read = sub.add_parser("read")
    read.add_argument("path")
    read.add_argument("--output", type=Path, required=True)
    read.add_argument("--limit", type=int, default=2 * 1024 * 1024)
    args = parser.parse_args(argv[1:])
    if args.operation == "info":
        print(_INFO.format(pid=os.getpid()), end="")
        return 0
    if args.operation == "exec":
        return _fake_exec(camera, args.command)
    if args.operation == "push":
        target = camera / args.remote.lstrip("/")
        data = args.local.read_bytes()
        if not target.parent.is_dir() or len(data) > 1024 * 1024:
            print(
                f"Debugger: Camera error 1: cannot create {args.remote}",
                file=sys.stderr,
            )
            return 1
        target.write_bytes(data)
        digest = sha256_file(target)
        print(
            json.dumps(
                {"bytes": len(data), "sha256": digest, "readback_verified": True}
            )
        )
        return 0
    # The installer's workers are processes of this PC, so their /proc entries are too.
    source = (
        Path(args.path)
        if _WORKER_STAT.fullmatch(args.path)
        else camera / args.path.lstrip("/")
    )
    if not source.is_file():
        print("Debugger: Camera error -2: No such file or directory", file=sys.stderr)
        return 1
    data = source.read_bytes()
    args.output.write_bytes(data[: args.limit])
    if len(data) > args.limit:
        print("\n[Read limit reached]")
    return 0


# The rehearsal's real inputs, replaceable in tests.


@dataclass(frozen=True)
class SourceState:
    commit: str
    branch: str
    dirty: tuple[str, ...]


class Parts(Protocol):
    def source_state(self) -> SourceState: ...

    def build(self, dest: Path) -> None: ...

    def extract(self, setting: Path, etc: Path) -> list[str]: ...

    def shim(self, work: Path) -> tuple[int, list[str]]: ...

    def unicorn(self, build: Path, work: Path) -> tuple[int, list[str]]: ...


class RealParts:
    def __init__(self, images: Path) -> None:
        self.images = images

    def _git(self, *args: str) -> str:
        return subprocess.run(
            ["git", "-C", str(PROJECT_ROOT), *args],
            capture_output=True,
            text=True,
            check=True,
        ).stdout

    def source_state(self) -> SourceState:
        return SourceState(
            self._git("rev-parse", "HEAD").strip(),
            self._git("branch", "--show-current").strip() or "(detached)",
            tuple(self._git("status", "--porcelain").splitlines()),
        )

    def _script(self, script: str, log: Path, *args: str) -> tuple[int, list[str]]:
        """Run bash with the spec's check settings (ARM toolchain, Python packages); output to ``log``."""
        prelude = (
            "set -euo pipefail; . scripts/spec65_pytest.sh; spec65_toolchain; "
            "unset CI_SKIP_SYSROOT; "
        )
        with log.open("wb") as out:
            rc = subprocess.run(
                ["bash", "-c", prelude + script, "rehearsal", *args],
                cwd=PROJECT_ROOT,
                stdout=out,
                stderr=subprocess.STDOUT,
                check=False,
            ).returncode
        return rc, log.read_text(encoding="utf-8", errors="replace").splitlines()

    def build(self, dest: Path) -> None:
        log = dest.parent / "build.log"
        rc, lines = self._script(
            'MLV2_ILCE6400_FORM=joint MLV2_COMPACT_LIBC="$SPEC65_COMPACT_LIBC"'
            " bash tools/native_camera/mlv2/build_wsl.sh"
            ' "$1" --target ilce_6400',
            log,
            str(dest),
        )
        expect(rc == 0, f"joint build exited {rc}: {' / '.join(lines[-3:])} ({log})")

    def extract(self, setting: Path, etc: Path) -> list[str]:
        notes = []
        for name, dest in ((SETTING_IMAGE, setting), (ETC_IMAGE, etc)):
            image = self.images / name
            expect(
                image.is_file(),
                f"no flash image {image}; name its folder with --images",
            )
            proc = subprocess.run(
                ["7z", "x", "-y", "-bd", f"-o{dest}", str(image)],
                capture_output=True,
                text=True,
                check=False,
            )
            expect(
                proc.returncode == 0,
                f"7z exited {proc.returncode} on {image}: {proc.stderr.strip()}",
            )
            notes.append(f"{name} sha256 {sha256_file(image)}")
        return notes

    def shim(self, work: Path) -> tuple[int, list[str]]:
        from tests.test_wifisync_adapter_shim import build_and_run

        result = build_and_run(work)
        (work / "shim.log").write_text(result.stdout + result.stderr, encoding="utf-8")
        return result.returncode, result.stdout.splitlines()

    def unicorn(self, build: Path, work: Path) -> tuple[int, list[str]]:
        return self._script(
            '"${SPEC65_PY[@]}" -m tools.native_camera.mlv2.test_mlv2_unicorn "$1"',
            work / "unicorn.log",
            str(build),
        )


# Host model of the preload hook.


def marker_is_absent(marker: Path) -> bool:
    """The hook's ``access(DISABLE_FLAG, F_OK) == -ENOENT``: a lookup that fails any other way is not absence.

    ``Path.exists()`` is no model of it: it reports some failed lookups, such as ELOOP, as absent.
    """
    try:
        os.stat(marker)
    except OSError as exc:
        return exc.errno == errno.ENOENT
    return False


def hook_would_launch(camera: Path, exe: str = DEBUGGER_EXE) -> bool:
    """The joint hook's launch predicate (``sd_boot_hook.c`` ``launch()``, the ``#else`` branch).

    The hook is loaded when ``/etc/ld.so.preload`` names it and the file exists. It starts the worker
    only inside the USB debugger, as root (taken as given), while the lookup of
    ``/setting/disable_sd_boot`` fails with ENOENT and ``/setting/mlv2_sd_boot.sh`` is readable.
    """
    setting = camera / "setting"
    preload = camera / "etc/ld.so.preload"
    lines = preload.read_bytes().split(b"\n") if preload.is_file() else []
    loaded = (
        installer.PRELOAD_ENTRY.encode("ascii") in lines
        and (setting / installer.HOOK_NAME).is_file()
    )
    return (
        loaded
        and exe == DEBUGGER_EXE
        and marker_is_absent(setting / "disable_sd_boot")
        and os.access(setting / installer.SCRIPT_NAME, os.R_OK)
    )


def tree_hashes(root: Path) -> dict[str, str]:
    """Relative path to SHA-256 of every file under ``root`` (``dir`` for a directory)."""
    return {
        path.relative_to(root).as_posix(): "dir" if path.is_dir() else sha256_file(path)
        for path in sorted(root.rglob("*"))
    }


def tree_changes(before: dict[str, str], after: dict[str, str]) -> set[str]:
    return {k for k in before.keys() | after.keys() if before.get(k) != after.get(k)}


Trees = tuple[dict[str, str], dict[str, str]]


def camera_trees(camera: Path) -> Trees:
    return tree_hashes(camera / "setting"), tree_hashes(camera / "etc")


@dataclass
class Step:
    name: str
    title: str
    run: Callable[[], list[str]]
    status: str = "NOT RUN"
    notes: list[str] = field(default_factory=list)


class Rehearsal:
    """One run: its folder, its camera trees and its steps, in order."""

    def __init__(self, run_dir: Path, parts: Parts) -> None:
        self.run_dir = run_dir
        self.parts = parts
        self.camera = run_dir / "camera"
        self.setting = self.camera / "setting"
        self.etc = self.camera / "etc"
        self.build_dir = run_dir / "build"
        # The installer writes only under the checkout's artifacts/; moved into the run at the end.
        self.installer_out = (
            PROJECT_ROOT
            / "artifacts"
            / "a6400-sd-boot-rehearsal"
            / f"{run_dir.name}-{uuid.uuid4().hex[:8]}"
        )
        self.receipt = self.installer_out / "backup" / installer.BACKUP_RECEIPT_NAME
        self.source: SourceState | None = None
        self.artifacts: dict[str, str] = {}
        self.preload: dict[str, bytes] = {}
        self.before: Trees = ({}, {})
        # The path and SHA-256 of the saved original, as the install printed them.
        self.saved_preload = ("", "")
        self.rig: harness.SdBootRig | None = None
        self.steps = [
            Step("source", "The checkout is one clean commit", self.check_source),
            Step("joint-package", "Build and check the joint package", self.build),
            Step("tmp-bt-fit", "The package unpacks within /tmp_bt", self.tmp_bt_fit),
            Step("trees", "Copy /setting and /etc from the flash images", self.trees),
            Step("backup-etc", "backup-etc on a synthetic partition", self.backup),
            Step("receipt-gate", "Install without the receipt is refused", self.gate),
            Step(
                "dead-run-lock",
                "The lock of a dead install is cleared, then an install succeeds",
                self.dead_run_lock,
            ),
            Step("inert-install", "Inert install with the receipt", self.install),
            Step("inert-hook", "The marker keeps the hook from launching", self.inert),
            Step("marker-removal", "Marker removal arms the hook", self.arm),
            Step("no-card", "A start without the card only logs", self.no_card),
            Step("two-strikes", "Two failed starts, then a strike stop", self.strikes),
            Step("strike-reset", "Supervised strike reset, then a start", self.reset),
            Step("strike-clear", "One strike clears to 0 exactly once", self.clear),
            Step("log-rotation", "The full boot log rotates", self.rotation),
            Step(
                "damaged-preload",
                "An empty and a missing preload are repaired, then uninstalled",
                self.damaged_preload,
            ),
            Step("uninstall", "Uninstall removes only its own pieces", self.uninstall),
            Step("wifisync-shim", "WiFiSync refuses without its config", self.shim),
            Step("unicorn-auto-on", "The core switches WiFiSync on", self.unicorn),
            Step(
                "unchanged", "The commit and artifacts did not change", self.unchanged
            ),
        ]

    def run(self) -> bool:
        self.run_dir.mkdir(mode=0o700)
        try:
            for step in self.steps:
                print(f"[{step.name}] {step.title}", flush=True)
                try:
                    step.notes = step.run()
                except StepFailed as exc:
                    step.status, step.notes = "FAIL", [str(exc)]
                except Exception as exc:  # noqa: BLE001 - any crash is a recorded FAIL
                    step.status = "FAIL"
                    step.notes = [f"{type(exc).__name__}: {exc}"]
                    (self.run_dir / "traceback.txt").write_text(
                        traceback.format_exc(), encoding="utf-8"
                    )
                else:
                    step.status = "PASS"
                print(
                    f"[{step.name}] {step.status}: {'; '.join(step.notes)}", flush=True
                )
                if step.status == "FAIL":
                    return False
            return True
        finally:
            if self.installer_out.exists():
                shutil.move(self.installer_out, self.run_dir / "installer")
                with contextlib.suppress(OSError):
                    self.installer_out.parent.rmdir()

    # Calls into the pieces under rehearsal.

    def prefix(self, camera: Path) -> list[str]:
        return [sys.executable, "-m", MODULE, "fake-debugger", str(camera)]

    def calls(self, camera: Path) -> list[list[str]]:
        log = camera / "debugger-calls.jsonl"
        if not log.exists():
            return []
        return [
            json.loads(line) for line in log.read_text(encoding="utf-8").splitlines()
        ]

    def installer_argv(self, camera: Path, *args: str) -> list[str]:
        return [
            *INSTALLER_COMMAND,
            *args,
            *OWNER_FLAGS,
            "--transport",
            "debugger",
            "--debugger-cmd",
            shlex.join(self.prefix(camera)),
            "--yes",
        ]

    def installer(self, camera: Path, *args: str) -> tuple[int, str]:
        """One installer run on ``camera``. After exit 0 its worker must have given up the lock."""
        proc = subprocess.run(
            self.installer_argv(camera, *args),
            cwd=PROJECT_ROOT,
            capture_output=True,
            text=True,
            timeout=600,
            check=False,
        )
        if proc.returncode == 0:
            self.expect_unlocked(camera, UNLOCK_SECS)
        return proc.returncode, proc.stdout + proc.stderr

    def expect_unlocked(self, camera: Path, wait: float = 0) -> None:
        """The installer's lock, the only thing kept in this ``/tmp_bt``, is gone within ``wait`` seconds."""
        deadline = time.monotonic() + wait
        while left := sorted(p.name for p in (camera / "tmp_bt").iterdir()):
            expect(time.monotonic() < deadline, f"the installer left {left} in /tmp_bt")
            time.sleep(0.05)

    def exec(self, command: str, answer: str) -> None:
        """A runbook exec, through the same fake prefix as the installer's."""
        proc = subprocess.run(
            [*self.prefix(self.camera), "exec", command],
            cwd=PROJECT_ROOT,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
        expect(
            proc.returncode == 0 and proc.stdout.strip() == answer,
            f"exec {command!r} answered {proc.returncode} "
            f"{(proc.stdout + proc.stderr).strip()!r}, not {answer!r}",
        )

    def start(self, rig: harness.SdBootRig, **plan: object) -> harness.BootResult:
        """One cold start: the hook model must launch, then the installed worker runs on fresh RAM roots."""
        expect(
            hook_would_launch(rig.setting.parent),
            "the hook model does not launch the worker",
        )
        result = rig.boot(env=((harness.HOST_PATH_ENV, SAFE_PATH),), **plan)
        expect(not result.clock_limit_hit, "the worker never ended")
        stray = result.setting_changes - harness.SETTING_WRITES
        expect(not stray, f"the worker changed other /setting paths: {sorted(stray)}")
        expect(
            not result.etc_changes,
            f"the worker changed /etc: {sorted(result.etc_changes)}",
        )
        return result

    def outcomes(self, rig: harness.SdBootRig, boot: harness.BootResult) -> list[str]:
        return [
            line.partition(" ")[2]
            for line in rig.log_lines()
            if line.partition(" ")[0] == boot.boot_id
        ]

    def expect_outcomes(
        self, rig: harness.SdBootRig, boot: harness.BootResult, want: list[str]
    ) -> None:
        got = self.outcomes(rig, boot)
        expect(
            got == want,
            f"start {boot.index} (exit {boot.rc}) logged {got}, not {want}; {boot.stderr.strip()}",
        )

    def expect_strikes(self, rig: harness.SdBootRig, want: bytes) -> None:
        got = rig.strikes()
        expect(got == want, f"the strike file holds {got!r}, not {want!r}")

    def new_rig(self, camera: Path, root: Path) -> harness.SdBootRig:
        # The worker is the installed file, so the starts run what the install left in /setting.
        return harness.SdBootRig(
            root,
            worker=camera / "setting" / installer.SCRIPT_NAME,
            setting=camera / "setting",
            etc=camera / "etc",
            card_tar=(self.build_dir / "card/MLV2.TAR").read_bytes(),
            clear_secs=CLEAR_SECS,
        )

    def main_rig(self) -> harness.SdBootRig:
        if self.rig is None:
            self.rig = self.new_rig(self.camera, self.run_dir / "starts")
        return self.rig

    # Steps.

    def check_source(self) -> list[str]:
        self.source = self.parts.source_state()
        expect(
            not self.source.dirty,
            "uncommitted changes, so no commit names what would run: "
            + ", ".join(line.strip() for line in self.source.dirty[:10]),
        )
        return [f"{self.source.commit} on {self.source.branch}"]

    def artifact_hashes(self) -> dict[str, str]:
        names = [
            "card/MLV2.TAR",
            *(
                f"companion/{name}"
                for name in (
                    installer.HOOK_NAME,
                    installer.SCRIPT_NAME,
                    installer.READER_NAME,
                )
            ),
        ]
        return {name: sha256_file(self.build_dir / name) for name in names}

    def build(self) -> list[str]:
        self.parts.build(self.build_dir)
        info = installer.validate_sd_build(self.build_dir)
        installer.check_joint_form(self.build_dir)
        mod = self.tar_members()["WiFiSync.mod"]
        flags = struct.unpack_from("<I", mod, 8)[0]
        expect(
            flags == WIFISYNC_AUTO_ON_FLAGS,
            f"WiFiSync.mod flags are {flags:#x}, not {WIFISYNC_AUTO_ON_FLAGS:#x} (auto-on)",
        )
        expect(
            b"autostart_no_cfg" in mod, "WiFiSync.mod does not hold autostart_no_cfg"
        )
        self.artifacts = self.artifact_hashes()
        return [
            f"MLV2.TAR {info['tar_bytes']} bytes, members {', '.join(installer.JOINT_MEMBERS)}",
            f"hook starts only inside {DEBUGGER_EXE}; WiFiSync flags {flags:#x}",
        ]

    def tmp_bt_fit(self) -> list[str]:
        archive = (self.build_dir / "card/MLV2.TAR").read_bytes()
        members = self.tar_members()
        peak = installer.check_tmp_bt_fit(self.build_dir)
        unpacked = sum(map(len, members.values()))
        numbers = (
            f"peak {peak} of {packager.TMP_BT_BYTES} bytes: MLV2.TAR {len(archive)}, "
            f"members {unpacked}, the rest page rounding and the worker's own files"
        )
        guard = members["guard"]
        return [
            numbers,
            f"guard {len(guard)} bytes, sha256 {hashlib.sha256(guard).hexdigest()}",
        ]

    def tar_members(self) -> dict[str, bytes]:
        out = {}
        with tarfile.open(self.build_dir / "card/MLV2.TAR") as card:
            for member in card.getmembers():
                handle = card.extractfile(member)
                if handle is not None:
                    out[member.name] = handle.read()
        return out

    def trees(self) -> list[str]:
        for path in (
            self.setting,
            self.etc,
            self.camera / "dev",
            self.camera / "tmp_bt",
        ):
            path.mkdir(parents=True)
        notes = self.parts.extract(self.setting, self.etc)
        for path, why in (
            (self.setting / "Backup.bin", "/setting"),
            (self.etc / "toprc", "/etc"),
        ):
            expect(path.is_file(), f"the extracted {why} has no {path.name}")
        for name in ("a6400_usb_debugd.elf", "usb_debug_launcher.so"):
            path = self.setting / name
            if not path.exists():
                path.write_bytes(
                    b"\x7fELF rehearsal stand-in for " + name.encode("ascii")
                )
                notes.append(f"added a stand-in /setting/{name}: the image has none")
        preload = self.etc / "ld.so.preload"
        data = preload.read_bytes() if preload.exists() else b""
        if DEBUGGER_LINE.strip() not in data.split(b"\n"):
            if data and not data.endswith(b"\n"):
                data += b"\n"
            preload.write_bytes(data + DEBUGGER_LINE)
            notes.append(
                "added the debugger's line to /etc/ld.so.preload: the image has none"
            )
        (self.camera / "version.txt").write_text(
            installer.FW200_SYSTEM_VERSION + "\n", encoding="ascii"
        )
        (self.camera / installer.ETC_PARTITION_DEVICE.lstrip("/")).write_bytes(
            hashlib.shake_256(b"a6400 rehearsal /etc partition").digest(
                installer.ETC_PARTITION_BYTES
            )
        )
        self.before = (tree_hashes(self.setting), tree_hashes(self.etc))
        self.preload["before the install"] = preload.read_bytes()
        return notes

    def backup(self) -> list[str]:
        rc, text = self.installer(
            self.camera,
            "--mode",
            "backup-etc",
            "--output-dir",
            str(self.receipt.parent),
        )
        expect(
            rc == 0 and self.receipt.is_file(), f"backup-etc exited {rc}: {text[-600:]}"
        )
        used = {call[0] for call in self.calls(self.camera)}
        expect(
            used == {"info", "read"},
            f"backup-etc used {sorted(used)}, not only info and read",
        )
        receipt = json.loads(self.receipt.read_text(encoding="utf-8"))
        want = sha256_file(self.camera / installer.ETC_PARTITION_DEVICE.lstrip("/"))
        expect(
            receipt["sha256"] == want,
            f"receipt sha256 {receipt['sha256']} is not {want}",
        )
        return [
            f"two equal reads of {receipt['partition_bytes']} bytes, no push and no exec"
        ]

    def gate(self) -> list[str]:
        calls = len(self.calls(self.camera))
        rc, text = self.installer(
            self.camera,
            "--mode",
            "install",
            "--build",
            str(self.build_dir),
            "--inert",
        )
        expect(
            rc == installer.RC_REFUSED and "--backup-receipt" in text,
            f"install without a receipt exited {rc}: {text[-600:]}",
        )
        expect(
            len(self.calls(self.camera)) == calls,
            "the refused install contacted the camera",
        )
        self.expect_trees(self.camera, self.before, set(), set())
        return ["exit 2, no debugger call, trees unchanged"]

    def expect_trees(
        self, camera: Path, before: Trees, setting: set[str], etc: set[str]
    ) -> None:
        """``camera``'s trees differ from ``before`` in exactly these paths."""
        now = camera_trees(camera)
        for name, old, new, want in (
            ("/setting", before[0], now[0], setting),
            ("/etc", before[1], now[1], etc),
        ):
            got = tree_changes(old, new)
            expect(got == want, f"{name} differs in {sorted(got)}, not {sorted(want)}")

    def install_args(self, out_name: str) -> list[str]:
        return [
            "--mode",
            "install",
            "--build",
            str(self.build_dir),
            "--inert",
            "--backup-receipt",
            str(self.receipt),
            "--output-dir",
            str(self.installer_out / out_name),
        ]

    def install_on(
        self, camera: Path, out_name: str, leftovers: set[str]
    ) -> tuple[tuple[str, str], bytes]:
        """A whole inert install, checked. Returns the saved original's path and SHA-256, and the new preload.

        ``leftovers`` are the files in ``/etc`` that an earlier, broken run may have left there.
        """
        rc, text = self.installer(camera, *self.install_args(out_name))
        expect(
            rc == 0 and '"installed_inert"' in text,
            f"install exited {rc}: {text[-900:]}",
        )
        saved = _SAVED_PRELOAD.findall(text)
        expect(
            len(saved) == 1,
            f"the install printed {len(saved)} saved-original lines, not 1",
        )
        self.expect_trees(
            camera,
            self.before,
            COMPANIONS | {"disable_sd_boot"},
            {"ld.so.preload", "ld.so.preload.stock_bak"} | leftovers,
        )
        for name in COMPANIONS:
            got = sha256_file(camera / "setting" / name)
            expect(
                got == self.artifacts[f"companion/{name}"],
                f"/setting/{name} has sha256 {got}",
            )
        before = self.preload["before the install"]
        after = (camera / "etc/ld.so.preload").read_bytes()
        want = before + (b"" if before.endswith(b"\n") else b"\n")
        want += installer.PRELOAD_ENTRY.encode("ascii") + b"\n"
        expect(after == want, f"ld.so.preload holds {after!r}, not {want!r}")
        expect(
            (camera / "etc/ld.so.preload.stock_bak").read_bytes() == before,
            "ld.so.preload.stock_bak is not the preload from before the install",
        )
        return saved[0], after

    def install(self) -> list[str]:
        self.saved_preload, after = self.install_on(self.camera, "install", set())
        self.preload["after the install"] = after
        return [
            "three companions, the marker and one added preload line; nothing else changed"
        ]

    def dead_run_lock(self) -> list[str]:
        """An install whose worker hangs and dies, on its own copy of the camera that has no install yet."""
        camera = self.run_dir / "camera-dead-run"
        shutil.copytree(self.camera, camera)
        arm_worker_stop(camera, os.getpid())
        install = subprocess.Popen(
            self.installer_argv(camera, *self.install_args("dead-run-install")),
            cwd=PROJECT_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            start_new_session=True,
        )
        try:
            return self.stop_and_clear(camera, install)
        finally:
            # First what could still start a worker, then every worker.
            if install.poll() is None:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(install.pid, signal.SIGKILL)
                install.communicate()
            kill_exec_processes(camera)

    def stop_and_clear(self, camera: Path, install: subprocess.Popen[str]) -> list[str]:
        nonce, pid = self.wait_for_stopped_worker(camera, install)
        shutil.rmtree(camera / STOP_DIR)
        install.terminate()
        text, _ = install.communicate(timeout=120)
        named = set(_CLEAR_LOCK.findall(text))
        expect(
            install.returncode == installer.RC_UNKNOWN and named == {nonce},
            f"the stopped install exited {install.returncode} and named {sorted(named)} for clear-lock, "
            f"not 4 and {nonce}: {text[-900:]}",
        )
        # Everything but the rename: the preload is the old one and its candidate lies beside it.
        candidate = f"ld.so.preload.sdboot_{nonce}.new"
        self.expect_trees(
            camera,
            self.before,
            COMPANIONS | {"disable_sd_boot"},
            {"ld.so.preload.stock_bak", candidate},
        )
        lock = camera / installer.LOCK_PATH.lstrip("/")
        held = tree_hashes(lock)

        clear = ["--mode", "clear-lock", "--lock-nonce", nonce, "--output-dir"]
        calls = len(self.calls(camera))
        rc, text = self.installer(
            camera, *clear, str(self.installer_out / "dead-run-clear-live")
        )
        expect(
            rc == installer.RC_REFUSED and f"still runs as PID {pid} " in text,
            f"clear-lock exited {rc} while worker {pid} lived, not 2 with its PID: {text[-900:]}",
        )
        self.expect_held(lock, held, "the refused clear-lock")
        self.expect_calls(camera, calls, [], "the refused clear-lock")

        kill_exec_processes(camera)
        calls = len(self.calls(camera))
        rc, text = self.installer(camera, *self.install_args("dead-run-refused"))
        expect(
            rc == installer.RC_REFUSED
            and f"run {nonce} holds the installer lock" in text
            and set(_CLEAR_LOCK.findall(text)) == {nonce},
            f"an install against the dead run's lock exited {rc}, not 2 with nonce {nonce}: {text[-900:]}",
        )
        self.expect_held(lock, held, "the refused install")
        # Its one exec is the try for the lock.
        self.expect_calls(camera, calls, ["exec"], "the refused install")

        rc, text = self.installer(
            camera, *clear, str(self.installer_out / "dead-run-clear")
        )
        expect(
            rc == 0
            and '"status": "lock_cleared"' in text
            and '"evidence": "worker_ended (' in text
            and '"receipt_of_that_run": null' in text,
            f"clear-lock after the worker died exited {rc}, or did not report an ended worker without a "
            f"receipt: {text[-900:]}",
        )
        self.install_on(camera, "dead-run-install-again", {candidate})
        return [
            (
                "an install stopped before its preload rename exited 4 and named its nonce; clear-lock refused "
                "with exit 2 while that worker was alive; with the worker dead a new install was refused with "
                "exit 2 and named the same nonce"
            ),
            (
                "clear-lock with that nonce then exited 0 and the next install succeeded; the dead run's unused "
                "preload candidate stayed in /etc"
            ),
        ]

    def wait_for_stopped_worker(
        self, camera: Path, install: subprocess.Popen[str]
    ) -> tuple[str, int]:
        """The nonce in the lock and the PID its worker claimed there, once that process is stopped."""
        lock = camera / installer.LOCK_PATH.lstrip("/")
        deadline = time.monotonic() + STOP_SECS
        while True:
            # Any of these can be missing until the worker has come that far.
            with contextlib.suppress(OSError, ValueError):
                nonce = (lock / "nonce").read_text(encoding="ascii").strip()
                claim = (lock / f"worker.{nonce}").read_text(encoding="ascii")
                pid, start_time = (int(part) for part in claim.split())
                stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
                fields = stat.rpartition(")")[2].split()
                if fields[0] == "T" and int(fields[19]) == start_time:
                    return nonce, pid
            if install.poll() is not None:
                text, _ = install.communicate()
                raise StepFailed(
                    f"the install exited {install.returncode} before its worker came to the preload "
                    f"rename: {text[-900:]}"
                )
            expect(time.monotonic() < deadline, "no worker came to the preload rename")
            time.sleep(0.05)

    def expect_held(self, lock: Path, held: dict[str, str], who: str) -> None:
        now = tree_hashes(lock) if lock.is_dir() else {}
        expect(
            now == held,
            f"{who} changed the dead run's lock: {sorted(held)}, {sorted(now)}",
        )

    def expect_calls(self, camera: Path, since: int, want: list[str], who: str) -> None:
        """Apart from ``info`` and ``read``, the debugger was asked for exactly ``want``."""
        used = [call[0] for call in self.calls(camera)[since:]]
        got = [name for name in used if name not in ("info", "read")]
        expect(got == want, f"{who} used {got} besides info and read, not {want}")

    def inert(self) -> list[str]:
        expect(
            (self.setting / "disable_sd_boot").is_file(),
            "the disable marker is missing",
        )
        expect(
            not hook_would_launch(self.camera),
            "the hook model launches despite the marker",
        )
        return ["hook model: no launch while /setting/disable_sd_boot exists"]

    def arm(self) -> list[str]:
        self.exec(MARKER_REMOVE_COMMAND, "MARKER_REMOVED")
        expect(
            hook_would_launch(self.camera),
            "the hook model does not launch without the marker",
        )
        expect(
            not hook_would_launch(self.camera, "/usr/bin/im.elf"),
            "the hook model launches inside im.elf",
        )
        self.exec(MARKER_CREATE_COMMAND, "MARKER_PRESENT")
        expect(
            not hook_would_launch(self.camera),
            "a re-created marker does not stop the hook",
        )
        self.exec(MARKER_REMOVE_COMMAND, "MARKER_REMOVED")
        # The strike-clear fixture: the camera as it stands now, armed and never started.
        shutil.copytree(self.camera, self.run_dir / "camera-one-strike")
        return [
            "removed, re-created and removed again with the runbook's exec commands"
        ]

    def no_card(self) -> list[str]:
        rig = self.main_rig()
        boot = self.start(rig, card=False)
        self.expect_outcomes(rig, boot, ["MLV2_SD_PACKAGE_UNAVAILABLE"])
        expect(not boot.installed, "guard install ran without a card")
        expect(rig.strikes() is None, "a start without the card counted a strike")
        return ["logged MLV2_SD_PACKAGE_UNAVAILABLE, no guard install, no strike"]

    def strikes(self) -> list[str]:
        rig = self.main_rig()
        first = self.start(rig, im_exit_at=30)
        self.expect_outcomes(rig, first, ["MLV2_SD_INSTALLED"])
        expect(first.installed, "start 1 did not reach guard install")
        self.expect_strikes(rig, b"1\n")
        mods = {p.name: p.read_bytes() for p in first.dirs.mods.iterdir()}
        want = {
            k: v for k, v in self.tar_members().items() if k.endswith((".mod", ".rle"))
        }
        expect(
            mods == want, f"the mods folder holds {sorted(mods)}, not {sorted(want)}"
        )
        second = self.start(rig, guard_installs=(harness.GUARD_FREEZE_95,))
        self.expect_outcomes(rig, second, ["MLV2_SD_GUARD_FAILED"])
        self.expect_strikes(rig, b"2\n")
        for _ in range(2):
            stopped = self.start(rig)
            self.expect_outcomes(rig, stopped, ["MLV2_SD_STRIKE_STOP"])
            expect(not stopped.installed, f"start {stopped.index} ran guard install")
            self.expect_strikes(rig, b"2\n")
        return [
            "failed start 1: im.elf ended 30 s in; failed start 2: guard install exited 1",
            "starts 3 and 4 logged MLV2_SD_STRIKE_STOP and did not install",
        ]

    def reset(self) -> list[str]:
        rig = self.main_rig()
        self.exec(STRIKE_RESET_COMMAND, "0")
        boot = self.start(rig, im_exit_at=30)
        self.expect_outcomes(rig, boot, ["MLV2_SD_INSTALLED"])
        self.expect_strikes(rig, b"1\n")
        return ["the runbook's reset command let the next start install"]

    def clear(self) -> list[str]:
        camera = self.run_dir / "camera-one-strike"
        (camera / "setting" / harness.STRIKES).write_bytes(b"1\n")
        rig = self.new_rig(camera, self.run_dir / "starts-one-strike")
        boot = self.start(rig, im_exit_at=CLEAR_SECS * 3)
        self.expect_strikes(rig, b"0\n")
        self.expect_outcomes(
            rig, boot, ["MLV2_SD_INSTALLED", "MLV2_SD_STRIKES_CLEARED"]
        )
        writes = [
            call
            for call in boot.busybox_calls
            if call[0] == "mv" and call[-1].endswith("/" + harness.STRIKES)
        ]
        expect(
            len(writes) == 2, f"the strike file was replaced {len(writes)} times, not 2"
        )
        return [
            f"1, then 2 at the start, then 0 once after {CLEAR_SECS} s; im.elf lived 180 s"
        ]

    def rotation(self) -> list[str]:
        rig = self.main_rig()
        tail = rig.log_path.read_bytes()
        line = b"0ldb007f MLV2_SD_INSTALLED\n"
        filler = line * ((LOG_LIMIT - len(tail)) // len(line))
        full = filler + tail
        rig.log_path.write_bytes(full)
        boot = self.start(rig, card=False)
        data = rig.log_path.read_bytes()
        expect(
            len(data) <= LOG_LIMIT, f"the log is {len(data)} bytes, over {LOG_LIMIT}"
        )
        added = f"{boot.boot_id} MLV2_SD_PACKAGE_UNAVAILABLE\n".encode("ascii")
        expect(data.endswith(added), "the newest line is not this start's")
        kept = data[: -len(added)]
        expect(
            0 < len(kept) <= LOG_LIMIT // 2 and full.endswith(b"\n" + kept),
            f"rotation kept {len(kept)} bytes that are not the newest complete lines",
        )
        return [f"{len(full)} bytes rotated to {len(data)}, newest complete lines kept"]

    def damaged_preload(self) -> list[str]:
        """Each damage on its own copy of the armed, used camera; the main run's trees stay as they are."""
        notes = []
        for kind, why in (
            ("empty", f"{installer.PRELOAD_PATH} does not hold "),
            ("missing", f"{installer.PRELOAD_PATH} is missing"),
        ):
            camera = self.run_dir / f"camera-preload-{kind}"
            shutil.copytree(self.camera, camera)
            preload = camera / "etc/ld.so.preload"
            if kind == "empty":
                preload.write_bytes(b"")
            else:
                preload.unlink()
            try:
                self.repair_and_uninstall(camera, kind, why)
            except StepFailed as exc:
                raise StepFailed(f"{kind} preload: {exc}") from exc
            notes.append(
                f"{kind} preload: uninstall refused with exit 2 and changed nothing; repair-preload put "
                "back the exact original bytes and changed nothing else; uninstall then succeeded"
            )
        return notes

    def repair_and_uninstall(self, camera: Path, kind: str, why: str) -> None:
        damaged = camera_trees(camera)
        calls = len(self.calls(camera))
        rc, text = self.installer(
            camera,
            "--mode",
            "uninstall",
            "--output-dir",
            str(self.installer_out / f"{kind}-refused"),
        )
        expect(
            rc == installer.RC_REFUSED and why in text and "repair-preload" in text,
            f"uninstall exited {rc}, not 2 with {why!r} and repair-preload: {text[-900:]}",
        )
        used = {call[0] for call in self.calls(camera)[calls:]}
        expect(
            used == {"info", "read"},
            f"the refused uninstall used {sorted(used)}, not only info and read",
        )
        self.expect_unlocked(camera)
        self.expect_trees(camera, damaged, set(), set())

        copy, digest = self.saved_preload
        rc, text = self.installer(
            camera,
            "--mode",
            "repair-preload",
            "--preload-copy",
            copy,
            "--preload-sha256",
            digest,
            "--output-dir",
            str(self.installer_out / f"{kind}-repair"),
        )
        expect(
            rc == 0 and '"preload_repaired"' in text,
            f"repair-preload exited {rc}: {text[-900:]}",
        )
        preload = camera / "etc/ld.so.preload"
        after = preload.read_bytes() if preload.is_file() else None
        before = self.preload["before the install"]
        expect(
            after == before,
            f"repair-preload left {after!r} in ld.so.preload, not {before!r}",
        )
        self.preload[f"after the repair of the {kind} preload"] = before
        self.expect_trees(camera, damaged, set(), {"ld.so.preload"})
        expect(
            not hook_would_launch(camera), "the hook model launches after the repair"
        )
        self.uninstall_from(camera, f"{kind}-uninstall")

    def uninstall_from(self, camera: Path, out_name: str) -> bytes:
        """Uninstall, and check that only its own pieces went; returns the preload it left."""
        rc, text = self.installer(
            camera,
            "--mode",
            "uninstall",
            "--output-dir",
            str(self.installer_out / out_name),
        )
        expect(
            rc == 0 and '"uninstalled"' in text, f"uninstall exited {rc}: {text[-900:]}"
        )
        after = (camera / "etc/ld.so.preload").read_bytes()
        before = self.preload["before the install"]
        expect(after == before, f"ld.so.preload holds {after!r}, not {before!r}")
        # Every other file, the debugger's two included, must hash as before the install.
        self.expect_trees(
            camera,
            self.before,
            {harness.STRIKES, harness.BOOT_LOG},
            {"ld.so.preload.stock_bak"},
        )
        expect(not hook_would_launch(camera), "the hook model still launches")
        return after

    def uninstall(self) -> list[str]:
        self.preload["after the uninstall"] = self.uninstall_from(
            self.camera, "uninstall"
        )
        return [
            "preload and debugger files byte-identical to before the install",
            "left in place: mlv2_sd_strikes, mlv2_sd_boot.log, ld.so.preload.stock_bak",
        ]

    def shim(self) -> list[str]:
        work = self.run_dir / "shim"
        work.mkdir()
        rc, lines = self.parts.shim(work)
        failed = [line for line in lines if line.startswith("FAIL")]
        expect(rc == 0 and not failed, f"the shim exited {rc}: {failed}")
        missing = [
            name for name in AUTOSTART_SHIM_CHECKS if f"PASS {name}" not in lines
        ]
        expect(not missing, f"shim checks did not run: {missing}")
        passed = sum(line.startswith("PASS ") for line in lines)
        expect(
            bool(lines) and lines[-1].startswith(f"checks={passed} failures=0"),
            f"the shim ended without its full summary: {lines[-1:]}",
        )
        return [lines[-1], "passed: " + ", ".join(AUTOSTART_SHIM_CHECKS)]

    def unicorn(self) -> list[str]:
        work = self.run_dir / "unicorn"
        work.mkdir()
        rc, lines = self.parts.unicorn(self.build_dir, work)
        tail = " / ".join(lines[-3:])
        expect(
            rc == 0 and "ALL SCENARIOS PASSED" in lines, f"Unicorn exited {rc}: {tail}"
        )
        at = [
            i
            for i, line in enumerate(lines)
            if line.startswith("Scenario 26: WiFiSync")
        ]
        expect(len(at) == 1, "Scenario 26 (WiFiSync auto-on) did not run")
        checks = []
        for line in lines[at[0] + 1 :]:
            if not line.startswith("  ok:"):
                break
            checks.append(line.strip())
        expect(len(checks) == 3, f"Scenario 26 passed {len(checks)} checks, not 3")
        return ["ALL SCENARIOS PASSED on this build", lines[at[0]], *checks]

    def unchanged(self) -> list[str]:
        expect(
            self.parts.source_state() == self.source,
            "the checkout changed during the run",
        )
        expect(
            self.artifact_hashes() == self.artifacts,
            "a build artifact changed during the run",
        )
        return ["same commit, no uncommitted changes, same artifact hashes"]


def cell(text: str) -> str:
    return " ".join(text.split()).replace("|", "\\|")


def render(run: Rehearsal, verdict: str, started: dt.datetime, note: str) -> str:
    source = run.source
    lines = [
        f"# ILCE-6400 SD boot rehearsal, {started:%Y-%m-%d %H:%M %Z}",
        "",
        f"Verdict: {verdict}",
        "",
        note,
        "",
        f"- Commit: {f'`{source.commit}` on `{source.branch}`' if source else 'not read'}",
    ]
    if source:
        dirty = f"{len(source.dirty)} path(s)" if source.dirty else "none"
        lines.append(f"- Uncommitted changes in the checkout: {dirty}")
    lines += [f"- Run folder: `{run.run_dir}`", "", "## Steps", ""]
    lines += ["| Step | Result | What was seen |", "| --- | --- | --- |"]
    for step in run.steps:
        seen = "<br>".join(cell(f"{step.title}. {note}") for note in step.notes[:1])
        seen += "".join("<br>" + cell(note) for note in step.notes[1:])
        lines.append(f"| {step.name} | {step.status} | {seen or cell(step.title)} |")
    lines += ["", "## Artifacts", ""]
    if verdict == "PASS":
        lines.append(
            "Eligible for T8, and only these bytes from this commit (a rebuild counts only if its "
            "hashes match):"
        )
    else:
        lines.append("No artifact from this run is eligible for T8.")
    if run.artifacts:
        lines += [
            "",
            f"Build folder: `{run.build_dir}`",
            "",
            "| File | SHA-256 |",
            "| --- | --- |",
        ]
        lines += [f"| {name} | `{digest}` |" for name, digest in run.artifacts.items()]
    if run.preload:
        lines += ["", "## /etc/ld.so.preload bytes", ""]
        lines += [f"- {when}: `{data!r}`" for when, data in run.preload.items()]
    lines += ["", "## Stand-ins", "", "These were not the real thing in this run:", ""]
    lines += [f"- {item}" for item in STAND_INS]
    return "\n".join(lines) + "\n"


def write_result(path: Path, text: str) -> None:
    tmp = path.with_suffix(".md.tmp")
    tmp.write_text(text, encoding="utf-8")
    os.replace(tmp, path)


def retire_results(out: Path, run_name: str) -> None:
    """Move every earlier result out of the gate's place; its text is kept under a SUPERSEDED line."""
    for old in sorted(out.glob("result-*.md")):
        kept = out / "superseded" / f"{old.stem}-before-{run_name}.md"
        kept.parent.mkdir(exist_ok=True)
        text = old.read_text(encoding="utf-8")
        kept.write_text(f"SUPERSEDED by run {run_name}.\n\n{text}", encoding="utf-8")
        old.unlink()


def out_problem(out: Path) -> str | None:
    if re.search(r"\s", str(out)):
        return "must not contain whitespace (the worker harness refuses it)"
    if out.is_relative_to("/tmp"):
        return "must not be under /tmp"
    if out.is_relative_to(PROJECT_ROOT) and not out.is_relative_to(
        PROJECT_ROOT / "artifacts"
    ):
        return "must not be in the checkout, outside the git-ignored artifacts/"
    return None


def main(
    argv: list[str] | None = None,
    *,
    parts: Parts | None = None,
    now: Callable[[], dt.datetime] = lambda: dt.datetime.now().astimezone(),
) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["fake-debugger"]:
        return fake_debugger(argv[1:])
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--images", type=Path, default=DEFAULT_IMAGES, help="flash image folder"
    )
    parser.add_argument(
        "--out", type=Path, default=DEFAULT_OUT, help="results and run folders"
    )
    args = parser.parse_args(argv)
    out = args.out.resolve()
    problem = out_problem(out)
    if problem:
        print(f"rehearsal: --out {out} {problem}", file=sys.stderr)
        return 2
    started = now()
    out.mkdir(parents=True, exist_ok=True)
    run = Rehearsal(
        out / f"{started:%Y%m%d-%H%M%S}",
        parts if parts is not None else RealParts(args.images),
    )
    result = out / f"result-{started:%Y-%m-%d}.md"
    retire_results(out, run.run_dir.name)
    write_result(
        result,
        render(
            run,
            "FAIL",
            started,
            "This run started and has not finished. If it is no longer "
            "running, it was interrupted.",
        ),
    )
    passed = run.run()
    failed = next((step.name for step in run.steps if step.status == "FAIL"), "")
    note = "Every step passed." if passed else f"The run stopped at step `{failed}`."
    write_result(result, render(run, "PASS" if passed else "FAIL", started, note))
    print(f"{'PASS' if passed else 'FAIL'}: {result}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
