"""ILCE-6400 SD boot installer over the USB debugger (spec #65 T5, markwhat1/a6400-wifi #70).

Hermetic: every camera call goes to a fake transport that records it, and the live transport
constructor fails the test if it is ever reached. No camera, card or network.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import itertools
import json
import os
import re
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from collections.abc import Callable
from pathlib import Path
from typing import Any, ClassVar, cast
from unittest import mock

from project_paths import PROJECT_ROOT
from src.a6400.targets import usb_debugger_compat
from tests.test_mlv2_sd_boot_ilce6400 import _make_fw200_sd_build
from tools.research import a6400_sd_boot_install as inst6400
from tools.research import a6400_sd_boot_rehearsal as rehearsal

OWNER = [
    "--owner-authorized-sd-boot",
    "--confirm-firmware-200",
    "--permit-control-pipe",
]
DEBUGGER = [
    "--transport",
    "debugger",
    "--debugger-cmd",
    "fake-debugger --transport extcmd",
]
LAUNCHER_LINE = b"/setting/usb_debug_launcher.so"
# Stand-ins for the debugger's two pinned files; the tests pin these bytes instead.
DEBUGGER_FILES = {
    inst6400.DEBUGGER_PRELOAD_ENTRY: b"\x7fELFLAUNCHER",
    inst6400.DEBUGGER_EXE: b"\x7fELFDEBUGD",
}
OUR_LINE = inst6400.PRELOAD_ENTRY.encode("ascii")
ETC_DEVICE = "/dev/nflasha10"
# A synthetic /etc partition of the real size (12,582,912 bytes), not a captured image.
ETC_IMAGE = bytes(range(256)) * (inst6400.ETC_PARTITION_BYTES // 256)
JOINT_HOOK_PATHS = b"/setting/a6400_usb_debugd.elf\0/setting/disable_sd_boot\0/setting/mlv2_sd_boot.sh\0"
INFO_TEXT = (
    "A6400_USB_DEBUG_V1\nprotocol=2\npid={pid}\nuid=0\neuid=0\ngid=0\ntransport=usb_extcmd\n"
    "transports=usb_extcmd,a6400_dbg\nfeature=0x23\nexec_timeout_ms=5000\nmax_data=4064\n"
)
HAVE_SH = (
    os.name != "nt"
    and os.path.isdir("/proc/self")
    and all(
        shutil.which(tool)
        for tool in ("sh", "sha1sum", "sha256sum", "cut", "cmp", "flock")
    )
)
# The host's own tools: a shell's PATH may start with wrappers (an rm guard).
SYSTEM_BIN_PATH = "/usr/bin:/bin"
# On /tmp_bt, the camera's tmpfs: the run file, and every run's folder.
RUN = "/tmp_bt/a6400_sdboot.run"
FOLDERS = "/tmp_bt/a6400_sdboot"
# Every exec but the launch checks the RAM disk and takes the lock before anything else.
LOCKED_PREFIX = (
    "exec 2>/dev/null ; b=/bin/busybox ; $b grep -q ' /tmp_bt tmpfs rw[, ]' /proc/mounts || "
    "{ echo __A6400_SDBOOT_NO_RAM__ ; exit 1 ; } ; exec 9>>/tmp_bt/a6400_sdboot.flock ; "
    "$b flock -n 9 || { echo __A6400_SDBOOT_LOCKED__ ; exit 1 ; } ; "
)
STAGE_RE = re.compile(
    re.escape(LOCKED_PREFIX) + r".* && echo open (?P<nonce>[0-9a-f]{32}) > \S+ && .*"
)
CLOSE_RE = re.compile(
    re.escape(LOCKED_PREFIX) + r".* && echo closed (?P<nonce>[0-9a-f]{32}) > \S+ && .*"
)
CLOSED_LINE = r"\Aclosed [0-9a-f]{32}\n\Z"
LAUNCH_RE = re.compile(
    r"sh (?P<worker>/tmp_bt/a6400_sdboot/(?P<nonce>[0-9a-f]{32})/worker\.sh)"
    r" </dev/null >/dev/null 2>&1 & echo __A6400_SDBOOT_LAUNCHED__:(?P=nonce)"
)


class LiveTransportReached(AssertionError):
    pass


def _live_transport_forbidden(*_args: object, **_kwargs: object) -> object:
    raise LiveTransportReached("a test reached the live debugger transport constructor")


# For the one test that runs a local script as the prefix.
PrefixTransport = inst6400.CommandPrefixTransport
# Every test in this module runs with the live transport constructor replaced by a failure.
_LIVE_TRANSPORT_GUARD = mock.patch.object(
    inst6400, "CommandPrefixTransport", _live_transport_forbidden
)


def setUpModule() -> None:
    _LIVE_TRANSPORT_GUARD.start()


def tearDownModule() -> None:
    _LIVE_TRANSPORT_GUARD.stop()


class FakeClock:
    def __init__(self) -> None:
        self.now = 0.0
        self.sleeps = 0

    def clock(self) -> float:
        return self.now

    def sleep(self, seconds: float) -> None:
        self.now += seconds
        self.sleeps += 1


def companions_of(build: Path) -> dict[str, dict[str, object]]:
    return cast(
        "dict[str, dict[str, object]]", inst6400.validate_sd_build(build)["companions"]
    )


def make_camera_tree(root: Path, preload: bytes | None = LAUNCHER_LINE + b"\n") -> None:
    """A fake camera filesystem: /setting with the debugger, /etc, /tmp_bt, its mount table and /version.txt."""
    for sub in ("setting", "etc", "tmp_bt"):
        (root / sub).mkdir(parents=True, exist_ok=True)
    (root / "mounts").write_text(
        "tmpfs /tmp_bt tmpfs rw,relatime 0 0\n", encoding="ascii"
    )
    (root / "setting" / "Backup.bin").write_bytes(b"BACKUP")
    for remote, data in DEBUGGER_FILES.items():
        (root / remote.lstrip("/")).write_bytes(data)
        (root / remote.lstrip("/")).chmod(0o755)
    (root / "etc" / "toprc").write_bytes(b"TOPRC")
    (root / "version.txt").write_text(
        inst6400.FW200_SYSTEM_VERSION + "\n", encoding="ascii"
    )
    if preload is not None:
        (root / "etc" / "ld.so.preload").write_bytes(preload)


def worker_env(root: Path) -> dict[str, str]:
    return dict(
        os.environ,
        MLV2_TEST_TMP_BT=str(root / "tmp_bt"),
        MLV2_TEST_SETTING_ROOT=str(root / "setting"),
        MLV2_TEST_ETC_ROOT=str(root / "etc"),
        MLV2_TEST_SKIP_MOUNT_CHECK="1",
        MLV2_TEST_NO_BUSYBOX="1",
    )


class FakeCamera:
    """Stands in for the debugger command prefix: a camera tree under ``root``, every call recorded.

    ``exec`` knows only the installer's stage, launch and closing commands. Stage and closing run with
    ``sh`` on the tree; the launch runs the pushed worker there through the ``MLV2_TEST_*`` overrides.
    The lock is a real ``flock`` in all three. Over a preload that names a missing library every reply starts
    with the loader's warnings, and so does the stderr of every program the stage and closing execs start.
    """

    def __init__(self, root: Path, *, pid: int = 1234) -> None:
        self.root = root
        self.calls: list[tuple[object, ...]] = []
        self.info_text = INFO_TEXT.format(pid=pid)
        self.etc_reads: list[bytes] = []
        self.read_faults: dict[str, Exception] = {}
        self.on_launch = self.run_worker
        self.path = SYSTEM_BIN_PATH

    def loader_warnings(self) -> bytes:
        return rehearsal.loader_warnings(self.root)

    def reply(self, status: int, output: bytes) -> inst6400.ExecResult:
        """What the installer gets of one frame, as tools.camera_debugger decodes it."""
        limit = inst6400.EXEC_PAYLOAD_LIMIT
        return inst6400.ExecResult(
            status, output[:limit].decode("utf-8", "replace"), len(output) > limit
        )

    def cam(self, remote: str) -> Path:
        return self.root / remote.lstrip("/")

    def info(self) -> str:
        self.calls.append(("info",))
        return self.info_text

    def exec(self, command: str) -> inst6400.ExecResult:
        self.calls.append(("exec", command))
        assert len(command.encode()) < inst6400.EXEC_PAYLOAD_LIMIT
        if STAGE_RE.fullmatch(command) or CLOSE_RE.fullmatch(command):
            return self.shell(command)
        launched = LAUNCH_RE.fullmatch(command)
        if launched:
            warnings = self.loader_warnings()
            self.on_launch(launched["worker"], launched["nonce"])
            tag = f"__A6400_SDBOOT_LAUNCHED__:{launched['nonce']}\n"
            return self.reply(0, warnings + tag.encode())
        raise AssertionError(f"unexpected exec: {command!r}")

    def shell(self, command: str) -> inst6400.ExecResult:
        """Run ``command`` with the host's own tools, its camera paths moved into the tree."""
        local = (
            command.replace("b=/bin/busybox ;", "b= ;")
            .replace("/tmp_bt/", f"{self.root}/tmp_bt/")
            .replace("/setting/", f"{self.root}/setting/")
            .replace("/proc/mounts", f"{self.root}/mounts")
        )
        warnings = self.loader_warnings()
        env = {"PATH": self.path}
        if warnings:
            env = rehearsal.loader_env(self.root, warnings)
        proc = subprocess.run(
            ["/bin/sh", "-c", local],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=60,
            check=False,
        )
        return self.reply(proc.returncode, warnings + proc.stdout)

    def push(self, local: Path, remote: str) -> None:
        self.calls.append(("push", remote))
        target = self.cam(remote)
        if not target.parent.is_dir():
            raise inst6400.TransportError(f"push: no parent directory for {remote}")
        target.write_bytes(Path(local).read_bytes())

    def read(self, remote: str, local: Path, limit: int) -> bool:
        self.calls.append(("read", remote, limit))
        fault = self.read_faults.get(remote)
        if fault is not None:
            raise fault
        if remote == ETC_DEVICE:
            data = self.etc_reads.pop(0) if self.etc_reads else ETC_IMAGE
        else:
            path = self.cam(remote)
            if not path.is_file():
                raise inst6400.RemoteFileMissing(remote)
            data = path.read_bytes()
        local = Path(local)
        assert not local.exists(), f"read would overwrite {local}"
        local.write_bytes(data[:limit])
        return len(data) > limit

    def run_worker(self, worker: str, nonce: str) -> None:
        del nonce  # the worker knows its own
        subprocess.run(
            ["sh", str(self.cam(worker))],
            env=worker_env(self.root),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=60,
            check=False,
        )

    def ops(self, kind: str) -> list[tuple[object, ...]]:
        return [call for call in self.calls if call[0] == kind]


class DebuggerTestCase(unittest.TestCase):
    """Temp project root (artifacts/ lives there), a valid build, a fake camera and fake clock."""

    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.project = self.tmp / "project"
        (self.project / "artifacts").mkdir(parents=True)
        self.enterContext(mock.patch.object(inst6400, "PROJECT_ROOT", self.project))
        pins = {path: inst6400.sha256_bytes(d) for path, d in DEBUGGER_FILES.items()}
        self.enterContext(mock.patch.dict(inst6400.DEBUGGER_PINS, pins))
        self.build = self.tmp / "build"
        _make_fw200_sd_build(self.build, joint=True)
        self.camera = FakeCamera(self.tmp / "camera")
        make_camera_tree(self.camera.root)
        self.clock = FakeClock()

    def run_main(
        self, argv: list[str], camera: FakeCamera | None = None
    ) -> tuple[int, str, str]:
        camera = camera or self.camera
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = inst6400.main(
                argv,
                transport_factory=lambda _prefix: camera,
                sleep=self.clock.sleep,
                clock=self.clock.clock,
            )
        return rc, out.getvalue(), err.getvalue()

    def artifacts(self, name: str) -> Path:
        return self.project / "artifacts" / name

    def take_backup(self, name: str = "etc-backup") -> Path:
        """A real backup-etc run against the fake camera; returns its receipt path."""
        rc, _, err = self.run_main(
            [
                "--mode",
                "backup-etc",
                *OWNER,
                *DEBUGGER,
                "--output-dir",
                str(self.artifacts(name)),
                "--yes",
            ]
        )
        self.assertEqual(rc, 0, err)
        self.camera.calls.clear()
        return self.artifacts(name) / inst6400.BACKUP_RECEIPT_NAME

    def install_argv(self, receipt: Path | None, *extra: str) -> list[str]:
        argv = [
            "--mode",
            "install",
            "--build",
            str(self.build),
            *OWNER,
            *DEBUGGER,
            *extra,
        ]
        if receipt is not None:
            argv += ["--backup-receipt", str(receipt)]
        return argv


