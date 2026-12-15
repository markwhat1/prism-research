"""The ILCE-6400 SD boot rehearsal script on small synthetic trees (spec #65 T6, markwhat1/a6400-wifi #71).

Hermetic: no firmware image, no ARM build, no camera. The rehearsal's real inputs (git state, the
joint build, the two flash images, the WiFiSync shim, the Unicorn core test) are replaced by
synthetic parts; the installer CLI, its worker, the fake debugger prefix and the packaged SD worker
are the real ones.
"""

from __future__ import annotations

import contextlib
import datetime as dt
import errno
import hashlib
import io
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Callable
from pathlib import Path
from unittest import mock

from project_paths import PROJECT_ROOT
from tests.mlv2_sd_boot_harness import WORKER, make_card_tar
from tools.research import a6400_sd_boot_install as installer
from tools.research import a6400_sd_boot_rehearsal as rehearsal

COMMIT = "0123456789abcdef0123456789abcdef01234567"
NOW = dt.datetime(2026, 12, 15, 9, 30, 0, tzinfo=dt.UTC)
RESULT = "result-2026-12-15.md"
DEBUGGER_LINE = b"/setting/usb_debug_launcher.so\n"
HOOK_LINE = b"/setting/mlv2_sd_boot_hook.so\n"
JOINT_HOOK = b"\x7fELF/setting/a6400_usb_debugd.elf\0/setting/disable_sd_boot\0/setting/mlv2_sd_boot.sh\0"
WIFISYNC = (
    struct.pack("<III32s", 0x444F4D53, 2, 0x2C, b"WiFiSync") + b"autostart_no_cfg\0"
)
NEED = ("sh", "sha1sum", "sha256sum", "cut", "tar")


class SyntheticParts:
    """Stand-ins for the rehearsal's real inputs; each attribute can be changed per test."""

    def __init__(self) -> None:
        self.dirty: tuple[str, ...] = ()
        self.hook = JOINT_HOOK
        self.guard = b"\x7fELFGUARD"
        self.worker = WORKER.read_text(encoding="ascii")
        self.preload: bytes | None = None
        self.debugger_files = False
        self.extract_error: BaseException | None = None
        self.shim_lines = [f"PASS {name}" for name in rehearsal.AUTOSTART_SHIM_CHECKS]
        self.unicorn_lines = [
            "Scenario 26: WiFiSync-shaped auto-on mod",
            "  ok: auto_on logged once",
            "  ok: ON callback received 1",
            "  ok: Mods lists it ON with its submenu",
            "ALL SCENARIOS PASSED",
        ]

    def source_state(self) -> rehearsal.SourceState:
        return rehearsal.SourceState(COMMIT, "spec/65-autostart", self.dirty)

    def build(self, dest: Path) -> None:
        (dest / "companion").mkdir(parents=True)
        (dest / "card").mkdir()
        (dest / "build.json").write_text(
            json.dumps({"shim": {"addr": "0x5662800"}}), encoding="utf-8"
        )
        tar = make_card_tar(
            {
                "guard": self.guard,
                "mlv2.req": b"ML2QREQ",
                "core.bin": b"MLCRCORE",
                "MenuTouchFull.mod": b"SMODMTF",
                "ModsTabIcon.rle": b"RLEICON",
                "WiFiSync.mod": WIFISYNC,
            }
        )
        (dest / "card" / "MLV2.TAR").write_bytes(tar)
        header, body = self.worker.split("\n", 1)
        digest = hashlib.sha1(tar).hexdigest()
        (dest / "companion" / "mlv2_sd_boot.sh").write_text(
            f"{header}\nset -- {digest}\n{body}", encoding="ascii"
        )
        (dest / "companion" / "mlv2_sd_boot_hook.so").write_bytes(self.hook)
        (dest / "companion" / "mlv2_card_read.elf").write_bytes(b"\x7fELFREADER")

    def extract(self, setting: Path, etc: Path) -> list[str]:
        if self.extract_error is not None:
            raise self.extract_error
        (setting / "Backup.bin").write_bytes(b"BACKUP")
        (setting / "updater").mkdir()
        (setting / "updater" / "dat4").write_bytes(b"\0\0")
        (etc / "toprc").write_bytes(b"TOPRC")
        if self.debugger_files:
            (setting / "a6400_usb_debugd.elf").write_bytes(b"\x7fELF real daemon")
            (setting / "usb_debug_launcher.so").write_bytes(b"\x7fELF real launcher")
        if self.preload is not None:
            (etc / "ld.so.preload").write_bytes(self.preload)
        return ["synthetic trees"]

    def shim(self, work: Path) -> tuple[int, list[str]]:
        del work
        summary = f"checks={len(self.shim_lines)} failures=0"
        return 0, [*self.shim_lines, summary]

    def unicorn(self, build: Path, work: Path) -> tuple[int, list[str]]:
        del build, work
        return 0, self.unicorn_lines


