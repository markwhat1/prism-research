"""Rehearse the ILCE-6400 FW 2.00 joint SD boot on copies of one camera's /setting and /etc.

The gate before the supervised camera test (spec #65 in markwhat1/a6400-wifi, decision 8). From the
repository root, on a clean commit:

    python -m tools.research.a6400_sd_boot_rehearsal [--images DIR] [--debugger-root DIR] [--out DIR]

One run builds the joint package, checks that it unpacks within the camera's 1 MiB ``/tmp_bt``, extracts
``nflasha2.img`` (vfat ``/setting``) and ``nflasha10.img``
(vfat ``/etc``) with ``7z``, and takes the trees through the camera test: ``backup-etc``, the backup
receipt gate, three installs whose worker is killed or comes late (each on its own copy of the trees), an
inert install, a worker-only install and back (on a copy), marker removal, starts without and with the card, the two-strike stop
and its supervised reset, the strike clear, log rotation, the repair of an empty, a missing and a nearly
right ``/etc/ld.so.preload`` (each on its own copy of the trees), an install and an uninstall while the USB
debugger could not start again (also on a copy) and uninstall. It then runs the WiFiSync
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
fails), the two flash images, and the USB debugger's two pinned files under ``--debugger-root``
(``tools/setup_usb_debugger.py`` downloads them into a checkout).

Python because it is orchestration around the Python installer and the Python worker harness
(``tools/AGENTS.md``).
"""

from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import errno
import hashlib
import itertools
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
from collections.abc import Callable, Generator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Protocol

from project_paths import PROJECT_ROOT
from tests import mlv2_sd_boot_harness as harness
from tools.research import a6400_sd_boot_install as installer
from tools.research import package_mlv2_sd as packager