class GateTests(DebuggerTestCase):
    def test_camera_modes_without_owner_flags_print_the_closed_message_and_send_nothing(
        self,
    ) -> None:
        for mode in inst6400.DEBUGGER_MODES:
            for owner in ([], OWNER[:1], OWNER[:2]):
                with self.subTest(mode=mode, owner=owner):
                    argv = [
                        "--mode",
                        mode,
                        "--build",
                        str(self.build),
                        *owner,
                        *DEBUGGER,
                        "--yes",
                        "--output-dir",
                        str(self.artifacts(mode)),
                    ]
                    rc, _, err = self.run_main(argv)
                    self.assertEqual(rc, 2)
                    self.assertIn("Camera entry is closed by default", err)
                    self.assertEqual(self.camera.calls, [])
                    self.assertFalse(self.artifacts(mode).exists())

    def test_full_install_and_full_uninstall_stay_closed_under_every_flag_combination(
        self,
    ) -> None:
        receipt = self.take_backup()
        groups = [[flag] for flag in OWNER] + [
            DEBUGGER,
            ["--yes"],
            ["--inert"],
            ["--backup-receipt", str(receipt)],
        ]
        for mode in ("full-install", "full-uninstall"):
            for chosen in itertools.product((False, True), repeat=len(groups)):
                argv = ["--mode", mode, "--build", str(self.build)]
                for use, group in zip(chosen, groups):
                    if use:
                        argv += group
                with self.subTest(argv=argv):
                    rc, _, _ = self.run_main(argv)
                    self.assertEqual(rc, 2)
        self.assertEqual(self.camera.calls, [])

    def test_owner_flags_without_the_debugger_transport_are_still_not_qualified(
        self,
    ) -> None:
        for mode in inst6400.DEBUGGER_MODES:
            rc, _, err = self.run_main(
                ["--mode", mode, "--build", str(self.build), *OWNER, "--yes"]
            )
            self.assertEqual(rc, 2)
            self.assertIn("not yet", err)
        self.assertEqual(self.camera.calls, [])

    def test_without_yes_the_plan_is_printed_and_nothing_is_sent(self) -> None:
        receipt = self.take_backup()
        out_dir = self.artifacts("plan-run")
        cases = {
            "backup-etc": [
                "--mode",
                "backup-etc",
                *OWNER,
                *DEBUGGER,
                "--output-dir",
                str(out_dir),
            ],
            "uninstall": [
                "--mode",
                "uninstall",
                *OWNER,
                *DEBUGGER,
                "--output-dir",
                str(out_dir),
            ],
            "install": self.install_argv(
                receipt, "--inert", "--output-dir", str(out_dir)
            ),
        }
        companions = companions_of(self.build)
        for mode, argv in cases.items():
            with self.subTest(mode=mode):
                rc, out, err = self.run_main(argv)
                self.assertNotEqual(rc, 0)
                self.assertIn("--yes", err)
                self.assertIn("PLAN", out)
                self.assertEqual(self.camera.calls, [])
                self.assertFalse(out_dir.exists())
        rc, out, _ = self.run_main(cases["install"])
        for key, remote in inst6400.COMPANION_DESTS.items():
            self.assertIn(remote, out)
            self.assertIn(str(companions[key]["sha256"]), out)
        self.assertIn(inst6400.PRELOAD_ENTRY, out)
        self.assertIn("/setting/disable_sd_boot", out)
        self.assertIn("INSTALLED_INERT", out)

    def test_inert_applies_only_to_install(self) -> None:
        rc, _, err = self.run_main(
            ["--mode", "uninstall", *OWNER, *DEBUGGER, "--inert", "--yes"]
        )
        self.assertEqual(rc, 2)
        self.assertIn("--inert", err)
        self.assertEqual(self.camera.calls, [])

    def test_the_live_transport_constructor_is_never_reached_by_a_test(self) -> None:
        out_dir = self.artifacts("live")
        with (
            contextlib.redirect_stdout(io.StringIO()),
            self.assertRaises(LiveTransportReached),
        ):
            inst6400.main(
                [
                    "--mode",
                    "uninstall",
                    *OWNER,
                    *DEBUGGER,
                    "--output-dir",
                    str(out_dir),
                    "--yes",
                ]
            )


class BackupEtcTests(DebuggerTestCase):
    def backup_argv(self, name: str) -> list[str]:
        return [
            "--mode",
            "backup-etc",
            *OWNER,
            *DEBUGGER,
            "--output-dir",
            str(self.artifacts(name)),
            "--yes",
        ]

    def etc_reads(self) -> list[tuple[object, ...]]:
        return [call for call in self.camera.ops("read") if call[1] == ETC_DEVICE]

    def test_two_exact_size_equal_reads_pass_and_write_the_receipt(self) -> None:
        rc, _, err = self.run_main(self.backup_argv("b1"))
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.etc_reads(), [("read", ETC_DEVICE, 12_582_913)] * 2)
        self.assertEqual(self.camera.ops("push"), [])
        self.assertEqual(self.camera.ops("exec"), [])
        folder = self.artifacts("b1")
        receipt = json.loads(
            (folder / "backup-receipt.json").read_text(encoding="utf-8")
        )
        digest = hashlib.sha256(ETC_IMAGE).hexdigest()
        self.assertEqual(receipt["status"], "backup_verified")
        self.assertEqual(receipt["partition_bytes"], 12_582_912)
        self.assertEqual(
            [item["sha256"] for item in receipt["reads"]], [digest, digest]
        )
        self.assertEqual(receipt["camera"]["firmware"], "38111_06.2021081003")
        self.assertIn("A6400_USB_DEBUG_V1", receipt["camera"]["identity"])
        self.assertNotIn("pid=", receipt["camera"]["identity"])
        for item in receipt["reads"]:
            self.assertEqual((folder / item["file"]).read_bytes(), ETC_IMAGE)

    def test_a_short_read_extra_data_or_a_mismatch_fails_and_cannot_gate_an_install(
        self,
    ) -> None:
        cases = {
            "short": [ETC_IMAGE[:-1], ETC_IMAGE],
            "one-extra-byte": [ETC_IMAGE, ETC_IMAGE + b"\0"],
            "two-extra-bytes": [ETC_IMAGE + b"\0\0", ETC_IMAGE],
            "mismatch": [ETC_IMAGE, ETC_IMAGE[:-1] + b"\x01"],
        }
        for name, answers in cases.items():
            with self.subTest(name):
                self.camera.calls.clear()
                self.camera.etc_reads = list(answers)
                rc, _, err = self.run_main(self.backup_argv(name))
                self.assertEqual(rc, inst6400.RC_FAILED, err)
                self.assertEqual(len(self.etc_reads()), 2)
                receipt_path = self.artifacts(name) / "backup-receipt.json"
                receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
                self.assertEqual(receipt["status"], "backup_failed")
                self.camera.calls.clear()
                rc, _, err = self.run_main(self.install_argv(receipt_path, "--yes"))
                self.assertEqual(rc, 2)
                self.assertIn("does not qualify", err)
                self.assertEqual(self.camera.calls, [])

    def test_a_prior_backup_is_never_overwritten(self) -> None:
        receipt = self.take_backup("b1")
        before = {
            path.name: path.read_bytes()
            for path in receipt.parent.iterdir()
            if path.is_file()
        }
        rc, _, err = self.run_main(self.backup_argv("b1"))
        self.assertEqual(rc, 2)
        self.assertIn("exists", err)
        self.assertEqual(self.camera.calls, [])
        after = {
            path.name: path.read_bytes()
            for path in receipt.parent.iterdir()
            if path.is_file()
        }
        self.assertEqual(after, before)

    def test_another_firmware_is_refused_before_the_partition_is_read(self) -> None:
        (self.camera.root / "version.txt").write_text(
            "38111_03.2019052701\n", encoding="ascii"
        )
        rc, _, err = self.run_main(self.backup_argv("b1"))
        self.assertEqual(rc, 2)
        self.assertIn("FW 2.00", err)
        self.assertEqual(self.etc_reads(), [])
        self.assertFalse((self.artifacts("b1") / "backup-receipt.json").exists())


def setting_files(root: Path) -> dict[str, bytes]:
    return {
        path.name: path.read_bytes()
        for path in (root / "setting").iterdir()
        if path.is_file()
    }