@unittest.skipUnless(
    os.name != "nt" and all(shutil.which(tool) for tool in NEED),
    "needs a POSIX sh and coreutils",
)
class RehearsalTests(unittest.TestCase):
    def setUp(self) -> None:
        # Not under the system temp dir: the rehearsal refuses /tmp.
        base = PROJECT_ROOT / "artifacts" / "tests"
        base.mkdir(parents=True, exist_ok=True)
        self.out = Path(
            self.enterContext(
                tempfile.TemporaryDirectory(prefix="sd-rehearsal-", dir=base)
            )
        )
        self.parts = SyntheticParts()
        self.printed = ""

    def rehearse(self) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = rehearsal.main(
                ["--out", str(self.out)], parts=self.parts, now=lambda: NOW
            )
        self.printed = out.getvalue()
        return rc, self.result()

    def result(self) -> str:
        return (self.out / RESULT).read_text(encoding="utf-8")

    def run_dir(self) -> Path:
        (run,) = [
            p for p in self.out.iterdir() if p.is_dir() and p.name != "superseded"
        ]
        return run

    def assert_failed_at(self, rc: int, text: str, step: str, why: str) -> None:
        self.assertNotEqual(rc, 0)
        self.assertIn("Verdict: FAIL", text)
        self.assertNotIn("Verdict: PASS", text)
        self.assertRegex(text, rf"\| {step} +\| FAIL +\|")
        self.assertIn(why, text)
        self.assertIn("No artifact from this run is eligible for T8.", text)

    def test_clean_run_passes_and_names_the_eligible_artifacts(self) -> None:
        rc, text = self.rehearse()
        self.assertEqual(rc, 0, text + self.printed)
        self.assertIn("Verdict: PASS", text)
        self.assertNotIn("FAIL", text)
        self.assertNotIn("NOT RUN", text)
        self.assertIn(COMMIT, text)
        build = self.run_dir() / "build"
        for path in (
            build / "card" / "MLV2.TAR",
            build / "companion" / "mlv2_sd_boot_hook.so",
            build / "companion" / "mlv2_sd_boot.sh",
            build / "companion" / "mlv2_card_read.elf",
        ):
            self.assertIn(hashlib.sha256(path.read_bytes()).hexdigest(), text)
        # Preload bytes: the debugger's line before and after, the hook's line added between.
        self.assertIn(f"before the install: `{DEBUGGER_LINE!r}`", text)
        self.assertIn(f"after the install: `{DEBUGGER_LINE + HOOK_LINE!r}`", text)
        self.assertIn(f"after the uninstall: `{DEBUGGER_LINE!r}`", text)
        self.assertEqual(
            (self.run_dir() / "camera/etc/ld.so.preload").read_bytes(), DEBUGGER_LINE
        )
        # Both damaged preloads were repaired, and the result says so.
        for kind in ("empty", "missing"):
            self.assertIn(f"{kind} preload: uninstall refused with exit 2", text)
            self.assertIn(
                f"after the repair of the {kind} preload: `{DEBUGGER_LINE!r}`", text
            )
            repaired = self.run_dir() / f"camera-preload-{kind}/etc/ld.so.preload"
            self.assertEqual(repaired.read_bytes(), DEBUGGER_LINE)
        # The dead run's lock was cleared on its own camera, the only one that ever had the stop hook.
        self.assertIn("clear-lock with that nonce then exited 0", text)
        self.assertIn("a stand-in mv stopped it with SIGSTOP", text)
        cameras = sorted(self.run_dir().glob("camera*"))
        self.assertIn(self.run_dir() / "camera-dead-run", cameras)
        for camera in cameras:
            self.assertFalse((camera / rehearsal.STOP_DIR).exists(), camera)
            left = list((camera / "etc").glob("*.sdboot_*"))
            self.assertEqual(len(left), int(camera.name == "camera-dead-run"), left)
        self.assert_no_worker_left()
        # The images lacked the debugger's pieces, so the result says they were added.
        for name in ("a6400_usb_debugd.elf", "usb_debug_launcher.so", "ld.so.preload"):
            self.assertRegex(text, rf"added .*{name}")
        # The installer's own files moved out of the checkout into the run folder.
        self.assertTrue(
            (self.run_dir() / "installer/backup/backup-receipt.json").is_file()
        )

    def test_debugger_pieces_already_in_the_images_are_kept_byte_for_byte(self) -> None:
        self.parts.debugger_files = True
        self.parts.preload = b"\n/setting/usb_debug_launcher.so\n\n"
        rc, text = self.rehearse()
        self.assertEqual(rc, 0, text)
        self.assertNotRegex(text, r"added .*usb_debug")
        camera = self.run_dir() / "camera"
        self.assertEqual(
            (camera / "etc/ld.so.preload").read_bytes(),
            b"\n/setting/usb_debug_launcher.so\n\n",
        )
        self.assertEqual(
            (camera / "setting/a6400_usb_debugd.elf").read_bytes(),
            b"\x7fELF real daemon",
        )

    def test_a_worker_that_ignores_two_strikes_fails_and_stops_the_run(self) -> None:
        self.parts.worker = self.parts.worker.replace("-ge 2 ]", "-ge 9 ]")
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "two-strikes", "MLV2_SD_STRIKE_STOP")
        self.assertRegex(text, r"\| uninstall +\| NOT RUN +\|")

    def test_a_worker_that_never_clears_strikes_fails(self) -> None:
        self.parts.worker = self.parts.worker.replace(
            "if write_strikes 0; then", "if false; then"
        )
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "strike-clear", "strike file")

    def test_a_worker_that_never_rotates_the_log_fails(self) -> None:
        self.parts.worker = self.parts.worker.replace("-gt 8192", "-gt 99999")
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "log-rotation", "8192")

    def rehearse_broken(self, patch: str) -> tuple[int, str]:
        """Rehearse with an installer that runs ``patch`` on its own module ``m`` before ``main()``."""
        code = (
            "from tools.research import a6400_sd_boot_install as m\n"
            f"{patch}\nraise SystemExit(m.main())\n"
        )
        with mock.patch.object(
            rehearsal, "INSTALLER_COMMAND", (sys.executable, "-c", code)
        ):
            return self.rehearse()

    def test_a_broken_refusal_or_repair_of_a_damaged_preload_fails(self) -> None:
        refusal = (
            "real = m.run_uninstall\n"
            "def run(session, *, nonce, uploads):\n"
            "    try:\n"
            "        return real(session, nonce=nonce, uploads=uploads)\n"
            "    except m.Refused as exc:\n"
            "        {}\n"
            "m.run_uninstall = run"
        )
        worker = (
            "real = m.build_worker_script\n"
            "def build(**kw):\n"
            "    data = real(**kw)\n"
            "    if kw['mode'] == 'repair-preload':\n"
            "        data = data.replace(b'\\npublish_preload\\n', {})\n"
            "    return data\n"
            "m.build_worker_script = build"
        )
        for name, patch, why in (
            (
                "uninstall takes any preload",
                "m.preload_debugger_problems = lambda data: []",
                "empty preload: uninstall exited",
            ),
            (
                "uninstall takes an empty preload for a missing one",
                (
                    "real = m.preload_debugger_problems\n"
                    "m.preload_debugger_problems = lambda data: real(data or None)"
                ),
                "empty preload: uninstall exited 2, not 2 with",
            ),
            (
                "uninstall takes a missing preload for an empty one",
                (
                    "real = m.preload_debugger_problems\n"
                    "m.preload_debugger_problems = lambda data: real(data or b'')"
                ),
                "missing preload: uninstall exited 2, not 2 with",
            ),
            (
                "the refusal names no way on",
                refusal.format("raise m.Refused(str(exc).split('. Put')[0])"),
                "empty preload: uninstall exited 2, not 2 with",
            ),
            (
                "the refusal takes the lock",
                refusal.format("session.exec(m.stage_command(nonce)); raise"),
                "the refused uninstall used ['exec'",
            ),
            (
                "repair reports success and does nothing",
                "m.run_repair_preload = lambda *a, **kw: {'status': 'preload_repaired'}",
                "empty preload: repair-preload left b",
            ),
            (
                "repair adds one byte",
                (
                    "real = m.load_saved_preload\n"
                    "m.load_saved_preload = lambda *a: real(*a) + b'\\n'"
                ),
                "empty preload: repair-preload left b",
            ),
            (
                "repair also writes to /setting",
                worker.format("b'\\npublish_preload\\n: >\"$SETTING_ROOT/extra\"\\n'"),
                "empty preload: /setting differs in",
            ),
            (
                "repair does nothing when the preload is missing",
                (
                    "real = m.run_repair_preload\n"
                    "def run(session, **kw):\n"
                    "    if session.read_or_none(m.PRELOAD_PATH, 'look') is None:\n"
                    "        return {'status': 'preload_repaired'}\n"
                    "    return real(session, **kw)\n"
                    "m.run_repair_preload = run"
                ),
                "missing preload: repair-preload left None",
            ),
            (
                "uninstall after the repair reports success and does nothing",
                (
                    "real = m.run_uninstall\n"
                    "def run(session, **kw):\n"
                    "    data = session.read_or_none(m.PRELOAD_PATH, 'look')\n"
                    "    if m.preload_debugger_problems(data):\n"
                    "        return real(session, **kw)\n"
                    "    return {'status': 'uninstalled'}\n"
                    "m.run_uninstall = run"
                ),
                "empty preload: /setting differs in",
            ),
            (
                "the install prints another SHA-256",
                (
                    "real = m.stage_preload\n"
                    "def stage(*a):\n"
                    "    digest = m.sha256_bytes\n"
                    "    m.sha256_bytes = lambda data: digest(data + b'x')\n"
                    "    try:\n"
                    "        return real(*a)\n"
                    "    finally:\n"
                    "        m.sha256_bytes = digest\n"
                    "m.stage_preload = stage"
                ),
                "empty preload: repair-preload exited 2",
            ),
        ):
            with self.subTest(installer=name):
                shutil.rmtree(self.out)
                self.out.mkdir()
                rc, text = self.rehearse_broken(patch)
                self.assert_failed_at(rc, text, "damaged-preload", why)
                self.assertRegex(text, r"\| uninstall +\| NOT RUN +\|")

    def test_an_installer_that_keeps_its_lock_fails(self) -> None:
        patch = (
            "real = m.build_worker_script\n"
            "m.build_worker_script = lambda **kw: real(**kw).replace("
            "b'    [ -n \"$claimed\" ] && holds_lock || return 0\\n', b'    return 0\\n')"
        )
        with mock.patch.object(rehearsal, "UNLOCK_SECS", 1.0):
            rc, text = self.rehearse_broken(patch)
        # The first install that ends normally is the one after the dead run.
        self.assert_failed_at(rc, text, "dead-run-lock", "a6400_sdboot.lock")

    def assert_no_worker_left(self) -> None:
        """No live process has a variable that points into this test's folder, as every worker's do."""
        left = []
        for entry in Path("/proc").iterdir():
            with contextlib.suppress(OSError):
                if not entry.name.isdigit():
                    continue
                if os.fsencode(self.out) in (entry / "environ").read_bytes():
                    left.append((entry / "cmdline").read_bytes())
        self.assertEqual(left, [])

    def test_a_broken_lock_or_clear_lock_fails_and_leaves_no_worker(self) -> None:
        worker = (
            "real = m.build_worker_script\n"
            "def build(**kw):\n"
            "    data = real(**kw)\n"
            "    assert data.count({0}) == 1\n"
            "    return data.replace({0}, {1})\n"
            "m.build_worker_script = build"
        )
        evidence = (
            "real = m.worker_end_evidence\n"
            "def judge(session, nonce):\n"
            "    try:\n"
            "        found = real(session, nonce)\n"
            "    except m.Refused as exc:\n"
            "        {}\n"
            "    {}\n"
            "m.worker_end_evidence = judge"
        )
        refusal = (
            "real = m.lock_refusal\n"
            "def why(session):\n"
            "    text = real(session)\n"
            "    holder = m.lock_holder(session)\n"
            "    {}\n"
            "    return text\n"
            "m.lock_refusal = why"
        )
        unlock = "session.exec(m.unlock_command({}, claimed=True))"
        for name, patch, why in (
            (
                "the worker never reaches the rename",
                worker.format(
                    "b'\\ncheck_preload_inputs\\npublish_marker\\n'",
                    "b'\\nfail broken\\n'",
                ),
                "before its worker came to the preload rename",
            ),
            (
                "an interrupted install reports a plain failure",
                "m.RC_UNKNOWN = 3",
                "the stopped install exited 3 and named",
            ),
            (
                "an interrupted install names no nonce",
                (
                    "m.print = lambda *a, **kw: print("
                    "*(str(x).replace('--lock-nonce', '') for x in a), **kw)"
                ),
                "the stopped install exited 4 and named []",
            ),
            (
                "the worker leaves out the marker",
                worker.format(
                    "b'\\ncheck_preload_inputs\\npublish_marker\\n'",
                    "b'\\ncheck_preload_inputs\\n'",
                ),
                "/setting differs in",
            ),
            (
                "clear-lock takes a live worker for an ended one",
                evidence.format("return 'worker_ended (guess)', True", "return found"),
                "clear-lock exited 0 while worker",
            ),
            (
                "clear-lock refuses without the PID",
                evidence.format("raise m.Refused('wait')", "return found"),
                "clear-lock exited 2 while worker",
            ),
            (
                "clear-lock takes the lock, then refuses",
                evidence.format(f"{unlock.format('nonce')}; raise", "return found"),
                "the refused clear-lock changed the dead run's lock",
            ),
            (
                "the refused clear-lock runs an exec",
                evidence.format(
                    "session.exec(m.stage_command(nonce)); raise", "return found"
                ),
                "the refused clear-lock used ['exec']",
            ),
            (
                "an install takes over a dead run's lock by itself",
                (
                    "real = m._stage_and_launch\n"
                    "def stage(session, nonce, uploads):\n"
                    "    holder = m.lock_holder(session)\n"
                    f"    if holder: {unlock.format('holder')}\n"
                    "    return real(session, nonce, uploads)\n"
                    "m._stage_and_launch = stage"
                ),
                "an install against the dead run's lock exited 0",
            ),
            (
                "the refused install does not name the holder",
                refusal.format("text = 'the installer lock is taken'"),
                "an install against the dead run's lock exited 2, not 2 with nonce",
            ),
            (
                "the refused install removes the lock",
                refusal.format(unlock.format("holder")),
                "the refused install changed the dead run's lock",
            ),
            (
                "the refused install tries twice",
                refusal.format("session.exec(m.stage_command(holder))"),
                "the refused install used ['exec', 'exec']",
            ),
            (
                "clear-lock never takes a worker for ended",
                evidence.format("raise", "raise m.Refused('still runs')"),
                "clear-lock after the worker died exited 2",
            ),
            (
                "clear-lock says the worker never started",
                evidence.format("raise", "return 'worker_never_started', True"),
                "clear-lock after the worker died exited 0, or did not report",
            ),
            (
                "clear-lock reports a receipt that is not there",
                "m.terminal_receipt = lambda session, nonce: 'INSTALLED'",
                "clear-lock after the worker died exited 0, or did not report",
            ),
            (
                "clear-lock claims success and does nothing",
                (
                    "real = m.CameraSession.exec\n"
                    "def run(self, command):\n"
                    "    if m.UNLOCK_TAG not in command: return real(self, command)\n"
                    "    nonce = m.lock_holder(self)\n"
                    "    return m.argparse.Namespace("
                    "status=0, output=f'{m.UNLOCK_TAG}:{nonce}:OK')\n"
                    "m.CameraSession.exec = run"
                ),
                "the installer left ['a6400_sdboot.lock'] in /tmp_bt",
            ),
            (
                "the next install trips over the dead run's file",
                worker.format(
                    "b'\\ncheck_preload_inputs\\npublish_marker\\n'",
                    (
                        'b\'\\nfor f in "$ETC_ROOT"/*.sdboot_*; do'
                        ' [ -e "$f" ] && fail earlier_file; done'
                        "\\ncheck_preload_inputs\\npublish_marker\\n'"
                    ),
                ),
                "install exited 3",
            ),
        ):
            with (
                self.subTest(installer=name),
                mock.patch.object(rehearsal, "UNLOCK_SECS", 2.0),
            ):
                shutil.rmtree(self.out)
                self.out.mkdir()
                rc, text = self.rehearse_broken(patch)
                self.assert_failed_at(rc, text, "dead-run-lock", why)
                self.assertRegex(text, r"\| inert-install +\| NOT RUN +\|")
                self.assert_no_worker_left()

    def test_a_stopped_worker_does_not_outlive_the_rehearsal(self) -> None:
        """Not even a killed rehearsal, whose own clean-up never runs, leaves one behind."""
        camera = self.out / "camera"
        camera.mkdir()
        owner = subprocess.Popen(["sleep", "600"])
        self.addCleanup(owner.wait)
        self.addCleanup(owner.kill)
        rehearsal.arm_worker_stop(camera, owner.pid)
        (camera / "from").write_text("x", encoding="ascii")
        env = dict([rehearsal.lock_environment(camera)])
        env["PATH"] = f"{camera / rehearsal.STOP_DIR}:{rehearsal.SAFE_PATH}"
        worker = subprocess.Popen(
            ["sh", "-c", "mv from other && mv other to/etc/ld.so.preload; echo on"],
            cwd=camera,
            env=env,
            stdout=subprocess.PIPE,
        )
        self.addCleanup(worker.communicate)
        self.addCleanup(worker.kill)
        _, status = os.waitpid(worker.pid, os.WUNTRACED)
        self.assertTrue(os.WIFSTOPPED(status), status)
        # Any other mv went through to the host's, and the stopped worker can be found.
        self.assertTrue((camera / "other").is_file())
        self.assertIn(worker.pid, rehearsal.exec_processes(camera))
        self.assertEqual(rehearsal.exec_processes(self.out / "cam"), [])
        owner.kill()
        owner.wait()
        out, _ = worker.communicate(timeout=30)
        self.assertEqual((worker.returncode, out), (-signal.SIGKILL, b""))

    def test_a_standalone_hook_is_refused_before_anything_runs(self) -> None:
        self.parts.hook = JOINT_HOOK + b"/usr/bin/im.elf\0"
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "joint-package", "/usr/bin/im.elf")
        self.assertRegex(text, r"\| backup-etc +\| NOT RUN +\|")

    def test_a_package_that_overfills_tmp_bt_fails_before_the_install(self) -> None:
        # The static guard's size, in the package that filled the emulated camera's /tmp_bt.
        self.parts.guard = b"G" * 620_732
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "tmp-bt-fit", "1048576")
        self.assertRegex(text, r"\| joint-package +\| PASS +\|")
        self.assertRegex(text, r"\| inert-install +\| NOT RUN +\|")

    @unittest.skipUnless(
        shutil.which("arm-linux-gnueabi-gcc"), "needs the ARM toolchain on PATH"
    )
    def test_the_real_build_fails_without_the_cameras_libc(self) -> None:
        dest = self.out / "run" / "build"
        dest.parent.mkdir()
        missing = str(self.out / "absent" / "libc-2.11.2.so")
        with (
            mock.patch.dict(os.environ, {"SPEC65_COMPACT_LIBC": missing}),
            self.assertRaisesRegex(
                rehearsal.StepFailed, f"MLV2_COMPACT_LIBC.*{missing}"
            ),
        ):
            rehearsal.RealParts(self.out).build(dest)
        self.assertFalse(dest.exists())

    def test_a_failed_shim_check_fails_the_run(self) -> None:
        self.parts.shim_lines[0] = self.parts.shim_lines[0].replace("PASS", "FAIL")
        rc, text = self.rehearse()
        self.assert_failed_at(
            rc, text, "wifisync-shim", "sd_autostart_cfg_missing_refused"
        )

    def test_a_missing_unicorn_scenario_fails_the_run(self) -> None:
        self.parts.unicorn_lines = ["ALL SCENARIOS PASSED"]
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "unicorn-auto-on", "Scenario 26")

    def test_uncommitted_changes_fail_the_run(self) -> None:
        self.parts.dirty = (" M tools/native_camera/mlv2/sd_boot_ilce6400.sh",)
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "source", "sd_boot_ilce6400.sh")

    def test_a_crash_writes_a_dated_fail_and_retires_an_older_pass(self) -> None:
        old = self.out / "result-2026-12-01.md"
        old.write_text("# old\n\nVerdict: PASS\n", encoding="utf-8")
        self.parts.extract_error = OSError("no such image")
        rc, text = self.rehearse()
        self.assert_failed_at(rc, text, "trees", "no such image")
        self.assertEqual([p.name for p in self.out.glob("result-*.md")], [RESULT])
        (kept,) = (self.out / "superseded").iterdir()
        self.assertTrue(kept.read_text(encoding="utf-8").startswith("SUPERSEDED"))

    def test_an_interrupted_run_leaves_a_fail_not_the_earlier_pass(self) -> None:
        (self.out / RESULT).write_text("Verdict: PASS\n", encoding="utf-8")
        self.parts.extract_error = KeyboardInterrupt()
        with self.assertRaises(KeyboardInterrupt):
            self.rehearse()
        self.assertIn("Verdict: FAIL", self.result())
        self.assertNotIn("Verdict: PASS", self.result())

    def fake_exec(self, camera: Path, command: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            rc = rehearsal.main(["fake-debugger", str(camera), "exec", command])
        return rc, out.getvalue()

    def test_the_fake_debugger_keeps_the_lock_and_runs_only_known_commands(
        self,
    ) -> None:
        camera = self.out / "camera"
        (camera / "tmp_bt").mkdir(parents=True)
        nonce, other = "a" * 32, "b" * 32
        lock = camera / "tmp_bt/a6400_sdboot.lock"
        rc, text = self.fake_exec(camera, installer.stage_command(nonce))
        self.assertEqual((rc, text), (0, f"{installer.STAGE_TAG}:{nonce}:OK\n"))
        self.assertEqual((lock / "nonce").read_text(encoding="ascii"), nonce + "\n")
        # A second run gets the lock's refusal, not a stage folder.
        _, text = self.fake_exec(camera, installer.stage_command(other))
        self.assertTrue(text.endswith(installer.LOCKED_TAG + "\n"), text)
        self.assertFalse((camera / f"tmp/jiritsu/sdboot_{other}_stage").exists())
        unlock = installer.unlock_command(nonce, claimed=False)
        for unknown in (f"rm -rf {installer.LOCK_PATH}", f"{unlock} ; echo {nonce}"):
            with self.subTest(command=unknown):
                rc, text = self.fake_exec(camera, unknown)
                self.assertEqual(rc, 1)
                self.assertIn("refuses exec", text)
                self.assertTrue((lock / "nonce").is_file())
        rc, text = self.fake_exec(camera, unlock)
        self.assertEqual((rc, text), (0, f"{installer.UNLOCK_TAG}:{nonce}:OK\n"))
        self.assertEqual(list((camera / "tmp_bt").iterdir()), [])

    def test_the_hook_model_launches_only_when_the_marker_lookup_gives_enoent(
        self,
    ) -> None:
        camera = self.out / "camera"
        (camera / "setting").mkdir(parents=True)
        (camera / "etc").mkdir()
        (camera / "etc/ld.so.preload").write_bytes(DEBUGGER_LINE + HOOK_LINE)
        for name in (installer.HOOK_NAME, installer.SCRIPT_NAME):
            (camera / "setting" / name).write_bytes(b"x")
        marker = camera / "setting/disable_sd_boot"
        self.assertTrue(rehearsal.hook_would_launch(camera))
        marker.write_bytes(b"1\n")
        self.assertFalse(rehearsal.hook_would_launch(camera))
        # A lookup this PC really fails with ELOOP: no marker was found, and still no launch.
        marker.unlink()
        marker.symlink_to(marker.name)
        with self.assertRaises(OSError) as caught:
            os.stat(marker)
        self.assertEqual(caught.exception.errno, errno.ELOOP)
        self.assertFalse(rehearsal.hook_would_launch(camera))
        marker.unlink()
        # The errors a damaged or unreadable /setting gives, for the marker's lookup alone.
        real_stat = os.stat
        lookups: list[int] = []

        def failing_stat(code: int) -> Callable[..., os.stat_result]:
            def stat(path: Path, **kwargs: bool) -> os.stat_result:
                if path == marker:
                    lookups.append(code)
                    raise OSError(code, os.strerror(code))
                return real_stat(path, **kwargs)

            return stat

        for code, launches in (
            (errno.EIO, False),
            (errno.EACCES, False),
            (errno.ENOTDIR, False),
            (errno.ENOENT, True),
        ):
            with (
                self.subTest(errno=errno.errorcode[code]),
                mock.patch("os.stat", failing_stat(code)),
            ):
                self.assertIs(rehearsal.hook_would_launch(camera), launches)
                self.assertEqual(lookups[-1:], [code])

    def test_out_under_tmp_or_tracked_folders_is_refused(self) -> None:
        for bad in ("/tmp/rehearsal", str(PROJECT_ROOT / "docs" / "rehearsal")):
            with self.subTest(out=bad), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(rehearsal.main(["--out", bad], parts=self.parts), 2)
                self.assertFalse(Path(bad).exists())


if __name__ == "__main__":
    unittest.main()