MODULE = "tools.research.a6400_sd_boot_rehearsal"
DEFAULT_IMAGES = Path("/mnt/c/a6400/flash-image/in")
# The checkout whose devcrashday_a6400/ holds the debugger files that are on the camera.
DEFAULT_DEBUGGER_ROOT = Path("/mnt/c/a6400/prism-research")
DEFAULT_OUT = Path.home() / "Claude-Code/_scratch/a6400-office/spec31/rehearsal"
SETTING_IMAGE = "nflasha2.img"
ETC_IMAGE = "nflasha10.img"
# SMOD v2 header flags RELOC | AUTO_ON | SUBMENU (mlv2.h).
WIFISYNC_AUTO_ON_FLAGS = 0x2C
# Run from the repository root; a test replaces it with a deliberately broken installer.
INSTALLER_COMMAND = (sys.executable, "-m", "tools.research.a6400_sd_boot_install")
# A camera folder that holds this subfolder gets the stand-in tool in it ahead of the host's. Only the
# steps that hold a worker make one, each on its own copy, and they remove it when they end.
HOLD_DIR = "hold-worker"
HOLD_SECS = 60.0
KILL_SECS = 10.0
# Stands for /proc/mounts in the execs. The worker's own mount check is skipped.
MOUNTS = "mounts"
MOUNT_TABLE = (
    "tmpfs /tmp_bt tmpfs rw,relatime 0 0\n"
    "/dev/nflasha2 /setting vfat rw,relatime 0 0\n"
    "/dev/nflasha10 /etc vfat rw,relatime 0 0\n"
)
CLOSE_WORDS = ("INSTALLED", "INSTALLED_INERT", "UNINSTALLED", "PRELOAD_REPAIRED")
# What the installer says when the lock is held, and after a worker whose end it did not see.
LOCK_REFUSAL = "nothing can force the lock"
RECOVERY = "run --mode uninstall until it exits 0"
COMPANIONS = {installer.HOOK_NAME, installer.SCRIPT_NAME, installer.READER_NAME}
DEBUGGER_EXE = installer.DEBUGGER_EXE
DEBUGGER_LINE = installer.DEBUGGER_PRELOAD_ENTRY.encode("ascii") + b"\n"
HOOK_LINE = installer.PRELOAD_ENTRY.encode("ascii") + b"\n"
STOCK_BAK = "ld.so.preload.stock_bak"
# Two broken names: a quote, control characters, a carriage return and bytes that are not UTF-8.
RANDOM_PRELOAD = (
    b"7c\xc4\xe2_\x96%^\xaa'!\x1e\x1eK\x87r\n\xf3\r\x0b\xff\xe2\x82\xac$(x)\x17"
)
# What the installed boot worker writes to /setting, and an uninstall leaves there.
BOOT_FILES = {harness.STRIKES, harness.BOOT_LOG}
CLEAR_SECS = 60
LOG_LIMIT = 8192
SAFE_PATH = "/usr/bin:/bin"
# While the preload names a missing library, the tools in this subfolder stand ahead of the host's: each prints
# the loader's warnings and then runs the host's tool. They are the programs the installer's commands start.
LOADER_DIR = "loader"
LOADER_TOOLS = (
    *("cat", "chmod", "cmp", "cp", "cut", "dd", "flock", "grep", "mkdir", "mv", "rm"),
    *("sha1sum", "sha256sum", "sh", "sync"),
)
LOADER_TOOL = """#!/bin/sh
printf '%s' "$LOADER_SAYS" >&2
exec "/usr/bin/${0##*/}" "$@"
"""
OWNER_FLAGS = [
    "--owner-authorized-sd-boot",
    "--confirm-firmware-200",
    "--permit-control-pipe",
]
# The camera test runbook's own exec commands, rehearsed here as written there.
MARKER_REMOVE_COMMAND = (
    "( X() { echo $1; exit 1; }; B=/bin/busybox; M=/setting/disable_sd_boot; R=/tmp_bt/a6400_sdboot; "
    "$B grep -q ./tmp_bt.tmpfs.rw. /proc/mounts || X NO_TMP_BT; "
    "$B grep -q ./setting.vfat.rw. /proc/mounts || X NO_SETTING; "
    "exec 9>>$R.flock; $B flock -n 9 || X LOCK_HELD; "
    "echo manual marker >$R.run; $B grep -q ^manual.marker$ $R.run || X NO_RUN_FILE; "
    "$B rm -f $M && $B sync && [ ! -e $M ] || X FAILED; echo MARKER_REMOVED )"
)
MARKER_CREATE_COMMAND = (
    "( X() { echo $1; exit 1; }; B=/bin/busybox; M=/setting/disable_sd_boot; R=/tmp_bt/a6400_sdboot; "
    "$B grep -q ./tmp_bt.tmpfs.rw. /proc/mounts || X NO_TMP_BT; "
    "$B grep -q ./setting.vfat.rw. /proc/mounts || X NO_SETTING; "
    "exec 9>>$R.flock; $B flock -n 9 || X LOCK_HELD; "
    "echo manual marker >$R.run; $B grep -q ^manual.marker$ $R.run || X NO_RUN_FILE; "
    "echo 1 >$M && $B sync && $B grep -q ^1$ $M || X FAILED; echo MARKER_PRESENT )"
)
STRIKE_RESET_COMMAND = (
    "( X() { echo $1; exit 1; }; B=/bin/busybox; S=/setting/mlv2_sd_strikes; R=/tmp_bt/a6400_sdboot; "
    "$B grep -q ./tmp_bt.tmpfs.rw. /proc/mounts || X NO_TMP_BT; "
    "$B grep -q ./setting.vfat.rw. /proc/mounts || X NO_SETTING; "
    "exec 9>>$R.flock; $B flock -n 9 || X LOCK_HELD; "
    "echo manual strikes >$R.run; $B grep -q ^manual.strikes$ $R.run || X NO_RUN_FILE; "
    "echo 0 >$S.tmp && $B grep -q ^0$ $S.tmp && $B sync && $B mv -f $S.tmp $S && $B sync && "
    "$B grep -q ^0$ $S || X FAILED; echo STRIKES_RESET )"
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
# What the result may claim: these ran, on this PC; everything in STAND_INS did not.
RAN = (
    (
        "the installer's own command line for every install, uninstall and repair, with the worker scripts and "
        "the stage, launch and closing commands it generates"
    ),
    "the kernel lock: real flock calls on one file per camera folder, held across real processes",
    "the runbook's marker and strike-reset commands, as this module holds them",
    (
        "in all of those commands, the camera's folders, its mount table and /bin/busybox are replaced by this "
        "PC's before they run"
    ),
    "the installed boot worker, mlv2_sd_boot.sh, in the test harness; each start in the table is one run of it",
    "the WiFiSync adapter source, compiled for this PC, and the built core in the Unicorn CPU emulator",
)
STAND_INS = (
    (
        "the camera: directories on this PC's file system, not mounted vfat, so file modes, name "
        "case, free space and power loss are not tested; a sync here says nothing about the camera's flash"
    ),
    (
        "the preload hook: the built ARM library never ran. That it starts only inside the USB debugger, and "
        "not while the marker exists, rests on the path strings in that library and on a Python model of "
        "sd_boot_hook.c"
    ),
    (
        "the USB debugger: this module's fake-debugger command, with the daemon's five-second limit. Its two real "
        "files lie in /setting and the installer checks their SHA-256, but neither ran here. That check, the "
        "daemon's mode bit (set on this PC) and two absent files are all that the readiness check shows: no "
        "start of the debugger after a restart was seen"
    ),
    "/version.txt and the debugger's info text: the values the installer expects",
    "the /etc partition that backup-etc reads: 12,582,912 synthetic bytes",
    (
        "/tmp_bt: a directory with no size limit; the tmp-bt-fit step computes the peak, and counts only "
        "the worker's files, not the firmware's. The installer's commands check a made-up mount table, and "
        "its worker's mount checks are skipped"
    ),
    "BusyBox: this PC's dash and coreutils; the camera's BusyBox and its flock did not run",
    (
        "the killed workers: a stand-in mv waited just before (killed-shell) or just after "
        "(killed-before-sync) its rename onto /etc/ld.so.preload, and SIGKILL came from this PC. A worker that "
        "dies at any other point, or is stuck in a flash write, was not tried"
    ),
    "the late worker: a stand-in sh opened the worker script and waited before running it",
    (
        "the damaged preload: a file changed on this PC while the fake debugger still answers. A camera "
        "restarted with an empty or missing one does not start the debugger, and this repair cannot reach it"
    ),
    (
        "the loader's warnings about a missing library: printed by the fake debugger and by stand-ins ahead of "
        "this PC's tools, by rules read from the camera's own loader; that loader did not run, and neither did "
        "the Windows side of the debugger"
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

# Paths only: the mount checks also name /tmp_bt and /setting, without a slash after them.
_CAMERA_PATH = re.compile(r"(?<![\w./-])/(tmp_bt|setting|etc)/")
_BUSYBOX = re.compile(r"\b([bB])=/bin/busybox( ?);")
_NONCE = re.compile(r"(?<![0-9a-f])[0-9a-f]{32}(?![0-9a-f])")
# The line an install prints, from which a person copies repair-preload's two values.
_SAVED_PRELOAD = re.compile(
    r"^original /etc/ld\.so\.preload saved as (.+) \(\d+ bytes, sha256 ([0-9a-f]{64})\)$",
    re.MULTILINE,
)
_RESULT_NONCE = re.compile(r'^  "nonce": "([0-9a-f]{32})"', re.MULTILINE)
_INFO = (
    "A6400_USB_DEBUG_V1\nprotocol=2\npid={pid}\nuid=0\neuid=0\ngid=0\n"
    "transport=usb_extcmd\ntransports=usb_extcmd,a6400_dbg\nfeature=0x23\n"
)


# A stand-in tool writes the worker's PID to ``held`` and waits for ``go``. When the rehearsal is gone it
# gives up, so that not even a killed rehearsal leaves a waiting process behind.
_HOLD = """#!/bin/sh
hold() {{
    echo "$1" >{folder}/held.tmp && /usr/bin/mv {folder}/held.tmp {folder}/held
    while [ ! -e {folder}/go ]; do
        [ -d /proc/{owner} ] || exit 1
        sleep 0.05
    done
}}
"""
# Each is (tool name, script). The worker's rename onto ld.so.preload waits before it happens ...
MV_WAITS_BEFORE = (
    "mv",
    """for target; do :; done
case "$target" in */etc/ld.so.preload) hold "$PPID" ;; esac
exec /usr/bin/mv "$@"
""",
)
# ... or after it, so that the worker has not come to its sync.
MV_WAITS_AFTER = (
    "mv",
    """for target; do :; done
case "$target" in
*/etc/ld.so.preload) /usr/bin/mv "$@" || exit 1; hold "$PPID"; exit 0 ;;
esac
exec /usr/bin/mv "$@"
""",
)
# A worker that was launched, has its script open and has not run its first line. What it says goes to ``out``.
SH_STARTS_LATE = (
    "sh",
    """exec 3<"$1"
hold "$$"
exec /bin/sh /proc/self/fd/3 >{folder}/out 2>&1
""",
)


def hold_worker(camera: Path, stand_in: tuple[str, str], owner: int) -> None:
    """The next worker on ``camera`` waits at ``stand_in`` for ``release_worker``, or until ``owner`` is gone."""
    name, script = stand_in
    folder = camera / HOLD_DIR
    folder.mkdir()
    tool = folder / name
    text = _HOLD.format(folder=folder, owner=owner) + script.replace(
        "{folder}", str(folder)
    )
    tool.write_text(text, encoding="ascii")
    tool.chmod(0o755)


def spare_later_workers(camera: Path) -> None:
    """Take the stand-in away from every later exec; the process that waits in it goes on waiting."""
    for name in ("mv", "sh"):
        (camera / HOLD_DIR / name).unlink(missing_ok=True)


def release_worker(camera: Path) -> None:
    (camera / HOLD_DIR / "go").touch()


def worker_mark(camera: Path) -> tuple[str, str]:
    """The variable that only ``_fake_exec`` sets, and to a path inside this one camera folder."""
    return "MLV2_TEST_TMP_BT", str(camera / installer.TMP_BT.lstrip("/"))


def exec_processes(camera: Path) -> list[int]:
    """The live processes that a fake exec on ``camera`` started."""
    mark = "=".join(worker_mark(camera)).encode()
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


def stage_pattern(nonce: str) -> str:
    """The stage execs that run ``nonce`` can send: any file size, no run file yet or any SHA-1 of one, and with
    the debugger check or, for an uninstall, without it."""
    forms = []
    for run_before, check in itertools.product((None, b""), (True, False)):
        form = re.escape(
            installer.stage_command(nonce, run_before, 1, check_debugger=check)
        )
        form = form.replace(re.escape("count=1 "), re.escape("count=") + "[0-9]+\\ ")
        forms.append(form.replace(installer.sha1_bytes(b""), "[0-9a-f]{40}"))
    return "|".join(forms)


def known_exec(command: str) -> bool:
    """Whether this is, whole and unchanged, one of the installer's own commands or the runbook's."""
    if command in RUNBOOK_COMMANDS:
        return True
    found = _NONCE.search(command)
    if found is None:
        return False
    nonce = found.group()
    return (
        command
        == installer.launch_command(installer.stage_paths(nonce)["worker"], nonce)
        or command in [installer.close_command(nonce, word) for word in CLOSE_WORDS]
        or re.fullmatch(stage_pattern(nonce), command) is not None
    )


def loader_warnings(camera: Path) -> bytes:
    """What the camera's loader writes to stderr when any program starts.

    The rules are those of the dump's ld-linux.so.3 (glibc 2.11.2), read in its disassembly: ``#`` starts a
    comment; names end at a space, tab, newline or colon; a NUL hides the rest, except a last name without an end.
    """
    preload = camera / installer.PRELOAD_PATH.lstrip("/")
    data = preload.read_bytes() if preload.is_file() else b""
    data = re.sub(rb"#[^\n]*", lambda found: b" " * len(found[0]), data)
    last = re.search(rb"[^ \t\n:]*\Z", data)
    assert last is not None
    names = re.split(rb"[ \t\n:]", data[: last.start()].partition(b"\0")[0])
    names.append(last[0].partition(b"\0")[0])
    return b"".join(
        b"ERROR: ld.so: object '%s' from /etc/ld.so.preload cannot be preloaded: ignored.\n"
        % name
        for name in names
        if name
        and not os.path.isfile(os.path.join(os.fsencode(camera), name.lstrip(b"/")))
    )


def loader_env(camera: Path, warnings: bytes) -> dict[str, str]:
    """The variables that make every tool a fake exec starts, the worker's too, print ``warnings`` first."""
    folder = camera / LOADER_DIR
    folder.mkdir(exist_ok=True)
    for name in LOADER_TOOLS:
        (folder / name).write_text(LOADER_TOOL, encoding="ascii")
        (folder / name).chmod(0o755)
    return {"PATH": f"{folder}:{SAFE_PATH}", "LOADER_SAYS": os.fsdecode(warnings)}


def _fake_exec(camera: Path, command: str) -> int:
    """Run one exec on the trees. Only the installer's own commands and the runbook's are known."""
    if not known_exec(command):
        print(f"Debugger: fake debugger refuses exec {command!r}", file=sys.stderr)
        return 1
    env = {
        # The host's own tools by their system path, only ever on this run's trees.
        "PATH": SAFE_PATH,
        "LC_ALL": "C",
        "MLV2_TEST_NO_BUSYBOX": "1",
        "MLV2_TEST_SKIP_MOUNT_CHECK": "1",
        "MLV2_TEST_SETTING_ROOT": str(camera / "setting"),
        "MLV2_TEST_ETC_ROOT": str(camera / "etc"),
        **dict([worker_mark(camera)]),
    }
    warnings = loader_warnings(camera)
    if warnings:
        env |= loader_env(camera, warnings)
    if (camera / HOLD_DIR).is_dir():
        env["PATH"] = f"{camera / HOLD_DIR}:{env['PATH']}"
    # This PC has no /bin/busybox: its own tools stand in, as MLV2_TEST_NO_BUSYBOX does in the worker.
    local = _BUSYBOX.sub(r"\1=\2;", command).replace(
        "/proc/mounts", str(camera / MOUNTS)
    )
    local = _CAMERA_PATH.sub(lambda m: f"{camera}/{m.group(1)}/", local)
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
    # The shell is a program too. The daemon keeps one frame of the reply and flags the rest as cut.
    output = warnings + output
    print(output[: installer.EXEC_PAYLOAD_LIMIT].decode("utf-8", "replace"), end="")
    if len(output) > installer.EXEC_PAYLOAD_LIMIT:
        print("\n[Output truncated]")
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
    source = camera / args.path.lstrip("/")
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

    def debugger(self) -> dict[str, bytes]: ...

    def shim(self, work: Path) -> tuple[int, list[str]]: ...

    def unicorn(self, build: Path, work: Path) -> tuple[int, list[str]]: ...


class RealParts:
    def __init__(self, images: Path, debugger_root: Path) -> None:
        self.images = images
        self.debugger_root = debugger_root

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

    def debugger(self) -> dict[str, bytes]:
        """The debugger's two files as the camera has them, by camera path."""
        out = {}
        for remote, name in (
            (installer.DEBUGGER_PRELOAD_ENTRY, installer.DEFAULT_PAYLOAD_LAUNCHER),
            (installer.DEBUGGER_EXE, installer.DEFAULT_PAYLOAD_DAEMON),
        ):
            path = self.debugger_root / name
            expect(
                path.is_file() and sha256_file(path) == installer.DEBUGGER_PINS[remote],
                f"{path} is not the pinned debugger file; name a checkout that has it with --debugger-root",
            )
            out[remote] = path.read_bytes()
        return out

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


def everything(camera: Path) -> dict[str, str]:
    """``/setting``, ``/etc`` and ``/tmp_bt``, the installer's run file and folders included."""
    return {
        f"{root}/{path}": digest
        for root in ("setting", "etc", "tmp_bt")
        for path, digest in tree_hashes(camera / root).items()
    }


@dataclass(frozen=True)
class HeldInstall:
    """An install that still runs on ``camera``, and its worker's shell, which waits."""

    camera: Path
    install: subprocess.Popen[str]
    worker: int
    nonce: str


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
                "killed-shell",
                "The worker's shell dies alone while its mv has yet to write",
                self.killed_shell,
            ),
            Step(
                "killed-before-sync",
                "The worker dies between the preload's mv and its sync",
                self.killed_before_sync,
            ),
            Step(
                "late-worker",
                "An old worker starts after the recovery closed its run",
                self.late_worker,
            ),
            Step("inert-install", "Inert install with the receipt", self.install),
            Step(
                "inert-hook",
                "The hook model does not launch while the marker exists",
                self.inert,
            ),
            Step(
                "worker-only",
                "A worker-only install changes the script alone, and back",
                self.worker_only,
            ),
            Step(
                "marker-removal",
                "The hook model launches once the marker is removed",
                self.arm,
            ),
            Step("no-card", "A start without the card only logs", self.no_card),
            Step("two-strikes", "Two failed starts, then a strike stop", self.strikes),
            Step("strike-reset", "Supervised strike reset, then a start", self.reset),
            Step("strike-clear", "One strike clears to 0 exactly once", self.clear),
            Step("log-rotation", "The full boot log rotates", self.rotation),
            Step(
                "damaged-preload",
                "Uninstall refuses a damaged preload until it is repaired",
                self.damaged_preload,
            ),
            Step(
                "debugger-not-ready",
                "No exit 0 while the USB debugger could not start again",
                self.not_ready,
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
        """One whole installer run on ``camera``: its exit code and everything it printed."""
        proc = subprocess.run(
            self.installer_argv(camera, *args),
            cwd=PROJECT_ROOT,
            capture_output=True,
            text=True,
            timeout=600,
            check=False,
        )
        return proc.returncode, proc.stdout + proc.stderr

    def expect_closed(self, camera: Path, text: str) -> None:
        """The run that printed ``text`` and exited 0 closed its run file, and nothing holds the lock."""
        nonces = _RESULT_NONCE.findall(text)
        line = self.run_line(camera)
        expect(
            len(nonces) == 1 and line == f"closed {nonces[0]}\n",
            f"after exit 0 for run {nonces} the run file holds {line!r}",
        )
        lock = camera / installer.LOCK_PATH.lstrip("/")
        free = subprocess.run(["flock", "-n", str(lock), "true"], check=False)
        expect(free.returncode == 0, "the installer's lock is still held after exit 0")

    def run_line(self, camera: Path) -> str:
        path = camera / installer.RUN_PATH.lstrip("/")
        return path.read_text(encoding="ascii") if path.is_file() else "(no run file)"

    def exec(
        self,
        command: str,
        answer: str,
        camera: Path | None = None,
        status: int = 0,
    ) -> None:
        """A runbook exec, through the same fake prefix as the installer's."""
        proc = subprocess.run(
            [*self.prefix(camera or self.camera), "exec", command],
            cwd=PROJECT_ROOT,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
        expect(
            proc.returncode == status and proc.stdout.strip() == answer,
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
            f"the hook library's strings name {DEBUGGER_EXE} and not {installer.IM_EXE}; WiFiSync flags {flags:#x}",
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
        (self.camera / MOUNTS).write_text(MOUNT_TABLE, encoding="ascii")
        notes = self.parts.extract(self.setting, self.etc)
        for path, why in (
            (self.setting / "Backup.bin", "/setting"),
            (self.etc / "toprc", "/etc"),
        ):
            expect(path.is_file(), f"the extracted {why} has no {path.name}")
        for remote, content in self.parts.debugger().items():
            path = self.camera / remote.lstrip("/")
            if not path.exists():
                path.write_bytes(content)
                notes.append(f"added the pinned {remote}: the image has none")
            path.chmod(0o755)  # the images carry no mode; the camera runs the daemon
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

    def install_on(self, camera: Path, out_name: str) -> tuple[tuple[str, str], bytes]:
        """A whole inert install, checked. Returns the saved original's path and SHA-256, and the new preload."""
        before = (camera / "etc/ld.so.preload").read_bytes()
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
        after = self.expect_installed(camera, before)
        self.expect_closed(camera, text)
        return saved[0], after

    def expect_installed(self, camera: Path, before: bytes) -> bytes:
        """``camera`` holds a finished inert install over the preload ``before``; returns the new preload."""
        self.expect_trees(
            camera,
            self.before,
            COMPANIONS | {"disable_sd_boot"},
            {"ld.so.preload", "ld.so.preload.stock_bak"},
        )
        for name in COMPANIONS:
            got = sha256_file(camera / "setting" / name)
            expect(
                got == self.artifacts[f"companion/{name}"],
                f"/setting/{name} has sha256 {got}",
            )
        after = (camera / "etc/ld.so.preload").read_bytes()
        want = before + (b"" if before.endswith(b"\n") else b"\n") + HOOK_LINE
        expect(after == want, f"ld.so.preload holds {after!r}, not {want!r}")
        expect(
            (camera / "etc/ld.so.preload.stock_bak").read_bytes()
            == self.preload["before the install"],
            "ld.so.preload.stock_bak is not the preload from before the install",
        )
        return after

    def install(self) -> list[str]:
        self.saved_preload, after = self.install_on(self.camera, "install")
        self.preload["after the install"] = after
        return [
            "three companions, the marker and one added preload line; nothing else changed"
        ]

    # Three installs whose worker is held at a chosen point, each on its own copy with no install yet.

    @contextlib.contextmanager
    def held_install(
        self, name: str, stand_in: tuple[str, str]
    ) -> Generator[HeldInstall]:
        """An install that runs while its worker waits at ``stand_in``. Later workers do not wait."""
        camera = self.run_dir / f"camera-{name}"
        shutil.copytree(self.camera, camera)
        hold_worker(camera, stand_in, os.getpid())
        install = subprocess.Popen(
            self.installer_argv(camera, *self.install_args(f"{name}-install")),
            cwd=PROJECT_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            start_new_session=True,
        )
        try:
            worker, nonce = self.wait_for_held_worker(camera, install)
            spare_later_workers(camera)
            yield HeldInstall(camera, install, worker, nonce)
        finally:
            # First what could still start a worker, then every worker.
            if install.poll() is None:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(install.pid, signal.SIGKILL)
                install.communicate()
            kill_exec_processes(camera)
            shutil.rmtree(camera / HOLD_DIR)

    def wait_for_held_worker(
        self, camera: Path, install: subprocess.Popen[str]
    ) -> tuple[int, str]:
        """The held worker's PID and nonce, once the PC has the launch's answer and asks for the receipt."""
        deadline = time.monotonic() + HOLD_SECS
        while True:
            # Either can be missing until the worker has come that far.
            with contextlib.suppress(OSError, ValueError):
                pid = int((camera / HOLD_DIR / "held").read_text(encoding="ascii"))
                nonce = self.run_line(camera).split()[1]
                done = installer.stage_paths(nonce)["done"]
                if any(call[:2] == ["read", done] for call in self.calls(camera)):
                    return pid, nonce
            if install.poll() is not None:
                text, _ = install.communicate()
                raise StepFailed(
                    f"the install exited {install.returncode} before its worker came to the point where it "
                    f"is held: {text[-900:]}"
                )
            expect(
                time.monotonic() < deadline, "no worker came to the point to hold it"
            )
            time.sleep(0.05)

    def expect_unknown(self, held: HeldInstall, timeout: float, state: str) -> str:
        """The held install ends by itself within ``timeout`` as a failure, and leaves its run file ``state``."""
        text, _ = held.install.communicate(timeout=timeout)
        rc = held.install.returncode
        expect(
            rc == installer.RC_UNKNOWN
            and RECOVERY in text
            and '"installed_inert"' not in text,
            f"the install exited {rc}, not 4 with {RECOVERY!r}: {text[-900:]}",
        )
        line = self.run_line(held.camera)
        expect(
            line == f"{state} {held.nonce}\n",
            f"after exit 4 for run {held.nonce} the run file holds {line!r}, not {state}",
        )
        return text

    def wait_for_worker_end(self, camera: Path) -> None:
        deadline = time.monotonic() + HOLD_SECS
        while left := exec_processes(camera):
            expect(time.monotonic() < deadline, f"processes {left} never ended")
            time.sleep(0.05)

    def killed_shell(self) -> list[str]:
        with self.held_install("killed-shell", MV_WAITS_BEFORE) as held:
            camera = held.camera
            os.kill(held.worker, signal.SIGKILL)  # the shell alone
            deadline = time.monotonic() + KILL_SECS
            while held.worker in (left := exec_processes(camera)):
                expect(time.monotonic() < deadline, "the shell outlived SIGKILL")
                time.sleep(0.05)
            expect(bool(left), "no child of the worker outlived its shell")
            held.install.terminate()
            self.expect_unknown(held, 120, "used")
            # Everything but the rename: the preload is the old one and its candidate lies beside it.
            self.expect_trees(
                camera,
                self.before,
                COMPANIONS | {"disable_sd_boot"},
                {
                    "ld.so.preload.stock_bak",
                    f"ld.so.preload.sdboot_{held.nonce}.new",
                },
            )
            before = everything(camera)
            uninstall = ["--mode", "uninstall", "--output-dir"]
            uninstall.append(str(self.installer_out / "killed-shell-refused-uninstall"))
            for mode, args in (
                ("uninstall", uninstall),
                ("install", self.install_args("killed-shell-refused-install")),
            ):
                calls = len(self.calls(camera))
                rc, text = self.installer(camera, *args)
                expect(
                    rc == installer.RC_REFUSED and LOCK_REFUSAL in text,
                    f"a second run ({mode}) exited {rc} while a child of the killed worker had yet to write, "
                    f"not 2 with {LOCK_REFUSAL!r}: {text[-900:]}",
                )
                # Its one exec is the try for the lock.
                self.expect_calls(camera, calls, ["exec"], f"the refused {mode}")
            self.exec(MARKER_REMOVE_COMMAND, "LOCK_HELD", camera, status=1)
            self.expect_same(camera, before, "a refused command")
            release_worker(camera)
            self.wait_for_worker_end(camera)
            # The child did write after all of that, so the refusals were needed.
            self.expect_installed(camera, self.preload["before the install"])
        self.uninstall_from(camera, "killed-shell-uninstall", set(), {STOCK_BAK})
        self.install_on(camera, "killed-shell-install-again")
        return [
            (
                "with the worker's shell killed and its mv still waiting to write: the install exited 4 (ended "
                "with SIGTERM); a second run, uninstall and then install, exited 2; the runbook's marker "
                "removal answered LOCK_HELD; none of them changed a file"
            ),
            "the mv then wrote the new preload and ended; uninstall exited 0 and the next install exited 0",
        ]

    def killed_before_sync(self) -> list[str]:
        with self.held_install("killed-before-sync", MV_WAITS_AFTER) as held:
            camera = held.camera
            kill_exec_processes(camera)  # the shell and the mv that has done its rename
            text = self.expect_unknown(
                held, installer.DONE_POLL_TIMEOUT_S + 120, "used"
            )
            expect(
                "did not appear within" in text,
                f"the install did not end at its own time limit: {text[-900:]}",
            )
            self.expect_installed(camera, self.preload["before the install"])
        self.uninstall_from(camera, "killed-before-sync-uninstall", set(), {STOCK_BAK})
        return [
            (
                "the install ended at its own time limit with exit 4, although every file read back as a "
                "finished inert install; uninstall then exited 0"
            )
        ]

    def late_worker(self) -> list[str]:
        with self.held_install("late-worker", SH_STARTS_LATE) as held:
            camera = held.camera
            held.install.terminate()
            self.expect_unknown(held, 120, "open")
            self.expect_trees(camera, self.before, set(), set())
            self.uninstall_from(camera, "late-worker-uninstall", set(), set())
            before = everything(camera)
            release_worker(camera)
            self.wait_for_worker_end(camera)
            self.expect_same(camera, before, "the late worker")
            said = (camera / HOLD_DIR / "out").read_text(encoding="utf-8")
            expect(
                said.strip() == "__A6400_SDBOOT_ERROR__:run_not_open",
                f"the late worker said {said!r}, not run_not_open",
            )
        return [
            (
                "the install exited 4 (ended with SIGTERM) before its launched worker ran a line; uninstall "
                "exited 0 and closed its own run; the old worker then ran, stopped with run_not_open and "
                "changed nothing in /setting, /etc or /tmp_bt"
            )
        ]

    def expect_same(self, camera: Path, before: dict[str, str], who: str) -> None:
        changed = sorted(tree_changes(before, everything(camera)))
        expect(not changed, f"{who} changed {changed}")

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

    def worker_only(self) -> list[str]:
        camera = self.run_dir / "camera-worker-only"
        shutil.copytree(self.camera, camera)
        before = camera_trees(camera)
        other = self.run_dir / "build-other-worker"
        for name in ("card", "companion"):
            shutil.copytree(self.build_dir / name, other / name)
        shutil.copy2(self.build_dir / "build.json", other)
        script = other / "companion" / installer.SCRIPT_NAME
        script.write_bytes(script.read_bytes() + b"# another worker\n")

        def install(build: Path, out_name: str) -> tuple[int, str]:
            args = self.install_args(out_name)
            args[args.index("--build") + 1] = str(build)
            return self.installer(camera, *args, "--worker-only")

        # It takes the two lines and nothing else, so a preload with blank lines is refused first.
        preload = camera / "etc/ld.so.preload"
        if preload.read_bytes() != DEBUGGER_LINE + HOOK_LINE:
            rc, text = install(other, "worker-only-blank-lines")
            expect(
                rc == installer.RC_REFUSED and "never changes it" in text,
                f"a worker-only install over another preload exited {rc}: {text[-900:]}",
            )
            self.expect_trees(camera, before, set(), set())
            preload.write_bytes(DEBUGGER_LINE + HOOK_LINE)
            before = camera_trees(camera)
        rc, text = install(other, "worker-only")
        expect(
            rc == 0 and '"worker_installed_inert"' in text,
            f"the worker-only install exited {rc}: {text[-900:]}",
        )
        self.expect_closed(camera, text)
        self.expect_trees(camera, before, {installer.SCRIPT_NAME}, set())
        installed = camera / "setting" / installer.SCRIPT_NAME
        expect(
            sha256_file(installed) == sha256_file(script),
            "the other worker is not the installed one",
        )
        rc, text = install(self.build_dir, "worker-only-back")
        expect(rc == 0, f"putting the worker back exited {rc}: {text[-900:]}")
        self.expect_trees(camera, before, set(), set())
        marker = camera / "setting/disable_sd_boot"
        marker.unlink()
        armed = camera_trees(camera)
        rc, text = install(other, "worker-only-armed")
        expect(
            rc == installer.RC_FAILED and "marker_missing_before" in text,
            f"a worker-only install without the marker exited {rc}: {text[-900:]}",
        )
        self.expect_trees(camera, armed, set(), set())
        return [
            "only mlv2_sd_boot.sh changed, the second install put it back, and nothing changed without the marker"
        ]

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
        self.exec(STRIKE_RESET_COMMAND, "STRIKES_RESET")
        self.expect_strikes(rig, b"0\n")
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
        live = self.preload["after the install"]
        for kind, data, why in (
            ("empty", b"", f"{installer.PRELOAD_PATH} does not hold "),
            ("missing", None, f"{installer.PRELOAD_PATH} is missing"),
            # The hook's line with a space after it, which an exact match would leave in the file.
            (
                "near-copy",
                live.replace(HOOK_LINE, HOOK_LINE[:-1] + b" \n"),
                f"{installer.PRELOAD_PATH} holds other entries: ",
            ),
            # These two make the camera's loader warn into every reply.
            (
                "cut-name",
                b"/setting/usb_debug_lau",
                f"{installer.PRELOAD_PATH} does not hold ",
            ),
            (
                "random-bytes",
                RANDOM_PRELOAD,
                f"{installer.PRELOAD_PATH} does not hold ",
            ),
        ):
            camera = self.run_dir / f"camera-preload-{kind}"
            shutil.copytree(self.camera, camera)
            preload = camera / "etc/ld.so.preload"
            expect(data != live, f"the {kind} preload is not a damaged one")
            if data is None:
                preload.unlink()
            else:
                preload.write_bytes(data)
            warnings = loader_warnings(camera).decode("utf-8", "replace").split("\n")
            warnings.pop()
            try:
                self.repair_and_uninstall(camera, kind, why, warnings)
            except StepFailed as exc:
                raise StepFailed(f"{kind} preload: {exc}") from exc
            notes.append(
                f"{kind} preload: uninstall refused with exit 2 and changed nothing; repair-preload exited 0, "
                "put back the exact original bytes and changed nothing else; uninstall then exited 0"
                + (
                    f"; the loader's {len(warnings)} warning(s) came before the stage and the launch answer, "
                    "and are in the repair's record"
                    if warnings
                    else ""
                )
            )
        return notes

    def repair_and_uninstall(
        self, camera: Path, kind: str, why: str, warnings: list[str]
    ) -> None:
        damaged = camera_trees(camera)
        before = everything(camera)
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
        self.expect_same(camera, before, "the refused uninstall")

        copy, digest = self.saved_preload
        out = self.installer_out / f"{kind}-repair"
        rc, text = self.installer(
            camera,
            "--mode",
            "repair-preload",
            "--preload-copy",
            copy,
            "--preload-sha256",
            digest,
            "--output-dir",
            str(out),
        )
        expect(
            rc == 0 and '"preload_repaired"' in text,
            f"repair-preload exited {rc}: {text[-900:]}",
        )
        # The shells of the stage and the launch warn; the closing one starts over the repaired preload.
        record = json.loads((out / "run-receipt.json").read_text(encoding="utf-8"))
        expect(
            record["loader_warnings"] == warnings * 2,
            f"repair-preload recorded {record['loader_warnings']!r}, not twice {warnings!r}",
        )
        preload = camera / "etc/ld.so.preload"
        after = preload.read_bytes() if preload.is_file() else None
        original = self.preload["before the install"]
        expect(
            after == original,
            f"repair-preload left {after!r} in ld.so.preload, not {original!r}",
        )
        self.preload[f"after the repair of the {kind} preload"] = original
        self.expect_trees(camera, damaged, set(), {"ld.so.preload"})
        self.expect_closed(camera, text)
        expect(
            not hook_would_launch(camera), "the hook model launches after the repair"
        )
        self.uninstall_from(camera, f"{kind}-uninstall", BOOT_FILES, {STOCK_BAK})

    def not_ready(self) -> list[str]:
        """One cause, the launcher's own off switch, on a copy of the armed, used camera."""
        camera = self.run_dir / "camera-not-ready"
        shutil.copytree(self.camera, camera)
        stop = camera / installer.DEBUGGER_STOPS[0].lstrip("/")
        stop.touch()
        before = everything(camera)
        rc, text = self.installer(camera, *self.install_args("not-ready-install"))
        expect(
            rc == installer.RC_REFUSED and installer.NOT_READY in text,
            f"install exited {rc}, not 2 with {installer.NOT_READY!r}: {text[-900:]}",
        )
        self.expect_same(camera, before, "the refused install")
        out = str(self.installer_out / "not-ready-uninstall")
        rc, text = self.installer(camera, "--mode", "uninstall", "--output-dir", out)
        expect(
            rc == installer.RC_UNKNOWN
            and installer.NOT_READY in text
            and '"uninstalled"' not in text,
            f"uninstall exited {rc}, not 4 with {installer.NOT_READY!r}: {text[-900:]}",
        )
        line = self.run_line(camera)
        expect(line.startswith("used "), f"the run file holds {line!r}, not used")
        stop.unlink()
        self.uninstall_from(camera, "ready-uninstall", BOOT_FILES, {STOCK_BAK})
        return [
            (
                f"with {installer.DEBUGGER_STOPS[0]} there: install exited 2 and changed nothing; uninstall took "
                "the hook out, exited 4 and left its run unclosed; with the file gone uninstall exited 0"
            ),
            "the other causes are in the installer's own tests, not here",
        ]

    def uninstall_from(
        self, camera: Path, out_name: str, setting: set[str], etc: set[str]
    ) -> bytes:
        """Uninstall, and check what is left; returns the preload it left.

        The debugger's line alone is in the preload. Apart from that, ``setting`` and ``etc`` are the only
        paths that differ from before the install.
        """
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
        expect(
            after == DEBUGGER_LINE,
            f"ld.so.preload holds {after!r}, not {DEBUGGER_LINE!r}",
        )
        # Every other file, the debugger's two included, must hash as before the install.
        rewritten = self.preload["before the install"] != DEBUGGER_LINE
        self.expect_trees(
            camera,
            self.before,
            setting,
            etc | ({"ld.so.preload"} if rewritten else set()),
        )
        self.expect_closed(camera, text)
        expect(not hook_would_launch(camera), "the hook model still launches")
        return after

    def uninstall(self) -> list[str]:
        self.preload["after the uninstall"] = self.uninstall_from(
            self.camera, "uninstall", BOOT_FILES, {STOCK_BAK}
        )
        return [
            "the preload holds the debugger's line alone; debugger files byte-identical to before the install",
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
    lines += ["", "## What ran", "", "In a full run, these run on this PC:", ""]
    lines += [f"- {item}" for item in RAN]
    lines += ["", "## What is only modelled", ""]
    lines += ["Not the real thing in any run, so a PASS does not cover them:", ""]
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
        "--debugger-root",
        type=Path,
        default=DEFAULT_DEBUGGER_ROOT,
        help="checkout whose devcrashday_a6400/ holds the debugger's two pinned files",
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
        parts if parts is not None else RealParts(args.images, args.debugger_root),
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