@unittest.skipUnless(HAVE_SH, "requires POSIX sh, sha1sum, sha256sum and cut")
class InstallOverDebuggerTests(DebuggerTestCase):
    def companion_bytes(self) -> dict[str, bytes]:
        companions = companions_of(self.build)
        return {
            remote: Path(str(companions[key]["path"])).read_bytes()
            for key, remote in inst6400.COMPANION_DESTS.items()
        }

    def test_inert_install_stages_pushes_launches_once_polls_and_reads_everything_back(
        self,
    ) -> None:
        receipt = self.take_backup()
        self.camera.info_text = INFO_TEXT.format(
            pid=4321
        )  # a new boot: the pid alone may change
        rc, out, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, 0, err)
        calls = self.camera.calls
        execs = [index for index, call in enumerate(calls) if call[0] == "exec"]
        self.assertEqual(len(execs), 3)
        self.assertEqual(execs[2], len(calls) - 1)  # nothing follows the closing exec
        stage = STAGE_RE.fullmatch(str(calls[execs[0]][1]))
        launch = LAUNCH_RE.fullmatch(str(calls[execs[1]][1]))
        close = CLOSE_RE.fullmatch(str(calls[execs[2]][1]))
        assert stage is not None and launch is not None and close is not None
        nonce = stage["nonce"]
        self.assertEqual((launch["nonce"], close["nonce"]), (nonce, nonce))
        self.assertEqual(
            self.camera.cam(RUN).read_text(encoding="ascii"), f"closed {nonce}\n"
        )
        pushes = [index for index, call in enumerate(calls) if call[0] == "push"]
        self.assertEqual(
            [calls[index][1] for index in pushes],
            [
                f"{FOLDERS}/{nonce}/{key}"
                for key in (
                    "preload_original",
                    "preload_expected",
                    "hook",
                    "sh",
                    "read",
                )
            ]
            + [launch["worker"]],
        )
        self.assertTrue(execs[0] < min(pushes) and max(pushes) < execs[1])
        reads_after = [str(call[1]) for call in calls[execs[1] + 1 : execs[2]]]
        done = f"{FOLDERS}/{nonce}/done"
        self.assertEqual(reads_after[0], done)
        self.assertEqual(
            sorted(reads_after[1:]),
            sorted(
                [
                    *inst6400.COMPANION_DESTS.values(),
                    "/etc/ld.so.preload",
                    "/setting/disable_sd_boot",
                ]
            ),
        )
        before_launch = [call for call in calls[: execs[0]]]
        self.assertIn(
            ("read", "/etc/ld.so.preload", inst6400.SMALL_READ_LIMIT), before_launch
        )
        root = self.camera.root
        files = setting_files(root)
        for remote, data in self.companion_bytes().items():
            self.assertEqual(files[Path(remote).name], data)
        self.assertIn("disable_sd_boot", files)
        self.assertEqual(
            (root / "etc/ld.so.preload").read_bytes(),
            LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
        )
        self.assertEqual(
            (root / "etc/ld.so.preload.stock_bak").read_bytes(), LAUNCHER_LINE + b"\n"
        )
        self.assertEqual(
            json.loads(out[out.index("\n{") :])["status"], "installed_inert"
        )

    def test_plain_install_removes_the_marker_after_the_preload(self) -> None:
        receipt = self.take_backup()
        rc, _, err = self.run_main(self.install_argv(receipt, "--yes"))
        self.assertEqual(rc, 0, err)
        self.assertNotIn("disable_sd_boot", setting_files(self.camera.root))
        self.assertEqual(
            (self.camera.root / "etc/ld.so.preload").read_bytes(),
            LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
        )

    def test_a_reinstall_over_its_own_entry_keeps_one_entry_and_the_blank_line(
        self,
    ) -> None:
        receipt = self.take_backup()
        (self.camera.root / "etc/ld.so.preload").write_bytes(
            LAUNCHER_LINE + b"\n\n" + OUR_LINE + b"\n"
        )
        self.camera.cam(inst6400.PRELOAD_ENTRY).write_bytes(b"installed")
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, 0, err)
        self.assertEqual(
            (self.camera.root / "etc/ld.so.preload").read_bytes(),
            LAUNCHER_LINE + b"\n\n" + OUR_LINE + b"\n",
        )

    def test_worker_only_replaces_the_script_alone(self) -> None:
        receipt = self.take_backup()
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, 0, err)
        root = self.camera.root
        script = root / "setting/mlv2_sd_boot.sh"
        script.write_bytes(b"#!/bin/sh\n# an earlier worker\n")
        before = {**setting_files(root), **self.etc_files()}
        self.camera.calls.clear()
        rc, out, err = self.run_main(
            self.install_argv(receipt, "--inert", "--worker-only", "--yes")
        )
        self.assertEqual(rc, 0, err)
        self.assertIn('"worker_installed_inert"', out)
        after = {**setting_files(root), **self.etc_files()}
        changed = {
            name for name in before | after if before.get(name) != after.get(name)
        }
        self.assertEqual(len(changed), 1, changed)
        self.assertEqual(
            script.read_bytes(),
            (self.build / "companion/mlv2_sd_boot.sh").read_bytes(),
        )
        pushed = {str(call[1]).rsplit("/", 1)[1] for call in self.camera.ops("push")}
        self.assertEqual(
            pushed, {"sh", "worker.sh", "preload_original", "preload_expected"}
        )

    def test_worker_only_that_cannot_copy_exits_3_with_the_reason(self) -> None:
        receipt = self.take_backup()
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, 0, err)

        def full(worker: str, nonce: str) -> None:
            path = self.camera.cam(worker)
            text = path.read_text(encoding="ascii")
            self.assertEqual(text.count('run_bb cp -f "$STAGE_DIR/sh"'), 1)
            path.write_text(
                text.replace('run_bb cp -f "$STAGE_DIR/sh"', "false"), encoding="ascii"
            )
            self.camera.run_worker(worker, nonce)

        self.camera.on_launch = full
        before = {**setting_files(self.camera.root), **self.etc_files()}
        rc, _, err = self.run_main(
            self.install_argv(receipt, "--inert", "--worker-only", "--yes")
        )
        self.assertEqual(rc, inst6400.RC_FAILED, err)
        self.assertIn("the worker stopped and reported cp_failed", err)
        self.assertIn("do not use --mode uninstall", err)
        self.assertEqual(
            {**setting_files(self.camera.root), **self.etc_files()}, before
        )

    def etc_files(self) -> dict[str, bytes]:
        etc = self.camera.root / "etc"
        return {f"etc/{path.name}": path.read_bytes() for path in etc.iterdir()}

    def test_worker_only_is_refused_for_another_preload_or_a_plain_install(
        self,
    ) -> None:
        receipt = self.take_backup()
        for preload in (
            LAUNCHER_LINE + b"\n",
            LAUNCHER_LINE + b"\n" + OUR_LINE,
            OUR_LINE + b"\n" + LAUNCHER_LINE + b"\n",
        ):
            with self.subTest(preload=preload):
                (self.camera.root / "etc/ld.so.preload").write_bytes(preload)
                self.camera.calls.clear()
                rc, _, err = self.run_main(
                    self.install_argv(receipt, "--inert", "--worker-only", "--yes")
                )
                self.assertEqual(rc, inst6400.RC_REFUSED, err)
                self.assertIn("--worker-only never changes it", err)
                self.assertEqual(self.camera.ops("exec"), [])
        self.camera.calls.clear()
        rc, _, err = self.run_main(self.install_argv(receipt, "--worker-only", "--yes"))
        self.assertEqual((rc, self.camera.calls), (inst6400.RC_REFUSED, []), err)

    def test_install_without_or_with_a_mismatched_receipt_is_refused_before_any_transport_call(
        self,
    ) -> None:
        receipt = self.take_backup()
        good = json.loads(receipt.read_text(encoding="utf-8"))

        def variant(name: str, change: Callable[[dict[str, Any]], None]) -> Path:
            data: dict[str, Any] = json.loads(json.dumps(good))
            change(data)
            path = receipt.parent / f"{name}.json"
            path.write_text(json.dumps(data), encoding="utf-8")
            return path

        def set_read(
            index: int, key: str, value: object
        ) -> Callable[[dict[str, Any]], None]:
            return lambda data: data["reads"][index].__setitem__(key, value)

        cases: dict[str, Path | None] = {
            "absent": None,
            "missing-file": receipt.parent / "nope.json",
            "failed": variant(
                "failed", lambda data: data.__setitem__("status", "backup_failed")
            ),
            "other-firmware": variant(
                "fw",
                lambda data: data["camera"].__setitem__(
                    "firmware", "38111_03.2019052701"
                ),
            ),
            "other-size": variant(
                "size", lambda data: data.__setitem__("partition_bytes", 12_582_913)
            ),
            "hashes-differ": variant("hashes", set_read(1, "sha256", "0" * 64)),
            "one-read": variant(
                "one", lambda data: data.__setitem__("reads", data["reads"][:1])
            ),
            "image-elsewhere": variant(
                "where", set_read(0, "file", "../etc-backup/etc-backup-read1.img")
            ),
        }
        not_json = receipt.parent / "not-json.json"
        not_json.write_text("{", encoding="utf-8")
        cases["not-json"] = not_json
        for name, path in cases.items():
            with self.subTest(name):
                rc, _, err = self.run_main(self.install_argv(path, "--yes"))
                self.assertEqual(rc, 2, err)
                self.assertEqual(self.camera.calls, [])
        image = receipt.parent / "etc-backup-read2.img"
        image.write_bytes(ETC_IMAGE[:-1] + b"\x00")
        rc, _, err = self.run_main(self.install_argv(receipt, "--yes"))
        self.assertEqual(rc, 2)
        self.assertIn("no longer matches", err)
        self.assertEqual(self.camera.calls, [])

    def test_a_receipt_of_another_camera_is_refused_before_any_change(self) -> None:
        receipt = self.take_backup()
        before = setting_files(self.camera.root)
        self.camera.info_text = INFO_TEXT.format(pid=1234).replace(
            "protocol=2", "protocol=3"
        )
        rc, _, err = self.run_main(self.install_argv(receipt, "--yes"))
        self.assertEqual(rc, 2)
        self.assertIn("identity", err)
        self.assertEqual(self.camera.ops("exec"), [])
        self.assertEqual(self.camera.ops("push"), [])
        self.assertEqual(setting_files(self.camera.root), before)

    def test_a_build_that_cannot_work_over_the_debugger_is_refused_before_any_call(
        self,
    ) -> None:
        receipt = self.take_backup()
        cases: tuple[tuple[str, dict[str, Any], bytes, str], ...] = (
            ("standalone form", {"joint": True}, b"/usr/bin/im.elf\0", "im.elf"),
            ("no WiFiSync", {}, JOINT_HOOK_PATHS, "WiFiSync.mod"),
            (
                "extra member",
                {"joint": True, "include_arrivederci": True},
                b"",
                "Arrivederci.mod",
            ),
            # The static guard's size: the package fits the card, not /tmp_bt.
            (
                "overfills /tmp_bt",
                {"joint": True, "guard": b"G" * 620_732},
                b"",
                "1048576",
            ),
        )
        for index, (label, options, hook_tail, reason) in enumerate(cases):
            with self.subTest(label):
                build = self.tmp / f"build-{index}"
                _make_fw200_sd_build(build, **options)
                hook = build / "companion" / inst6400.HOOK_NAME
                hook.write_bytes(hook.read_bytes() + hook_tail)
                # The check belongs to the debugger transport; the other modes still take it.
                inst6400.validate_sd_build(build, allow_arrivederci=True)
                self.build = build
                rc, _, err = self.run_main(
                    self.install_argv(
                        receipt, "--inert", "--yes", "--allow-arrivederci"
                    )
                )
                self.assertEqual(rc, inst6400.RC_REFUSED)
                self.assertIn(reason, err)
                self.assertEqual(self.camera.calls, [])

    def test_a_missing_debugger_entry_or_unexpected_preload_is_refused_before_any_change(
        self,
    ) -> None:
        receipt = self.take_backup()
        cases: dict[str, bytes | None] = {
            "no-preload": None,
            "empty": b"",
            "only-ours": OUR_LINE + b"\n",
            "another-library": LAUNCHER_LINE + b"\n/setting/other_lib.so\n",
            "crlf": LAUNCHER_LINE + b"\r\n",
            "padded": b" " + LAUNCHER_LINE + b"\n",
        }
        preload = self.camera.root / "etc/ld.so.preload"
        for name, content in cases.items():
            with self.subTest(name):
                self.camera.calls.clear()
                preload.unlink(missing_ok=True)
                if content is not None:
                    preload.write_bytes(content)
                rc, _, err = self.run_main(self.install_argv(receipt, "--yes"))
                self.assertEqual(rc, 2, err)
                self.assertIn("/etc/ld.so.preload", err)
                self.assertEqual(self.camera.ops("exec"), [])
                self.assertEqual(self.camera.ops("push"), [])
                self.assertEqual(
                    preload.read_bytes() if preload.exists() else None, content
                )

    def test_a_readback_hash_mismatch_fails_and_names_the_file(self) -> None:
        receipt = self.take_backup()

        def corrupt(worker: str, nonce: str) -> None:
            self.camera.run_worker(worker, nonce)
            (self.camera.root / "setting/mlv2_card_read.elf").write_bytes(
                b"\x7fELFWRONG"
            )

        self.camera.on_launch = corrupt
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, inst6400.RC_FAILED)
        self.assertIn("read-back mismatch", err)
        self.assertIn("/setting/mlv2_card_read.elf", err)

    def test_a_missing_done_file_and_a_transport_failure_are_different_errors_both_unknown_state(
        self,
    ) -> None:
        receipt = self.take_backup()
        self.camera.on_launch = lambda worker, nonce: (
            None
        )  # the worker never writes its done file
        rc, _, missing_err = self.run_main(
            self.install_argv(receipt, "--inert", "--yes")
        )
        self.assertEqual(rc, inst6400.RC_UNKNOWN)
        self.assertIn("did not appear", missing_err)
        done_reads = [
            call for call in self.camera.ops("read") if str(call[1]).endswith("/done")
        ]
        self.assertGreater(len(done_reads), 1)
        self.assertGreaterEqual(self.clock.now, inst6400.DONE_POLL_TIMEOUT_S)

        self.camera.calls.clear()

        def usb_drops(worker: str, nonce: str) -> None:
            self.camera.run_worker(worker, nonce)
            self.camera.read_faults[f"{FOLDERS}/{nonce}/done"] = (
                inst6400.TransportError("USB gone")
            )

        self.camera.on_launch = usb_drops
        rc, _, transport_err = self.run_main(
            self.install_argv(receipt, "--inert", "--yes")
        )
        self.assertEqual(rc, inst6400.RC_UNKNOWN)
        self.assertIn("transport failure", transport_err)
        self.assertNotIn("did not appear", transport_err)
        self.assertNotIn("transport failure", missing_err)
        for err in (missing_err, transport_err):
            self.assertIn("UNKNOWN", err)
            self.assertIn("do not reboot", err)
            self.assertIn("/setting/disable_sd_boot:", err)  # the state was read back

    def test_a_stale_or_wrong_nonce_receipt_is_rejected(self) -> None:
        receipt = self.take_backup()
        other = "f" * 32
        receipts = {
            "other-nonce": lambda nonce: (
                f"__A6400_SDBOOT_DONE__:{other}:INSTALLED_INERT\n"
            ),
            "other-mode": lambda nonce: f"__A6400_SDBOOT_DONE__:{nonce}:INSTALLED\n",
            "trailing-text": lambda nonce: (
                f"__A6400_SDBOOT_DONE__:{nonce}:INSTALLED_INERT\nmore\n"
            ),
            "other-nonce-failure": lambda nonce: f"__A6400_SDBOOT_FAIL__:{other}:x\n",
        }
        for name, text in receipts.items():
            with self.subTest(name):

                def stale(
                    worker: str, nonce: str, text: Callable[[str], str] = text
                ) -> None:
                    done = self.camera.cam(f"{FOLDERS}/{nonce}/done")
                    done.write_text(text(nonce), encoding="ascii")

                self.camera.on_launch = stale
                rc, _, err = self.run_main(
                    self.install_argv(receipt, "--inert", "--yes")
                )
                self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
                self.assertIn("not this run's receipt", err)

    def test_a_worker_failure_receipt_is_a_known_failure_with_the_state_read_back(
        self,
    ) -> None:
        receipt = self.take_backup()

        def worker_fails(worker: str, nonce: str) -> None:
            done = self.camera.cam(f"{FOLDERS}/{nonce}/done")
            done.write_text(
                f"__A6400_SDBOOT_FAIL__:{nonce}:stage_hook_sha\n", encoding="ascii"
            )

        self.camera.on_launch = worker_fails
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, inst6400.RC_FAILED)
        self.assertIn("stage_hook_sha", err)
        self.assertIn("/etc/ld.so.preload:", err)

    def test_uninstall_leaves_the_debugger_line_alone_and_keeps_backups_strikes_and_log(
        self,
    ) -> None:
        root = self.camera.root
        for remote, data in self.companion_bytes().items():
            self.camera.cam(remote).write_bytes(data)
        installed = LAUNCHER_LINE + b"\n\n" + OUR_LINE + b"\n\n"
        (root / "etc/ld.so.preload").write_bytes(installed)
        (root / "etc/ld.so.preload.stock_bak").write_bytes(LAUNCHER_LINE + b"\n")
        (root / "setting/mlv2_sd_strikes").write_bytes(b"1\n")
        (root / "setting/mlv2_sd_boot.log").write_bytes(b"boot 1 MLV2_SD_INSTALLED\n")
        rc, _, err = self.run_main(["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"])
        self.assertEqual(rc, 0, err)
        self.assertEqual(
            (root / "etc/ld.so.preload").read_bytes(), LAUNCHER_LINE + b"\n"
        )
        self.assertEqual(
            (root / "etc/ld.so.preload.stock_bak").read_bytes(), LAUNCHER_LINE + b"\n"
        )
        files = setting_files(root)
        self.assertEqual(files["mlv2_sd_strikes"], b"1\n")
        self.assertEqual(files["mlv2_sd_boot.log"], b"boot 1 MLV2_SD_INSTALLED\n")
        for name in (
            "mlv2_sd_boot_hook.so",
            "mlv2_sd_boot.sh",
            "mlv2_card_read.elf",
            "disable_sd_boot",
        ):
            self.assertNotIn(name, files)
        self.assertIn("usb_debug_launcher.so", files)
        self.assertEqual(len(self.camera.ops("exec")), 3)
        self.assertEqual(len(self.camera.ops("push")), 3)

    def test_uninstall_is_refused_unless_the_preload_starts_the_debugger(self) -> None:
        preload = self.camera.root / "etc/ld.so.preload"
        for name, content in {
            "missing": None,
            "empty": b"",
            "only-ours": OUR_LINE + b"\n",
            "crlf": LAUNCHER_LINE + b"\r\n" + OUR_LINE + b"\n",
        }.items():
            with self.subTest(name):
                self.camera.calls.clear()
                preload.unlink(missing_ok=True)
                if content is not None:
                    preload.write_bytes(content)
                rc, out, err = self.run_main(
                    ["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"]
                )
                self.assertEqual(rc, inst6400.RC_REFUSED)
                self.assertIn("/etc/ld.so.preload", err)
                self.assertNotIn('"uninstalled"', out)
                self.assertEqual(self.camera.ops("exec"), [])
                self.assertEqual(
                    preload.read_bytes() if preload.exists() else None, content
                )

    def test_a_preload_that_changed_after_the_pc_read_it_is_left_alone(self) -> None:
        receipt = self.take_backup()
        preload = self.camera.root / "etc/ld.so.preload"
        changed = LAUNCHER_LINE + b"\n/setting/someone_else.so\n"
        self.camera.cam(inst6400.PRELOAD_ENTRY).write_bytes(b"installed")

        def change_first(worker: str, nonce: str) -> None:
            preload.write_bytes(changed)
            self.camera.run_worker(worker, nonce)

        self.camera.on_launch = change_first
        for mode, argv in (
            ("install", self.install_argv(receipt, "--yes")),
            ("uninstall", ["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"]),
        ):
            with self.subTest(mode):
                preload.write_bytes(LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n")
                before = setting_files(self.camera.root)
                rc, _, err = self.run_main(argv)
                self.assertEqual(rc, inst6400.RC_FAILED)
                self.assertIn("preload_is_not_the_original", err)
                self.assertEqual(preload.read_bytes(), changed)
                self.assertEqual(setting_files(self.camera.root), before)

    def test_uninstall_on_another_firmware_is_refused_before_anything_is_sent(
        self,
    ) -> None:
        argv = ["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"]
        version = self.camera.root / "version.txt"
        for label, text in (
            ("other firmware", b"30100_06.2021081003\n"),
            ("none", None),
        ):
            with self.subTest(label):
                version.unlink()
                if text is not None:
                    version.write_bytes(text)
                self.camera.calls.clear()
                rc, _, err = self.run_main(argv)
                self.assertEqual(rc, inst6400.RC_REFUSED)
                self.assertIn("version.txt", err)
                self.assertIn("nothing was changed on the camera", err)
                self.assertEqual(self.camera.ops("exec"), [])
                self.assertEqual(self.camera.ops("push"), [])
                version.write_bytes(b"restored for the next case\n")


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class ExitCodeTests(DebuggerTestCase):
    """Once a worker was launched, exit 3 means that every file was read back; anything less is exit 4."""

    def setUp(self) -> None:
        super().setUp()
        self.receipt = self.take_backup()
        self.out = self.artifacts("exit-code-run")

    def install(self) -> tuple[int, str, str]:
        return self.run_main(
            self.install_argv(
                self.receipt, "--inert", "--yes", "--output-dir", str(self.out)
            )
        )

    def worker_fails(self, worker: str, nonce: str) -> None:
        self.camera.cam(f"{FOLDERS}/{nonce}/done").write_text(
            f"__A6400_SDBOOT_FAIL__:{nonce}:stage_hook_sha\n", encoding="ascii"
        )

    def assert_unknown(self, rc: int, err: str) -> None:
        self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
        self.assertIn("UNKNOWN", err)
        self.assertIn("do not reboot", err)

    def test_a_worker_failure_with_an_unreadable_readback_is_unknown(self) -> None:
        self.camera.on_launch = self.worker_fails
        for fault in (
            inst6400.TransportError("USB gone"),
            OSError(28, "No space left on device"),
        ):
            with self.subTest(fault=fault):
                self.out = self.artifacts(f"unreadable-{type(fault).__name__}")
                self.camera.read_faults = {"/etc/ld.so.preload.stock_bak": fault}
                rc, _, err = self.install()
                self.assert_unknown(rc, err)
                self.assertIn("stage_hook_sha", err)
                record = json.loads(
                    (self.out / "run-receipt.json").read_text(encoding="utf-8")
                )
                self.assertEqual(record["outcome"], "unknown")

    def test_an_interrupted_readback_after_a_worker_failure_is_unknown(self) -> None:
        self.camera.on_launch = self.worker_fails
        self.camera.read_faults = {
            "/setting/disable_sd_boot": cast("Any", KeyboardInterrupt("SIGINT"))
        }
        rc, _, err = self.install()
        self.assert_unknown(rc, err)
        self.assertIn("read-back interrupted", err)

    def test_a_local_error_after_the_launch_is_unknown(self) -> None:
        full = OSError(28, "No space left on device")

        def local_disk_full(worker: str, nonce: str) -> None:
            self.camera.run_worker(worker, nonce)
            self.camera.read_faults = {at.format(nonce=nonce): full}

        self.camera.on_launch = local_disk_full
        for at in (
            FOLDERS + "/{nonce}/done",  # while polling
            "/setting/mlv2_sd_boot.sh",  # in the read-back after the success receipt
        ):
            with self.subTest(at):
                self.out = self.artifacts(f"full-{at.count('done')}")
                self.camera.read_faults = {}
                rc, _, err = self.install()
                self.assert_unknown(rc, err)
                self.assertIn("No space left", err)

    def test_a_local_error_before_the_launch_is_a_known_state(self) -> None:
        full = OSError(28, "No space left on device")
        with mock.patch.object(self.camera, "push", side_effect=full):
            rc, _, err = self.install()
        self.assertEqual(rc, inst6400.RC_FAILED)
        self.assertIn("no worker was launched", err)
        self.assertNotIn("--mode uninstall", err)
        self.out = self.artifacts("before-the-stage")
        self.camera.read_faults = {"/etc/ld.so.preload": full}
        rc, _, err = self.install()
        self.assertEqual(rc, inst6400.RC_REFUSED)
        self.assertIn("nothing was changed on the camera", err)

    def test_the_warning_and_exit_code_survive_a_record_that_cannot_be_saved(
        self,
    ) -> None:
        def block_record() -> None:
            (self.out / "run-receipt.json").mkdir()

        def unknown(worker: str, nonce: str) -> None:
            block_record()  # and the worker never writes its receipt

        def failed(worker: str, nonce: str) -> None:
            block_record()
            self.worker_fails(worker, nonce)

        def succeeded(worker: str, nonce: str) -> None:
            block_record()
            self.camera.run_worker(worker, nonce)

        for name, on_launch, expected in (
            ("unknown", unknown, inst6400.RC_UNKNOWN),
            ("failed", failed, inst6400.RC_FAILED),
            ("succeeded", succeeded, 0),
        ):
            with self.subTest(name):
                self.out = self.artifacts(f"unsaved-{name}")
                self.camera.on_launch = on_launch
                rc, out, err = self.install()
                self.assertEqual(rc, expected, err)
                self.assertIn("could not be saved", err)
                self.assertEqual("do not reboot" in err, name == "unknown")
                self.assertEqual('"installed_inert"' in out, name == "succeeded")

    def test_the_report_says_when_the_preload_no_longer_starts_the_debugger(
        self,
    ) -> None:
        def lose_the_line(worker: str, nonce: str) -> None:
            self.worker_fails(worker, nonce)
            (self.camera.root / "etc/ld.so.preload").write_bytes(b"")

        self.camera.on_launch = lose_the_line
        rc, _, err = self.install()
        self.assertEqual(rc, inst6400.RC_FAILED)
        self.assertIn("DOES NOT START THE USB DEBUGGER", err)
        self.assertIn("repair-preload", err)


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class RepairTestCase(DebuggerTestCase):
    """A camera with a live preload to damage, and the saved original that ``repair-preload`` puts back."""

    ORIGINAL = LAUNCHER_LINE + b"\n\n"

    def setUp(self) -> None:
        super().setUp()
        self.preload = self.camera.root / "etc/ld.so.preload"
        self.copy = self.tmp / "saved_preload"
        self.copy.write_bytes(self.ORIGINAL)

    def repair(
        self, *extra: str, sha256: str | None = None, yes: bool = True
    ) -> tuple[int, str, str]:
        return self.run_main(
            [
                "--mode",
                "repair-preload",
                *OWNER,
                *DEBUGGER,
                "--preload-copy",
                str(self.copy),
                "--preload-sha256",
                sha256 or hashlib.sha256(self.copy.read_bytes()).hexdigest(),
                *extra,
                *(["--yes"] if yes else []),
            ]
        )

    def set_preload(self, content: bytes | None) -> None:
        self.preload.unlink(missing_ok=True)
        if content is not None:
            self.preload.write_bytes(content)

    def record(self) -> dict[str, Any]:
        """The newest run's record."""
        paths = self.project.glob("artifacts/a6400-sd-boot-debugger/*/run-receipt.json")
        newest = max(paths, key=lambda path: path.stat().st_mtime_ns)
        return cast("dict[str, Any]", json.loads(newest.read_text(encoding="utf-8")))

    @contextlib.contextmanager
    def reply_changed(
        self, step: str, change: Callable[[inst6400.ExecResult, str], object]
    ) -> Any:
        """Pass the reply of one step, and its nonce, through ``change``."""
        real = self.camera.exec
        pattern = {"stage": STAGE_RE, "launch": LAUNCH_RE, "close": CLOSE_RE}[step]

        def changed(command: str) -> object:
            answer = real(command)
            found = pattern.fullmatch(command)
            return change(answer, found["nonce"]) if found else answer

        with mock.patch.object(self.camera, "exec", changed):
            yield


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class RepairPreloadTests(RepairTestCase):
    """The saved original preload goes back over a damaged one, and nothing else changes."""

    def other_files(self) -> dict[str, bytes]:
        return {
            str(path): path.read_bytes()
            for sub in ("setting", "etc")
            for path in (self.camera.root / sub).iterdir()
            if path != self.preload
        }

    def test_every_damaged_preload_becomes_the_saved_original(self) -> None:
        # Even a camera that lost the files the install looks for can be repaired.
        (self.camera.root / "setting/Backup.bin").unlink()
        (self.camera.root / "etc/toprc").unlink()
        others = self.other_files()
        for name, content in {
            "missing": None,
            "empty": b"",
            "only-ours": OUR_LINE + b"\n",
            "garbage": b"\0\xff" * 600,
            "installed": LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
            "already right": self.ORIGINAL,
        }.items():
            with self.subTest(name):
                self.set_preload(content)
                rc, out, err = self.repair()
                self.assertEqual(rc, 0, err)
                self.assertEqual(self.preload.read_bytes(), self.ORIGINAL)
                self.assertEqual(self.other_files(), others)
                result = json.loads(out[out.index('{\n  "status"') :])
                self.assertEqual(result["status"], "preload_repaired")
                self.assertEqual(result["changed"], content != self.ORIGINAL)

    def test_a_live_file_that_changed_or_appeared_is_left_alone(self) -> None:
        for before, changed in ((None, b"new\n"), (b"", b"new\n"), (b"x\n", None)):
            with self.subTest(before=before):
                self.set_preload(before)

                def change_first(
                    worker: str, nonce: str, content: bytes | None = changed
                ) -> None:
                    self.set_preload(content)
                    self.camera.run_worker(worker, nonce)

                self.camera.on_launch = change_first
                rc, _, err = self.repair()
                self.assertEqual(rc, inst6400.RC_FAILED)
                self.assertIn("preload_is_not_the_original", err)
                self.assertEqual(
                    self.preload.read_bytes() if self.preload.exists() else None,
                    changed,
                )

    def test_an_unusable_copy_is_refused_before_any_call(self) -> None:
        self.set_preload(b"")
        right = hashlib.sha256(self.ORIGINAL).hexdigest()
        self.assertEqual(self.repair(sha256="0" * 64)[0], inst6400.RC_REFUSED)
        for content in (
            b"",
            OUR_LINE + b"\n",
            LAUNCHER_LINE + b"\r\n",
            LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
            LAUNCHER_LINE + b"\n/setting/other_lib.so\n",
        ):
            with self.subTest(content):
                self.copy.write_bytes(content)
                self.assertEqual(self.repair()[0], inst6400.RC_REFUSED)
        self.copy.unlink()
        self.assertEqual(self.repair(sha256=right)[0], inst6400.RC_REFUSED)
        argv = ["--mode", "repair-preload", *OWNER, *DEBUGGER, "--yes"]
        self.assertEqual(self.run_main(argv)[0], inst6400.RC_REFUSED)
        self.assertEqual(self.camera.calls, [])
        self.assertEqual(self.preload.read_bytes(), b"")

    def test_the_copy_an_install_saved_repairs_the_camera(self) -> None:
        self.set_preload(self.ORIGINAL)
        rc, out, err = self.run_main(
            self.install_argv(self.take_backup(), "--inert", "--yes")
        )
        self.assertEqual(rc, 0, err)
        saved = re.search(
            r"^original \S+ saved as (\S+) \(\d+ bytes, sha256 ([0-9a-f]{64})\)$",
            out,
            re.MULTILINE,
        )
        assert saved is not None
        self.copy = Path(saved.group(1))
        self.set_preload(b"")
        rc, _, err = self.run_main(["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"])
        self.assertEqual(rc, inst6400.RC_REFUSED)
        self.assertIn("repair-preload", err)
        rc, _, err = self.repair(sha256=saved.group(2))
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.preload.read_bytes(), self.ORIGINAL)
        rc, _, err = self.run_main(["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"])
        self.assertEqual(rc, 0, err)
        self.assertEqual(self.preload.read_bytes(), LAUNCHER_LINE + b"\n")

    def test_the_repair_needs_yes(self) -> None:
        self.set_preload(b"")
        rc, out, err = self.repair(yes=False)
        self.assertEqual(rc, inst6400.RC_REFUSED)
        self.assertIn("plan only", err)
        self.assertIn("PLAN repair-preload", out)
        self.assertEqual(self.camera.calls, [])


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class LoaderWarningTests(RepairTestCase):
    """A damaged preload makes the camera's loader warn into every reply; the repair must run through that."""

    DAMAGED: ClassVar[dict[str, tuple[bytes, int]]] = {
        "cut in the middle": (b"/setting/usb_debug_lau", 1),
        "random bytes": (rehearsal.RANDOM_PRELOAD, 2),
        "two broken lines": (b"/setting/usb_debug_lau\n/setting/mlv2_sd_bo\n", 2),
        # Each of the stage exec's programs warns too; with theirs in the reply, the tag would be cut off.
        "a long name": (b"/" + b"x" * 3800, 1),
    }

    def damage(self, name: str) -> list[str]:
        """Damage the preload; the warnings come before every answer until the worker has repaired it."""
        data, count = self.DAMAGED[name]
        self.set_preload(data)
        lines = self.camera.loader_warnings().decode("utf-8", "replace").split("\n")
        self.assertEqual(len(lines) - 1, count)
        self.camera.calls.clear()
        return lines[:-1]

    def test_the_repair_runs_through_the_warnings_and_records_them(self) -> None:
        for name in self.DAMAGED:
            with self.subTest(name):
                lines = self.damage(name)
                rc, _, err = self.repair()
                self.assertEqual(rc, 0, err)
                self.assertEqual(self.preload.read_bytes(), self.ORIGINAL)
                self.assertEqual(len(self.camera.ops("push")), 3)
                # The stage's and the launch's; the closing exec starts over the repaired preload.
                self.assertEqual(self.record()["loader_warnings"], lines * 2)
                shown = [f"camera loader: {line!r}" for line in lines * 2]
                self.assertEqual(
                    [x for x in err.split("\n") if x.startswith("camera loader")], shown
                )

    def test_an_install_over_a_library_that_does_not_load_is_refused(self) -> None:
        receipt = self.take_backup()
        self.set_preload(LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n")  # and no hook file
        before = setting_files(self.camera.root)
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, inst6400.RC_REFUSED, err)
        self.assertIn("run --mode uninstall first", err)
        self.assertIn("No worker was launched", err)
        self.assertEqual(self.camera.ops("push"), [])
        self.assertEqual(len(self.camera.ops("exec")), 1)
        self.assertEqual(setting_files(self.camera.root), before)
        # The uninstall it names runs through the same warning, and the install then works.
        rc, _, err = self.run_main(["--mode", "uninstall", *OWNER, *DEBUGGER, "--yes"])
        self.assertEqual(rc, 0, err)
        self.assertEqual(len(self.record()["loader_warnings"]), 2)
        rc, _, err = self.run_main(self.install_argv(receipt, "--inert", "--yes"))
        self.assertEqual(rc, 0, err)

    def test_any_other_reply_behind_warnings_is_refused(self) -> None:
        def result(
            answer: inst6400.ExecResult, before: str = "", after: str = "", **kw: Any
        ) -> inst6400.ExecResult:
            at = answer.output.index("__A6400")
            text = answer.output[:at] + before + answer.output[at:] + after
            values = {"status": answer.status, "output": text, **kw}
            return inst6400.ExecResult(**values)

        warning = "ERROR: ld.so: object '{}' from {} cannot be preloaded: ignored.\n"
        changes: dict[str, Callable[[inst6400.ExecResult, str], object]] = {
            "an unexpected line": lambda a, n: result(a, "Segmentation fault\n"),
            "a blank line": lambda a, n: result(a, "\n"),
            "two names in one warning": lambda a, n: result(
                a, warning.format("a b", "/etc/ld.so.preload")
            ),
            "a warning about another file": lambda a, n: result(
                a, warning.format("a", "LD_PRELOAD")
            ),
            "a warning without its newline": lambda a, n: result(
                a, warning.format("a", "/etc/ld.so.preload")[:-1]
            ),
            "a line after the tag": lambda a, n: result(a, after="more\n"),
            "another run's nonce": lambda a, n: result(
                a, output=a.output.replace(n, "0" * 32)
            ),
            "truncated": lambda a, n: result(a, truncated=True),
            "a failed status": lambda a, n: result(a, status=1),
        }
        for step in ("stage", "launch", "close"):
            for what, change in changes.items():
                with self.subTest(step=step, reply=what):
                    self.damage("random bytes")
                    with self.reply_changed(step, change):
                        rc, out, err = self.repair()
                    self.assertNotIn("preload_repaired", out)
                    if step == "stage":
                        self.assertEqual(rc, inst6400.RC_FAILED, err)
                        self.assertEqual(self.camera.ops("push"), [])
                    else:
                        self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
                    # Nothing that came back is lost: the warnings are in the record, the rest in the error.
                    self.assertGreaterEqual(len(self.record()["loader_warnings"]), 2)
                    if what == "truncated":
                        self.assertIn("Output truncated", err)

    def test_warnings_that_fill_the_reply_fail_at_the_stage(self) -> None:
        self.set_preload(b"/" + b"x" * 4000)
        rc, _, err = self.repair()
        self.assertEqual(rc, inst6400.RC_FAILED)
        self.assertIn("Output truncated", err)
        self.assertEqual(self.camera.ops("push"), [])

    def test_a_refusal_behind_warnings_is_still_that_refusal(self) -> None:
        mounts = self.camera.cam("/mounts")
        table = mounts.read_bytes()
        self.damage("random bytes")
        mounts.write_bytes(b"")
        rc, _, err = self.repair()
        self.assertEqual(rc, inst6400.RC_REFUSED)
        self.assertIn("is not mounted", err)
        mounts.write_bytes(table)
        with self.lock_held():
            rc, _, err = self.repair()
        self.assertEqual(rc, inst6400.RC_REFUSED)
        self.assertIn("still holds the installer lock", err)
        self.assertEqual(self.camera.ops("push"), [])

        # Only a whole refusal counts: not a cut one, and not one behind a line that is no warning.
        for change in (
            lambda a, n: inst6400.ExecResult(a.status, a.output, True),
            lambda a, n: inst6400.ExecResult(a.status, "odd\n" + a.output),
        ):
            with self.lock_held(), self.reply_changed("stage", change):
                rc, _, err = self.repair()
            self.assertEqual(rc, inst6400.RC_FAILED, err)

    @contextlib.contextmanager
    def lock_held(self) -> Any:
        with open(self.camera.cam(inst6400.LOCK_PATH), "ab") as handle:
            subprocess.run(["flock", "-n", "0"], stdin=handle, check=True)
            yield

    def test_a_held_lock_at_the_close_is_tried_again(self) -> None:
        self.damage("two broken lines")
        tries: list[str] = []

        def held_once(answer: inst6400.ExecResult, nonce: str) -> inst6400.ExecResult:
            tries.append(nonce)
            if len(tries) > 1:
                return answer
            # The run is closed by now on this fake; put it back, as a refused exec would have left it.
            self.camera.cam(RUN).write_text(f"used {nonce}\n", encoding="ascii")
            return inst6400.ExecResult(1, "__A6400_SDBOOT_LOCKED__\n")

        with self.reply_changed("close", held_once):
            rc, _, err = self.repair()
        self.assertEqual(rc, 0, err)
        self.assertEqual(len(tries), 2)

    def test_a_windows_prefix_hands_over_any_name_unchanged(self) -> None:
        """A Windows Python prints CRLF, and to a pipe in an ANSI code page unless it is told otherwise."""
        self.set_preload(rehearsal.RANDOM_PRELOAD)
        payload = self.camera.loader_warnings() + b"__TAG__\n"
        program = self.tmp / "pwsh.exe"
        program.write_text(
            f"#!{sys.executable}\n"
            "import os, sys\n"
            "shared = 'PYTHONIOENCODING' in os.environ['WSLENV'].split(':')\n"
            "encoding = os.environ['PYTHONIOENCODING'] if shared else 'cp1252'\n"
            "sys.stdout.reconfigure(encoding=encoding, errors='strict', newline='\\r\\n')\n"
            f"print({payload!r}.decode(errors='replace'), end='')\n"
            "if sys.argv[2] == 'cut': print('\\n[Output truncated]')\n",
            encoding="utf-8",
        )
        program.chmod(0o755)
        want = payload.decode("utf-8", "replace")
        for shared in (None, "OTHER/p"):
            with mock.patch.dict(os.environ):
                os.environ.pop("WSLENV", None)
                if shared:
                    os.environ["WSLENV"] = shared
                transport = PrefixTransport([str(program)])
                self.assertEqual(
                    transport.exec("whole"), inst6400.ExecResult(0, want, False)
                )
                self.assertEqual(
                    transport.exec("cut"), inst6400.ExecResult(0, want, True)
                )


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class DebuggerReadyTests(RepairTestCase):
    """Exit 0 is leave to restart the camera, so no mode gives it while the debugger could not start again."""

    MODES = ("install", "repair-preload", "uninstall")
    CAUSES = (
        "no launcher",
        "another launcher",
        "no daemon",
        "another daemon",
        "a daemon that is not executable",
        "/setting/disable_usb_debug",
        "/setting/run_once.sh",
    )

    def setUp(self) -> None:
        super().setUp()
        self.receipt = self.take_backup()

    def break_debugger(self, cause: str) -> None:
        launcher, daemon = map(self.camera.cam, DEBUGGER_FILES)
        path = launcher if "launcher" in cause else daemon
        if cause.startswith("/"):
            self.camera.cam(cause).touch()
        elif cause.startswith("no "):
            path.unlink()
        elif cause.startswith("another"):
            path.write_bytes(path.read_bytes() + b"\0")
        else:
            path.chmod(0o644)

    def fresh_camera(self, mode: str) -> None:
        """A camera that ``mode`` has work on: nothing installed, a damaged preload, or the hook installed."""
        shutil.rmtree(self.camera.root)
        make_camera_tree(self.camera.root)
        self.camera.calls.clear()
        self.camera.on_launch = self.camera.run_worker
        if mode == "repair-preload":
            self.set_preload(b"")
        if mode == "uninstall":
            self.set_preload(LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n")
            for remote in inst6400.COMPANION_DESTS.values():
                self.camera.cam(remote).write_bytes(b"installed")

    def run_mode(self, mode: str) -> tuple[int, str, str]:
        if mode == "repair-preload":
            return self.repair()
        if mode == "install":
            return self.run_main(self.install_argv(self.receipt, "--yes"))
        return self.run_main(["--mode", mode, *OWNER, *DEBUGGER, "--yes"])

    def files(self) -> dict[str, bytes]:
        root = self.camera.root
        folders = [root / name for name in ("setting", "etc", "tmp_bt")]
        paths = [p for folder in folders for p in folder.rglob("*") if p.is_file()]
        return {str(path.relative_to(root)): path.read_bytes() for path in paths}

    def assert_ended_not_ready(self, rc: int, out: str, err: str) -> None:
        self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
        self.assertIn(
            "the USB debugger may not start again after a restart; leave the camera on",
            err,
        )
        self.assertNotIn('"status"', out)
        self.assertEqual(self.record()["outcome"], "unknown")

    def test_every_mode_exits_0_while_the_debugger_is_ready(self) -> None:
        for mode in self.MODES:
            with self.subTest(mode):
                self.fresh_camera(mode)
                rc, _, err = self.run_mode(mode)
                self.assertEqual(rc, 0, err)
                self.assertNotIn("camera loader", err)

    def test_not_ready_at_the_stage_refuses_before_anything_is_made(self) -> None:
        for mode, cause in itertools.product(
            ("install", "repair-preload"), self.CAUSES
        ):
            with self.subTest(mode=mode, cause=cause):
                self.fresh_camera(mode)
                self.break_debugger(cause)
                before = self.files()
                rc, _, err = self.run_mode(mode)
                self.assertEqual(rc, inst6400.RC_REFUSED, err)
                for said in (
                    inst6400.NOT_READY,
                    inst6400.READY_RULE,
                    "nothing was changed on the camera",
                ):
                    self.assertIn(said, err)
                self.assertEqual(len(self.camera.ops("exec")), 1)
                self.assertEqual(self.camera.ops("push"), [])
                # The stage took the lock, whose empty file is in RAM, and made nothing else.
                lock = inst6400.LOCK_PATH.lstrip("/")
                self.assertEqual(self.files(), before | {lock: b""})

    def test_an_uninstall_removes_the_hook_of_a_debugger_not_ready_and_is_no_success(
        self,
    ) -> None:
        for cause in self.CAUSES:
            with self.subTest(cause):
                self.fresh_camera("uninstall")
                self.break_debugger(cause)
                self.assert_ended_not_ready(*self.run_mode("uninstall"))
                self.assertEqual(self.preload.read_bytes(), LAUNCHER_LINE + b"\n")
                for remote in inst6400.COMPANION_DESTS.values():
                    self.assertFalse(self.camera.cam(remote).exists())

    def test_not_ready_at_the_close_is_never_a_success(self) -> None:
        for mode, cause in itertools.product(self.MODES, self.CAUSES):
            with self.subTest(mode=mode, cause=cause):
                self.fresh_camera(mode)

                def then_break(worker: str, nonce: str, cause: str = cause) -> None:
                    self.camera.run_worker(worker, nonce)
                    self.break_debugger(cause)

                self.camera.on_launch = then_break
                self.assert_ended_not_ready(*self.run_mode(mode))
                # The check came before the run was marked closed.
                self.assertRegex(self.camera.cam(RUN).read_text("ascii"), r"\Aused ")

    def test_a_launcher_that_stops_loading_is_never_a_success(self) -> None:
        """Its bytes still read back right, so only the loader tells."""
        warning = (
            f"ERROR: ld.so: object '{LAUNCHER_LINE.decode()}' from /etc/ld.so.preload "
            "cannot be preloaded: ignored."
        )
        for mode, locked in itertools.product(self.MODES, (False, True)):
            with self.subTest(mode=mode, locked=locked):
                self.fresh_camera(mode)

                def warn(
                    answer: inst6400.ExecResult, _nonce: str, locked: bool = locked
                ) -> inst6400.ExecResult:
                    text = "__A6400_SDBOOT_LOCKED__\n" if locked else answer.output
                    return inst6400.ExecResult(int(locked), f"{warning}\n{text}")

                with self.reply_changed("close", warn):
                    rc, out, err = self.run_mode(mode)
                self.assert_ended_not_ready(rc, out, err)
                self.assertEqual(len(self.camera.ops("exec")), 3)  # no second try
                self.assertIn(f"camera loader: {warning!r}", err)
                self.assertEqual(self.record()["loader_warnings"], [warning])


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh, coreutils and /proc")
class LockTests(DebuggerTestCase):
    """One writer at a time: the kernel lock on the camera, and the authorization that works once.

    The stage and closing execs and the worker really run in ``sh`` here, with a real ``flock``.
    """

    UNINSTALL: ClassVar[list[str]] = [
        "--mode",
        "uninstall",
        *OWNER,
        *DEBUGGER,
        "--yes",
    ]

    def setUp(self) -> None:
        super().setUp()
        self.receipt = self.take_backup()
        self.run_file = self.camera.cam(RUN)
        self.launched: list[str] = []
        self.procs: list[subprocess.Popen[bytes]] = []
        self.go = self.tmp / "go"
        self.addCleanup(self.stop_workers)

    def stop_workers(self) -> None:
        for proc in self.procs:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()

    def install(self) -> tuple[int, str, str]:
        return self.run_main(self.install_argv(self.receipt, "--inert", "--yes"))

    def assert_uninstalled(self) -> None:
        """The recovery after any unclean end: an uninstall that exits 0 and closes its run."""
        self.camera.on_launch = self.camera.run_worker
        rc, _, err = self.run_main(self.UNINSTALL)
        self.assertEqual(rc, 0, err)
        self.assertRegex(self.run_file.read_text(encoding="ascii"), CLOSED_LINE)
        files = self.camera_files()
        self.assertEqual(files["etc/ld.so.preload"], LAUNCHER_LINE + b"\n")
        self.assertNotIn(f"setting/{inst6400.HOOK_NAME}", files)

    def assert_refused(self, reason: str) -> None:
        """An uninstall is refused at the stage exec and changes nothing on flash."""
        before = self.camera_files()
        self.camera.calls.clear()
        rc, _, err = self.run_main(self.UNINSTALL)
        self.assertEqual(rc, inst6400.RC_REFUSED, err)
        self.assertIn(reason, err)
        self.assertEqual(self.camera.ops("push"), [])
        self.assertEqual(self.camera_files(), before)

    def camera_files(self) -> dict[str, bytes]:
        return {
            str(path.relative_to(self.camera.root)): path.read_bytes()
            for sub in ("setting", "etc")
            for path in (self.camera.root / sub).iterdir()
        }

    def never_start(self, worker: str, nonce: str) -> None:
        self.launched.append(nonce)

    def start_and_hold(self, worker: str, nonce: str, *, renamed: bool = False) -> None:
        """Start the real worker in the background; its ``mv`` onto the live preload waits for ``go``.

        With ``renamed`` it waits after the rename, so the worker has not reached its last sync.
        """
        bin_dir = self.tmp / "slow-bin"
        bin_dir.mkdir(exist_ok=True)
        waiting = self.tmp / "waiting"
        real = f'{shutil.which("mv", path=SYSTEM_BIN_PATH)} "$@"'
        mv = bin_dir / "mv"
        mv.write_text(
            f'#!/bin/sh\ncase "$*" in */etc/ld.so.preload) {real if renamed else ":"}\n'
            f': > "{waiting}"\nwhile [ ! -e "{self.go}" ]; do sleep 0.02; done\n'
            f"{'exit 0' if renamed else ':'};; esac\nexec {real}\n",
            encoding="ascii",
        )
        mv.chmod(0o755)
        env = worker_env(self.camera.root)
        env["PATH"] = f"{bin_dir}{os.pathsep}{env['PATH']}"
        self.procs.append(
            subprocess.Popen(
                ["sh", str(self.camera.cam(worker))],
                env=env,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                process_group=0,
            )
        )
        self.launched.append(nonce)
        wait_until(waiting.exists)

    def test_a_child_that_outlives_the_killed_worker_shell_keeps_the_lock(self) -> None:
        self.camera.on_launch = self.start_and_hold
        rc, _, err = self.install()
        self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
        self.assertIn("--mode uninstall until it exits 0", err)
        self.assert_refused("nothing can force the lock")  # the worker still runs
        worker = self.procs[0]
        worker.kill()  # the shell alone: its mv is still there and will write
        worker.wait()
        self.assert_refused("nothing can force the lock")
        self.assertFalse(preload_has_entry(self.camera.root))
        self.go.touch()
        wait_until(lambda: preload_has_entry(self.camera.root))
        wait_until(lambda: not process_group_alive(worker.pid))
        self.assert_uninstalled()

    def test_a_worker_killed_between_the_rename_and_the_sync_is_never_a_success(
        self,
    ) -> None:
        def rename_then_die(worker: str, nonce: str) -> None:
            self.start_and_hold(worker, nonce, renamed=True)
            os.killpg(self.procs[-1].pid, signal.SIGKILL)
            self.procs[-1].wait()

        self.camera.on_launch = rename_then_die
        rc, _, err = self.install()
        self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
        self.assertIn("--mode uninstall until it exits 0", err)
        # Every file reads back as a finished inert install would, yet the run is not closed.
        self.assertTrue(preload_has_entry(self.camera.root))
        self.assertEqual(
            self.run_file.read_text(encoding="ascii"), f"used {self.launched[0]}\n"
        )
        self.assert_uninstalled()

    def test_a_late_worker_changes_nothing_once_the_run_file_has_moved_on(self) -> None:
        def newer_stage() -> None:
            self.install()

        def closing_exec() -> None:
            self.assert_uninstalled()

        def manual_line() -> None:
            command = inst6400.locked_command(f"echo manual marker > {RUN}")
            self.assertEqual(self.camera.shell(command).status, 0)

        for move_on in (newer_stage, closing_exec, manual_line):
            with self.subTest(move_on.__name__):
                self.camera.on_launch = self.never_start
                self.assertEqual(self.install()[0], inst6400.RC_UNKNOWN)
                nonce = self.launched[-1]
                paths = inst6400.stage_paths(nonce)
                # A shell that has read its script no longer needs the file.
                late = self.camera.cam("/late.sh")
                late.write_bytes(self.camera.cam(paths["worker"]).read_bytes())
                move_on()
                run_line, before = self.run_file.read_bytes(), self.camera_files()
                self.camera.run_worker("/late.sh", nonce)
                self.assertEqual(self.camera_files(), before)
                self.assertEqual(self.run_file.read_bytes(), run_line)
                self.assertFalse(self.camera.cam(paths["done"]).exists())

    def test_an_empty_or_partial_run_file_authorizes_nothing_and_blocks_no_run(
        self,
    ) -> None:
        for content in (b"", b"open", b"open %s", b"used %s"):
            with self.subTest(content):
                self.camera.on_launch = self.never_start
                self.install()
                nonce = self.launched[-1]
                before = self.camera_files()
                partial = content.replace(b"%s", nonce[:-1].encode())
                self.run_file.write_bytes(partial)
                self.camera.run_worker(inst6400.stage_paths(nonce)["worker"], nonce)
                self.assertEqual(self.camera_files(), before)
                self.assertEqual(self.run_file.read_bytes(), partial)
                self.assert_uninstalled()

    def test_a_lost_or_refused_closing_exec_is_unknown(self) -> None:
        real = self.camera.exec

        def lose_answer(command: str) -> inst6400.ExecResult:
            answer = real(command)
            if CLOSE_RE.fullmatch(command):
                raise inst6400.TransportError("USB gone")
            return answer

        def move_run_file(command: str) -> inst6400.ExecResult:
            if CLOSE_RE.fullmatch(command):
                self.run_file.write_text("manual marker\n", encoding="ascii")
            return real(command)

        for number, fault in enumerate((lose_answer, move_run_file)):
            with (
                self.subTest(fault.__name__),
                mock.patch.object(self.camera, "exec", fault),
            ):
                rc, out, err = self.install()
                self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
                self.assertIn("the closing exec", err)
                self.assertIn("--mode uninstall until it exits 0", err)
                self.assertNotIn("installed_inert", out, number)
        self.assert_uninstalled()

    def test_the_stage_exec_refuses_without_ram_room_or_an_unchanged_run_file(
        self,
    ) -> None:
        mounts = self.camera.cam("/mounts")
        table = mounts.read_bytes()
        mounts.write_bytes(b"/dev/nflasha9 /setting vfat rw 0 0\n")
        self.assert_refused("is not mounted")
        self.assertFalse(self.camera.cam(inst6400.LOCK_PATH).exists())
        mounts.write_bytes(table)

        full = self.tmp / "full-bin"
        full.mkdir()
        (full / "dd").write_text("#!/bin/sh\nexit 1\n", encoding="ascii")
        (full / "dd").chmod(0o755)
        self.camera.path = f"{full}{os.pathsep}{SYSTEM_BIN_PATH}"
        self.assert_refused("KiB this run needs")
        self.assertFalse(self.camera.cam(FOLDERS).exists())
        self.assertFalse(self.run_file.exists())
        self.camera.path = SYSTEM_BIN_PATH

        real = self.camera.read

        def read_then_move(remote: str, local: Path, limit: int) -> bool:
            more = real(remote, local, limit)
            if remote == "/etc/ld.so.preload":
                self.run_file.write_text(f"{time.monotonic_ns()}\n", encoding="ascii")
            return more

        with mock.patch.object(self.camera, "read", read_then_move):
            for _ in ("missing before", "other bytes before"):
                self.assert_refused("after this run read it")
        self.assert_uninstalled()

    def test_uninstall_refuses_a_near_copy_of_the_hook_line(self) -> None:
        self.camera.on_launch = self.camera.run_worker
        self.assertEqual(self.install()[0], 0)
        preload = self.camera.cam("/etc/ld.so.preload")
        preload.write_bytes(LAUNCHER_LINE + b"\n" + OUR_LINE + b" \n")
        self.assert_refused("--mode repair-preload first")
        self.assertEqual(self.camera.ops("exec"), [])

    def test_a_second_copy_of_a_worker_neither_writes_nor_replaces_the_receipt(
        self,
    ) -> None:
        self.camera.on_launch = self.start_and_hold
        self.install()
        nonce = self.launched[0]
        worker = inst6400.stage_paths(nonce)["worker"]
        done = self.camera.cam(inst6400.stage_paths(nonce)["done"])
        before = self.camera_files()
        self.camera.run_worker(worker, nonce)  # while the first copy runs
        self.assertFalse(done.exists())
        self.assertEqual(self.camera_files(), before)
        self.go.touch()
        self.assertEqual(self.procs[0].wait(timeout=30), 0)
        receipt = done.read_bytes()
        self.assertEqual(receipt, inst6400.done_receipt(nonce, "INSTALLED_INERT"))
        after = self.camera_files()
        self.camera.run_worker(worker, nonce)  # and after it ended
        self.assertEqual(done.read_bytes(), receipt)
        self.assertEqual(self.camera_files(), after)

    def test_uninstall_removes_the_temporary_files_of_earlier_runs_only(self) -> None:
        setting, etc = self.camera.cam("/setting"), self.camera.cam("/etc")
        leftovers = [
            folder / f"{name}.sdboot_{nonce}.new"
            for nonce in ("a" * 32, "b" * 32)
            for folder, name in (
                (setting, "disable_sd_boot"),
                (setting, "mlv2_sd_boot_hook.so"),
                (setting, "mlv2_sd_boot.sh"),
                (setting, "mlv2_card_read.elf"),
                (etc, "ld.so.preload"),
                (etc, "ld.so.preload.stock_bak"),
            )
        ] + [setting / "mlv2_sd_boot_hook.so.new", setting / "disable_sd_boot.tmp"]
        for path in leftovers:
            path.write_bytes(b"partial")
        others = [setting / "other.new", etc / "ld.so.preload.new", etc / "hosts.new"]
        for path in others:
            path.write_bytes(b"not ours")
        rc, _, err = self.run_main(self.UNINSTALL)
        self.assertEqual(rc, 0, err)
        self.assertEqual([path for path in leftovers if path.exists()], [])
        self.assertTrue(all(path.read_bytes() == b"not ours" for path in others))


@unittest.skipUnless(HAVE_SH, "needs a POSIX sh and coreutils")
class InterruptTests(DebuggerTestCase):
    """Ctrl-C and SIGTERM during a run over the debugger."""

    def setUp(self) -> None:
        super().setUp()
        self.receipt = self.take_backup()
        self.runs = 0

    def signal_on(self, kind: str, match: str, sig: int) -> None:
        """Send this process ``sig`` at the first ``kind`` call whose arguments hold ``match``."""
        left = [sig]
        real = getattr(self.camera, kind)

        def call(*args: object) -> object:
            if left and any(match in str(arg) for arg in args):
                os.kill(os.getpid(), left.pop())
            return real(*args)

        setattr(self.camera, kind, call)

    def run_mode(self, mode: str) -> tuple[int, str, dict[str, Any]]:
        self.runs += 1
        out = self.artifacts(f"interrupted-{self.runs}")
        argv = (
            self.install_argv(self.receipt, "--inert")
            if mode == "install"
            else ["--mode", mode, *OWNER, *DEBUGGER]
        )
        rc, _, err = self.run_main([*argv, "--yes", "--output-dir", str(out)])
        record = json.loads((out / "run-receipt.json").read_text(encoding="utf-8"))
        return rc, err, record

    def reset_camera(self) -> None:
        self.camera = FakeCamera(self.tmp / f"camera-{self.runs}")
        make_camera_tree(self.camera.root)

    def test_an_interrupt_once_the_stage_begins_leaves_the_state_unknown(self) -> None:
        points = (
            ("stage exec", "exec", "mkdir"),
            ("push", "push", "_worker.sh"),
            ("launch exec", "exec", "</dev/null"),
            ("done poll", "read", "/done"),
            ("closing exec", "exec", "echo closed"),
        )
        for mode, sig, (label, kind, match) in itertools.product(
            ("install", "uninstall"), (signal.SIGINT, signal.SIGTERM), points
        ):
            with self.subTest(mode=mode, signal=sig.name, at=label):
                self.reset_camera()
                self.signal_on(kind, match, sig)
                rc, err, record = self.run_mode(mode)
                self.assertEqual(rc, inst6400.RC_UNKNOWN, err)
                self.assertIn(sig.name, err)
                self.assertIn("UNKNOWN", err)
                self.assertIn("do not reboot", err)
                self.assertIn("/etc/ld.so.preload:", err)
                self.assertEqual(record["outcome"], "unknown")
                self.assertTrue(record["state"])

    def test_an_interrupt_before_the_stage_says_nothing_was_changed(self) -> None:
        for mode, sig in itertools.product(
            ("install", "uninstall"), (signal.SIGINT, signal.SIGTERM)
        ):
            with self.subTest(mode=mode, signal=sig.name):
                self.reset_camera()
                self.signal_on("read", "/version.txt", sig)
                rc, err, record = self.run_mode(mode)
                self.assertEqual(rc, inst6400.RC_REFUSED)
                self.assertIn("nothing was changed on the camera", err)
                self.assertNotIn("UNKNOWN", err)
                self.assertEqual(self.camera.ops("exec"), [])
                self.assertEqual(record["outcome"], "refused")

    def test_a_second_interrupt_ends_the_read_back_and_still_writes_the_record(
        self,
    ) -> None:
        self.signal_on("read", "/done", signal.SIGINT)
        self.signal_on("read", "/setting/mlv2_sd_boot.sh", signal.SIGTERM)
        rc, err, record = self.run_mode("install")
        self.assertEqual(rc, inst6400.RC_UNKNOWN)
        self.assertIn("read-back interrupted", err)
        self.assertIn("/setting/mlv2_sd_boot_hook.so:", err)  # read before it
        self.assertEqual(record["outcome"], "unknown")

    def test_the_previous_signal_handlers_are_restored(self) -> None:
        def mine(_signum: int, _frame: object) -> None:
            return None

        for sig in (signal.SIGINT, signal.SIGTERM):
            self.addCleanup(signal.signal, sig, signal.signal(sig, mine))
        self.run_mode("install")
        self.reset_camera()
        self.signal_on("exec", "mkdir", signal.SIGTERM)
        self.run_mode("install")
        for sig in (signal.SIGINT, signal.SIGTERM):
            self.assertIs(signal.getsignal(sig), mine)


# Commands the workers use to change state; the sweep fails each call of them in turn.
MUTATORS = ("cp", "chmod", "mv", "rm", "sync")


def preload_has_entry(root: Path) -> bool:
    preload = root / "etc" / "ld.so.preload"
    return preload.exists() and OUR_LINE in preload.read_bytes().split(b"\n")


@unittest.skipUnless(HAVE_SH, "requires POSIX sh, sha1sum, sha256sum and cut")
class WorkerHostTests(unittest.TestCase):
    """The generated workers under ``sh`` on fake trees, with a failure injected after each change."""

    NONCE = "b" * 32
    STAGE = f"{FOLDERS[1:]}/{NONCE}"

    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        build = self.tmp / "build"
        _make_fw200_sd_build(build)
        self.companions = companions_of(build)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        # With FI_SHORT_CP set, a copy into /etc loses its last byte and still reports success.
        short_cp = (
            'if [ -n "${FI_SHORT_CP:-}" ]; then case "$3" in */etc/*)\n'
            f'    {shutil.which("head", path=SYSTEM_BIN_PATH)} -c -1 "$2" > "$3"; exit 0;;\n'
            "esac; fi\n"
            # The same for a copy into /setting, with the exit code of FI_SHORT_SETTING.
            'if [ -n "${FI_SHORT_SETTING:-}" ]; then case "$3" in */setting/*)\n'
            f'    {shutil.which("head", path=SYSTEM_BIN_PATH)} -c -1 "$2" > "$3"; exit "$FI_SHORT_SETTING";;\n'
            "esac; fi\n"
        )
        for name in MUTATORS:
            # The system binary itself: a shell's PATH may start with a wrapper (an rm guard) that
            # re-execs the next `rm` on PATH, which here would be this wrapper again.
            real = shutil.which(name, path=SYSTEM_BIN_PATH)
            assert real is not None
            tail = "exit 0" if name == "sync" else f'exec {real} "$@"'
            wrapper = self.bin / name
            wrapper.write_text(
                "#!/bin/sh\n"
                'n=$(cat "$FI_COUNTER")\n'
                "n=$((n + 1))\n"
                'echo "$n" > "$FI_COUNTER"\n'
                f'echo "$n {name} $*" >> "$FI_LOG"\n'
                'if [ "$n" = "$FI_FAIL_AT" ]; then exit 1; fi\n'
                # Damage from outside the worker, done during its FI_HARM_AT-th call.
                'if [ "$n" = "${FI_HARM_AT:-0}" ]; then eval "$FI_HARM"; fi\n'
                f"{short_cp if name == 'cp' else ''}{tail}\n",
                encoding="ascii",
            )
            wrapper.chmod(0o755)
        # cmp fails its FI_CMP_FAIL_AT-th call, as it does when a file cannot be read.
        cmp = self.bin / "cmp"
        cmp.write_text(
            "#!/bin/sh\n"
            'n=$(cat "$FI_CMP_COUNTER")\n'
            "n=$((n + 1))\n"
            'echo "$n" > "$FI_CMP_COUNTER"\n'
            'if [ "$n" = "${FI_CMP_FAIL_AT:-0}" ]; then exit 2; fi\n'
            f'exec {shutil.which("cmp", path=SYSTEM_BIN_PATH)} "$@"\n',
            encoding="ascii",
        )
        cmp.chmod(0o755)
        self.runs = 0

    def companion_data(self) -> dict[str, bytes]:
        return {
            key: Path(str(self.companions[key]["path"])).read_bytes()
            for key in ("hook", "sh", "read")
        }

    def tree(
        self,
        preload: bytes | None,
        *,
        stock_bak: bytes | None = None,
        installed: bool = False,
    ) -> Path:
        self.runs += 1
        root = self.tmp / f"tree{self.runs}"
        make_camera_tree(root, preload)
        (root / "version.txt").unlink()
        if stock_bak is not None:
            (root / "etc/ld.so.preload.stock_bak").write_bytes(stock_bak)
        (root / "setting/mlv2_sd_strikes").write_bytes(b"1\n")
        (root / "setting/mlv2_sd_boot.log").write_bytes(b"boot 1 MLV2_SD_INSTALLED\n")
        stage = root / self.STAGE
        stage.mkdir(parents=True)
        for key, data in self.companion_data().items():
            (stage / key).write_bytes(data)
            if installed:
                (root / inst6400.COMPANION_DESTS[key].lstrip("/")).write_bytes(data)
        return root

    def stage_preload(self, script: bytes, root: Path) -> None:
        """Stage the live preload and the bytes to publish, as the PC does before the launch."""
        preload = root / "etc/ld.so.preload"
        original = preload.read_bytes()
        change = (
            inst6400.preload_with_entry
            if b":INSTALLED" in script
            else inst6400.preload_without_entry
        )
        for key, data in (("original", original), ("expected", change(original))):
            (root / f"{self.STAGE}/preload_{key}").write_bytes(data)

    def run_worker(
        self,
        script: bytes,
        root: Path,
        fail_at: int = 0,
        *,
        stage_preload: bool = True,
        **faults: str,
    ) -> tuple[int, bytes | None, str]:
        """Run ``script`` on ``root``; returns (mutating calls made, done file bytes, call log)."""
        if stage_preload:
            self.stage_preload(script, root)
        # The authorization as the stage exec leaves it, and no receipt yet.
        (root / RUN[1:]).write_text(f"open {self.NONCE}\n", encoding="ascii")
        stage = root / self.STAGE
        (root / "fi-cmp-counter").write_text("0", encoding="ascii")
        done = stage / "done"
        done.unlink(missing_ok=True)
        counter = root / "fi-counter"
        log = root / "fi-log"
        counter.write_text("0", encoding="ascii")
        log.write_text("", encoding="ascii")
        (stage / "worker.sh").write_bytes(script)
        env = worker_env(root)
        env.update(
            PATH=f"{self.bin}{os.pathsep}{env['PATH']}",
            FI_COUNTER=str(counter),
            FI_LOG=str(log),
            FI_FAIL_AT=str(fail_at),
            FI_CMP_COUNTER=str(root / "fi-cmp-counter"),
            **faults,
        )
        subprocess.run(
            ["sh", str(stage / "worker.sh")], env=env, check=False, timeout=60
        )
        calls = int(counter.read_text(encoding="ascii"))
        return (
            calls,
            (done.read_bytes() if done.exists() else None),
            log.read_text(encoding="ascii"),
        )

    def sweep(
        self, script: bytes, make_root: Callable[[], Path]
    ) -> list[tuple[int, Path, bytes | None]]:
        """Fail the 1st, 2nd, ... mutating call until a run makes fewer calls (the clean run, last)."""
        results = []
        for fail_at in itertools.count(1):
            root = make_root()
            calls, done, _ = self.run_worker(script, root, fail_at)
            results.append((fail_at, root, done))
            if calls < fail_at:
                return results
            self.assertLess(fail_at, 200)
        raise AssertionError("unreachable")

    def install_script(self, *, inert: bool) -> bytes:
        return inst6400.build_worker_script(
            mode="install",
            nonce=self.NONCE,
            companions=self.companions,
            inert=inert,
        )

    def assert_installed(
        self, root: Path, done: bytes | None, word: str, *, marker: bool
    ) -> None:
        self.assertEqual(done, f"__A6400_SDBOOT_DONE__:{self.NONCE}:{word}\n".encode())
        for key, data in self.companion_data().items():
            self.assertEqual(
                (root / inst6400.COMPANION_DESTS[key].lstrip("/")).read_bytes(), data
            )
        self.assertEqual((root / "setting/disable_sd_boot").exists(), marker)

    def test_inert_install_never_publishes_the_entry_without_the_marker_and_no_failure_succeeds(
        self,
    ) -> None:
        script = self.install_script(inert=True)
        _, _, log = self.run_worker(script, self.tree(LAUNCHER_LINE + b"\n"))
        for changed in (
            "disable_sd_boot",
            "mlv2_sd_boot_hook.so",
            "mlv2_sd_boot.sh",
            "mlv2_card_read.elf",
            "ld.so.preload.stock_bak",
            "ld.so.preload",
        ):
            temporary = f"{changed}.sdboot_{self.NONCE}.new"
            self.assertRegex(
                log, rf"mv -f \S*/{re.escape(temporary)} \S*/{re.escape(changed)}\n"
            )
        self.assertGreaterEqual(log.count(" sync"), 3)
        results = self.sweep(script, lambda: self.tree(LAUNCHER_LINE + b"\n"))
        self.assertGreater(len(results), 10)
        for fail_at, root, done in results[:-1]:
            with self.subTest(fail_at=fail_at):
                self.assertTrue(
                    done is None or done.startswith(b"__A6400_SDBOOT_FAIL__:"), done
                )
                marker = (root / "setting/disable_sd_boot").exists()
                if preload_has_entry(root):
                    self.assertTrue(
                        marker, "preload entry published without the marker"
                    )
                if any(
                    (root / remote.lstrip("/")).exists()
                    for remote in inst6400.COMPANION_DESTS.values()
                ):
                    self.assertTrue(
                        marker, "a companion was installed without the marker"
                    )
        _, root, done = results[-1]
        self.assert_installed(root, done, "INSTALLED_INERT", marker=True)
        self.assertEqual(
            (root / "etc/ld.so.preload").read_bytes(),
            LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
        )

    def worker_only_tree(self) -> Path:
        """A finished inert install with another worker in place, and its marker."""
        root = self.tree(
            LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
            stock_bak=LAUNCHER_LINE + b"\n",
            installed=True,
        )
        (root / "setting/disable_sd_boot").write_bytes(b"1\n")
        (root / "setting/mlv2_sd_boot.sh").write_bytes(b"old worker\n")
        return root

    @staticmethod
    def flash(root: Path) -> dict[str, bytes]:
        return {
            f"{sub}/{path.name}": path.read_bytes()
            for sub in ("setting", "etc")
            for path in (root / sub).iterdir()
        }

    def worker_only_script(self) -> bytes:
        return inst6400.build_worker_script(
            mode="install",
            nonce=self.NONCE,
            companions=self.companions,
            inert=True,
            worker_only=True,
        )

    def test_worker_only_holds_no_other_writer_and_no_failure_succeeds(self) -> None:
        script = self.worker_only_script()
        for writer in (b"publish_marker", b"publish_preload", b"install_one"):
            self.assertNotIn(writer, script)
        name = "setting/mlv2_sd_boot.sh"
        temporary = f"{name}.sdboot_{self.NONCE}.new"
        _, _, log = self.run_worker(script, self.worker_only_tree())
        self.assertEqual(
            [
                line.split()[1]
                for line in log.splitlines()
                if "/tmp_bt/" not in line.split()[-1]
            ],
            ["sync", "cp", "chmod", "sync", "mv", "sync"],
        )
        results = self.sweep(script, self.worker_only_tree)
        self.assertGreater(len(results), 6)
        good = self.companion_data()["sh"]
        for fail_at, root, done in results:
            with self.subTest(fail_at=fail_at):
                clean = fail_at == results[-1][0]
                want = f"__A6400_SDBOOT_DONE__:{self.NONCE}:INSTALLED_INERT\n"
                self.assertEqual(done == want.encode(), clean, done)
                flash = self.flash(root)
                self.assertNotIn(temporary, flash)
                old = self.flash(self.worker_only_tree())
                self.assertIn(flash.pop(name), (good, old.pop(name)))
                self.assertEqual(flash, old)
        self.assertEqual((results[-1][1] / name).read_bytes(), good)

    def test_worker_only_on_a_full_volume_keeps_the_script_and_leaves_nothing(
        self,
    ) -> None:
        """Why no separate space check is needed: a failed or short copy ends before the rename."""
        script = self.worker_only_script()
        for code, why in (("1", "cp_failed"), ("0", "verify_new_script")):
            with self.subTest(why):
                root = self.worker_only_tree()
                before = self.flash(root)
                _, done, log = self.run_worker(script, root, FI_SHORT_SETTING=code)
                self.assertEqual(
                    done, f"__A6400_SDBOOT_FAIL__:{self.NONCE}:{why}\n".encode()
                )
                self.assertEqual(self.flash(root), before)
                self.assertNotRegex(log, r"mv -f \S*/setting/")

    def test_worker_only_refuses_each_mismatch_before_any_change(self) -> None:
        script = self.worker_only_script()
        cases = {
            "marker_missing_before": ("setting/disable_sd_boot", None),
            "stock_bak_missing_or_unreadable_before": (
                "etc/ld.so.preload.stock_bak",
                None,
            ),
            "hook_not_the_builds_before": ("setting/mlv2_sd_boot_hook.so", b"x"),
            "reader_not_the_builds_before": ("setting/mlv2_card_read.elf", None),
            "no_installed_script": ("setting/mlv2_sd_boot.sh", None),
            "preload_is_not_the_original": ("etc/ld.so.preload", LAUNCHER_LINE),
        }
        for why, (name, content) in cases.items():
            with self.subTest(why):
                root = self.worker_only_tree()
                self.stage_preload(script, root)
                if content is None:
                    (root / name).unlink()
                else:
                    (root / name).write_bytes(content)
                before = self.flash(root)
                _, done, _ = self.run_worker(script, root, stage_preload=False)
                self.assertEqual(
                    done, f"__A6400_SDBOOT_FAIL__:{self.NONCE}:{why}\n".encode()
                )
                self.assertEqual(self.flash(root), before)
        # cmp also fails when it cannot read a file.
        for at in (1, 2):
            root = self.worker_only_tree()
            before = self.flash(root)
            _, done, _ = self.run_worker(script, root, FI_CMP_FAIL_AT=str(at))
            self.assertTrue((done or b"").startswith(b"__A6400_SDBOOT_FAIL__:"))
            self.assertEqual(self.flash(root), before)

    def assert_worker_only_reports_damage(
        self, sync: int, when: str, script_after: bytes
    ) -> None:
        """Damage one file during the given sync (from 0) of a worker-only run; the check ``when`` must name it."""
        script = self.worker_only_script()
        _, _, log = self.run_worker(script, self.worker_only_tree())
        syncs = [
            line.split()[0] for line in log.splitlines() if line.split()[1] == "sync"
        ]
        self.assertEqual(len(syncs), 3, log)
        # The system rm: the one on the worker's PATH is a counted wrapper.
        rm = shutil.which("rm", path=SYSTEM_BIN_PATH)
        cases = {
            "marker_missing": ("setting/disable_sd_boot", None),
            "preload_not_expected": ("etc/ld.so.preload", b"x"),
            "stock_bak_missing_or_unreadable": ("etc/ld.so.preload.stock_bak", None),
            "hook_not_the_builds": ("setting/mlv2_sd_boot_hook.so", b"x"),
            "reader_not_the_builds": ("setting/mlv2_card_read.elf", None),
        }
        for why, (name, content) in cases.items():
            with self.subTest(f"{why}_{when}"):
                root = self.worker_only_tree()
                want = self.flash(root)
                want["setting/mlv2_sd_boot.sh"] = script_after
                path = shlex.quote(str(root / name))
                if content is None:
                    del want[name]
                    harm = f"{rm} -f {path}"
                else:
                    want[name] = content
                    harm = f"printf {content.decode()} > {path}"
                _, done, _ = self.run_worker(
                    script, root, FI_HARM_AT=syncs[sync], FI_HARM=harm
                )
                self.assertEqual(
                    done,
                    f"__A6400_SDBOOT_FAIL__:{self.NONCE}:{why}_{when}\n".encode(),
                )
                # Only the damage and the script differ, so no .new file is left either.
                self.assertEqual(self.flash(root), want)

    def test_worker_only_keeps_the_old_script_after_damage_before_the_rename(
        self,
    ) -> None:
        self.assert_worker_only_reports_damage(1, "before_rename", b"old worker\n")

    def test_worker_only_is_no_success_after_damage_behind_the_rename(self) -> None:
        self.assert_worker_only_reports_damage(2, "after", self.companion_data()["sh"])

    def test_plain_install_removes_the_marker_only_last_and_no_failure_succeeds(
        self,
    ) -> None:
        script = self.install_script(inert=False)
        _, _, log = self.run_worker(script, self.tree(LAUNCHER_LINE + b"\n"))
        calls = log.splitlines()
        marker_rm = next(
            int(line.split()[0])
            for line in calls
            if re.search(r" rm -f \S*disable_sd_boot$", line)
        )
        # Only the last sync and then the done receipt's rename follow it.
        self.assertEqual(
            [line.split()[1] for line in calls[marker_rm:]], ["sync", "mv"]
        )
        results = self.sweep(script, lambda: self.tree(LAUNCHER_LINE + b"\n"))
        for fail_at, root, done in results[:-1]:
            with self.subTest(fail_at=fail_at):
                self.assertTrue(
                    done is None or done.startswith(b"__A6400_SDBOOT_FAIL__:"), done
                )
                if preload_has_entry(root) and fail_at < marker_rm:
                    self.assertTrue((root / "setting/disable_sd_boot").exists())
        _, root, done = results[-1]
        self.assert_installed(root, done, "INSTALLED", marker=False)

    def test_install_keeps_a_preexisting_stock_bak_and_makes_one_when_absent(
        self,
    ) -> None:
        script = self.install_script(inert=True)
        root = self.tree(LAUNCHER_LINE + b"\n", stock_bak=b"/setting/older.so\n")
        _, done, _ = self.run_worker(script, root)
        self.assert_installed(root, done, "INSTALLED_INERT", marker=True)
        self.assertEqual(
            (root / "etc/ld.so.preload.stock_bak").read_bytes(), b"/setting/older.so\n"
        )
        root = self.tree(LAUNCHER_LINE + b"\n")
        self.run_worker(script, root)
        self.assertEqual(
            (root / "etc/ld.so.preload.stock_bak").read_bytes(), LAUNCHER_LINE + b"\n"
        )

    def test_the_workers_keep_every_other_preload_byte(self) -> None:
        launcher = LAUNCHER_LINE
        cases = [
            # (preload before, after install, after uninstall of the installed file)
            (launcher + b"\n", launcher + b"\n" + OUR_LINE + b"\n", launcher + b"\n"),
            (launcher, launcher + b"\n" + OUR_LINE + b"\n", launcher + b"\n"),
            (
                launcher + b"\n\n",
                launcher + b"\n\n" + OUR_LINE + b"\n",
                launcher + b"\n\n",
            ),
            (
                OUR_LINE + b"\n" + launcher + b"\n",
                launcher + b"\n" + OUR_LINE + b"\n",
                launcher + b"\n",
            ),
        ]
        install = self.install_script(inert=True)
        uninstall = inst6400.build_worker_script(mode="uninstall", nonce=self.NONCE)
        for before, after_install, after_uninstall in cases:
            with self.subTest(before=before):
                root = self.tree(before)
                self.run_worker(install, root)
                self.assertEqual(
                    (root / "etc/ld.so.preload").read_bytes(), after_install
                )
                self.assertEqual(inst6400.preload_with_entry(before), after_install)
                self.run_worker(uninstall, root)
                self.assertEqual(
                    (root / "etc/ld.so.preload").read_bytes(), after_uninstall
                )
                self.assertEqual(
                    inst6400.preload_without_entry(after_install), after_uninstall
                )
        for before, after in [
            (launcher + b"\n" + OUR_LINE, launcher + b"\n"),
            (
                launcher + b"\n" + OUR_LINE + b"\n/setting/x.so",
                launcher + b"\n/setting/x.so",
            ),
            (b"\n" + OUR_LINE + b"\n\n" + launcher, b"\n\n" + launcher),
            (launcher + b"\n", launcher + b"\n"),
        ]:
            with self.subTest(uninstall=before):
                root = self.tree(before, installed=True)
                self.run_worker(uninstall, root)
                self.assertEqual((root / "etc/ld.so.preload").read_bytes(), after)
                self.assertEqual(inst6400.preload_without_entry(before), after)

    def test_an_interrupted_uninstall_never_strands_the_entry_and_a_rerun_finishes_it(
        self,
    ) -> None:
        installed = LAUNCHER_LINE + b"\n\n" + OUR_LINE + b"\n\n"
        stock = LAUNCHER_LINE + b"\n"
        script = inst6400.build_worker_script(mode="uninstall", nonce=self.NONCE)

        def installed_tree() -> Path:
            return self.tree(installed, stock_bak=stock, installed=True)

        results = self.sweep(script, installed_tree)
        self.assertGreater(len(results), 8)
        for fail_at, root, done in results:
            with self.subTest(fail_at=fail_at):
                if fail_at < len(results):
                    self.assertTrue(
                        done is None or done.startswith(b"__A6400_SDBOOT_FAIL__:"), done
                    )
                    if preload_has_entry(root):
                        for remote in inst6400.COMPANION_DESTS.values():
                            self.assertTrue(
                                (root / remote.lstrip("/")).exists(),
                                f"{remote} removed before the entry",
                            )
                    _, done, _ = self.run_worker(script, root)  # the rerun
                self.assertEqual(
                    done, f"__A6400_SDBOOT_DONE__:{self.NONCE}:UNINSTALLED\n".encode()
                )
                self.assertEqual(
                    (root / "etc/ld.so.preload").read_bytes(), LAUNCHER_LINE + b"\n\n\n"
                )
                self.assertEqual(
                    (root / "etc/ld.so.preload.stock_bak").read_bytes(), stock
                )
                files = setting_files(root)
                self.assertEqual(files["mlv2_sd_strikes"], b"1\n")
                self.assertEqual(
                    files["mlv2_sd_boot.log"], b"boot 1 MLV2_SD_INSTALLED\n"
                )
                for name in (
                    "mlv2_sd_boot_hook.so",
                    "mlv2_sd_boot.sh",
                    "mlv2_card_read.elf",
                    "disable_sd_boot",
                ):
                    self.assertNotIn(name, files)

    def worker_cases(self) -> dict[str, tuple[bytes, bytes]]:
        """Each worker with the preload it starts from."""
        return {
            "install": (self.install_script(inert=True), LAUNCHER_LINE + b"\n"),
            "uninstall": (
                inst6400.build_worker_script(mode="uninstall", nonce=self.NONCE),
                LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
            ),
            "repair-preload": (
                inst6400.build_worker_script(mode="repair-preload", nonce=self.NONCE),
                LAUNCHER_LINE + b"\n" + OUR_LINE + b"\n",
            ),
        }

    def assert_stopped_with_live_preload(
        self, root: Path, done: bytes | None, live: bytes
    ) -> None:
        assert done is not None
        self.assertTrue(done.startswith(b"__A6400_SDBOOT_FAIL__:"), done)
        self.assertEqual((root / "etc/ld.so.preload").read_bytes(), live)

    @unittest.skipIf(
        hasattr(os, "geteuid") and os.geteuid() == 0, "root reads every file"
    )
    def test_a_preload_that_cannot_be_read_is_never_replaced(self) -> None:
        for mode, (script, before) in self.worker_cases().items():
            with self.subTest(mode):
                # The old install stopped at its backup copy unless a backup was there already.
                root = self.tree(
                    before,
                    stock_bak=LAUNCHER_LINE + b"\n",
                    installed=mode == "uninstall",
                )
                self.stage_preload(script, root)
                live = root / "etc/ld.so.preload"
                live.chmod(0)
                _, done, _ = self.run_worker(script, root, stage_preload=False)
                live.chmod(0o644)
                self.assert_stopped_with_live_preload(root, done, before)

    def test_every_failed_comparison_stops_and_before_the_rename_the_live_file_stays(
        self,
    ) -> None:
        for mode, (script, before) in self.worker_cases().items():
            renamed = 0
            for fail_at in itertools.count(1):
                root = self.tree(before, installed=mode == "uninstall")
                _, done, log = self.run_worker(
                    script, root, FI_CMP_FAIL_AT=str(fail_at)
                )
                made = int((root / "fi-cmp-counter").read_text(encoding="ascii"))
                if made < fail_at:
                    break
                live = (root / "etc/ld.so.preload").read_bytes()
                with self.subTest(mode, fail_at=fail_at):
                    if re.search(
                        r" mv -f \S*ld\.so\.preload\.\S*new \S*ld\.so\.preload$",
                        log,
                        re.MULTILINE,
                    ):
                        renamed += 1
                    else:
                        self.assertEqual(live, before)
                    if made == fail_at:  # it stopped there
                        assert done is not None
                        self.assertTrue(done.startswith(b"__A6400_SDBOOT_FAIL__:"))
                    self.assertIn(LAUNCHER_LINE, live.split(b"\n"))
            # Two calls reach the rename: the original-equals-expected shortcut and the last check.
            self.assertEqual(renamed, 2, mode)

    def test_a_short_write_in_etc_stops_before_the_rename(self) -> None:
        for mode, (script, before) in self.worker_cases().items():
            for stock_bak in (None, LAUNCHER_LINE + b"\n"):
                with self.subTest(mode, stock_bak=stock_bak):
                    root = self.tree(
                        before, stock_bak=stock_bak, installed=mode == "uninstall"
                    )
                    _, done, _ = self.run_worker(script, root, FI_SHORT_CP="1")
                    self.assert_stopped_with_live_preload(root, done, before)
                    kept = root / "etc/ld.so.preload.stock_bak"
                    self.assertEqual(
                        kept.read_bytes() if kept.exists() else None, stock_bak
                    )

    def test_new_bytes_without_the_debugger_line_are_never_published(self) -> None:
        for mode, (script, before) in self.worker_cases().items():
            for expected in (b"", OUR_LINE + b"\n", None):
                with self.subTest(mode, expected=expected):
                    root = self.tree(before, installed=mode == "uninstall")
                    self.stage_preload(script, root)
                    staged = root / f"{self.STAGE}/preload_expected"
                    staged.unlink()
                    if expected is not None:
                        staged.write_bytes(expected)
                    _, done, _ = self.run_worker(script, root, stage_preload=False)
                    self.assert_stopped_with_live_preload(root, done, before)
                    self.assertFalse((root / "setting/disable_sd_boot").exists())


# a6400_usb_debugd.c execute(): the camera daemon's exec limit.
DAEMON_EXEC_LIMIT_S = 5.0


def daemon_exec(command: str) -> dict[str, object]:
    """Host model of the camera daemon's ``exec`` (a6400_usb_debugd.c:346-387).

    ``sh -c`` in a new process group with stdout and stderr on one pipe; the daemon loops until the
    shell has exited and the pipe is at EOF, and after five seconds kills the process group.
    """
    read_fd, write_fd = os.pipe()
    start = time.monotonic()
    proc = subprocess.Popen(
        ["sh", "-c", command],
        stdin=subprocess.DEVNULL,
        stdout=write_fd,
        stderr=write_fd,
        process_group=0,
    )
    os.close(write_fd)
    os.set_blocking(read_fd, False)
    output = bytearray()
    finished = eof = expired = False
    try:
        while True:
            if time.monotonic() - start >= DAEMON_EXEC_LIMIT_S:
                expired = True
                break
            select.select([read_fd], [], [], 0.05)
            while not eof:
                try:
                    chunk = os.read(read_fd, 512)
                except BlockingIOError:
                    break
                if not chunk:
                    eof = True
                output += chunk
            if not finished and proc.poll() is not None:
                finished = True
            if finished and eof:
                break
        if expired or not finished:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            proc.kill()
            proc.wait()
    finally:
        os.close(read_fd)
    return {
        "timed_out": expired or not finished,
        "status": proc.returncode,
        "output": bytes(output),
    }


def process_alive(pid: int) -> bool:
    try:
        stat = Path(f"/proc/{pid}/stat").read_text(encoding="ascii")
    except OSError:
        return False
    return stat.rsplit(")", 1)[1].split()[0] != "Z"


def process_group_alive(pgid: int) -> bool:
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    return True


def wait_until(condition: Callable[[], bool], timeout: float = 30.0) -> None:
    deadline = time.monotonic() + timeout
    while not condition() and time.monotonic() < deadline:
        time.sleep(0.05)


@unittest.skipUnless(
    os.name != "nt" and shutil.which("sh") and os.path.isdir("/proc"),
    "requires POSIX sh and /proc",
)
class DaemonExecModelTests(unittest.TestCase):
    NONCE = "c" * 32

    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.done = self.tmp / "sdboot.done"
        self.pidfile = self.tmp / "worker.pid"
        self.worker = self.tmp / "worker.sh"
        # Outlives the daemon's limit, then writes its done file the way the real worker does.
        self.worker.write_text(
            "#!/bin/sh\n"
            f'echo $$ > "{self.pidfile}"\n'
            "sleep 6\n"
            f'echo "__A6400_SDBOOT_DONE__:{self.NONCE}:INSTALLED" > "{self.done}.tmp"\n'
            f'mv -f "{self.done}.tmp" "{self.done}"\n',
            encoding="ascii",
        )

    def assert_launcher_releases_the_pipe(self, command: str) -> None:
        result = daemon_exec(command)
        self.assertFalse(
            result["timed_out"], "the daemon would kill this launcher's process group"
        )
        self.assertEqual(result["status"], 0)
        self.assertEqual(
            result["output"], f"__A6400_SDBOOT_LAUNCHED__:{self.NONCE}\n".encode()
        )

    def test_the_launch_exec_returns_at_once_and_the_worker_finishes_after_the_limit(
        self,
    ) -> None:
        start = time.monotonic()
        self.assert_launcher_releases_the_pipe(
            inst6400.launch_command(str(self.worker), self.NONCE)
        )
        wait_until(self.done.exists)
        self.assertEqual(
            self.done.read_bytes(), inst6400.done_receipt(self.NONCE, "INSTALLED")
        )
        self.assertGreater(time.monotonic() - start, DAEMON_EXEC_LIMIT_S)

    def test_a_launcher_whose_worker_keeps_the_pipe_fails_and_its_worker_is_killed(
        self,
    ) -> None:
        holds_pipe = f"sh {self.worker} & echo __A6400_SDBOOT_LAUNCHED__:{self.NONCE}"
        with self.assertRaises(AssertionError):
            self.assert_launcher_releases_the_pipe(holds_pipe)
        wait_until(self.pidfile.exists)
        pid = int(self.pidfile.read_text(encoding="ascii"))
        wait_until(lambda: not process_alive(pid))
        self.assertFalse(process_alive(pid))
        self.assertFalse(self.done.exists())


class CommandLimitTests(unittest.TestCase):
    def test_the_workers_use_no_grep_option_old_busybox_lacks(self) -> None:
        # 1.16.1 rejects grep -x, which would refuse every install there; one FW 2.00 build ships 1.13.4.
        for mode in ("uninstall", "repair-preload"):
            script = inst6400.build_worker_script(mode=mode, nonce="a" * 32)
            options = re.findall(rb"run_bb grep (-\S+)", script)
            self.assertGreaterEqual(len(options), 3)
            self.assertEqual(set(options), {b"-q"})

    def test_stage_and_launch_commands_fit_one_exec_frame_and_need_no_double_quotes(
        self,
    ) -> None:
        nonce = "d" * 32
        for command in (
            inst6400.stage_command(nonce, None, 100),
            inst6400.stage_command(nonce, b"closed", 100),
            inst6400.stage_command(nonce, b"closed", 100, check_debugger=False),
            inst6400.launch_command(inst6400.stage_paths(nonce)["worker"], nonce),
            inst6400.close_command(nonce, "PRELOAD_REPAIRED"),
        ):
            self.assertLess(len(command.encode()), 4064)
            self.assertNotIn('"', command)

    def test_the_check_names_the_released_debugger_files(self) -> None:
        check = inst6400.ready_check()
        for asset in (
            usb_debugger_compat.DEFAULT_PAYLOAD_LAUNCHER,
            usb_debugger_compat.DEFAULT_PAYLOAD_DAEMON,
        ):
            pinned = usb_debugger_compat.PAYLOAD_ASSETS[asset]
            self.assertIn(
                f"sha256sum /setting/{pinned['filename']} | $b grep -q ^{pinned['sha256']} ",
                check,
            )

    def test_the_installer_starts_on_a_python_without_pyelftools(self) -> None:
        # The runbook runs it with `uv run --no-project python`.
        code = (
            "import sys\nsys.modules['elftools'] = None\n"
            "import tools.research.a6400_sd_boot_install"
        )
        subprocess.run([sys.executable, "-c", code], cwd=PROJECT_ROOT, check=True)

    def test_an_exec_of_a_full_frame_is_refused_before_it_is_sent(self) -> None:
        sent: list[str] = []

        class Recorder:
            def exec(self, command: str) -> inst6400.ExecResult:
                sent.append(command)
                return inst6400.ExecResult(0, "")

        session = inst6400.CameraSession(
            cast("inst6400.DebuggerTransport", Recorder()), Path(".")
        )
        session.exec("x" * 4063)
        with self.assertRaises(ValueError):
            session.exec("x" * 4064)
        self.assertEqual(len(sent), 1)

    def test_worker_scripts_fit_one_control_upload(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            _make_fw200_sd_build(Path(tmp))
            companions = companions_of(Path(tmp))
        nonce = "e" * 32
        for script in (
            inst6400.build_worker_script(
                mode="install", nonce=nonce, companions=companions, inert=True
            ),
            inst6400.build_worker_script(
                mode="install", nonce=nonce, companions=companions
            ),
            inst6400.build_worker_script(mode="uninstall", nonce=nonce),
        ):
            self.assertLessEqual(len(script), inst6400.MAX_CONTROL_UPLOAD)


if __name__ == "__main__":
    unittest.main()
