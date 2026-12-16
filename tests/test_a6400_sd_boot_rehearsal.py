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
import struct
import subprocess
import sys
import tempfile
import time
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
# Stand-ins for the debugger's two pinned files, and what makes a process take them for the pinned ones.
DEBUGGER_FILES = {
    installer.DEBUGGER_PRELOAD_ENTRY: b"\x7fELF launcher",
    installer.DEBUGGER_EXE: b"\x7fELF daemon",
}
PINS = {path: installer.sha256_bytes(data) for path, data in DEBUGGER_FILES.items()}
SET_PINS = (
    "from tools.research import a6400_sd_boot_install as m\n"
    f"m.DEBUGGER_PINS.update({PINS!r})\n"
)
FAKE_DEBUGGER = (
    f"{SET_PINS}import sys\nfrom tools.research import a6400_sd_boot_rehearsal as r\n"
    "raise SystemExit(r.main(['fake-debugger', *sys.argv[1:]]))\n"
)
NEED = ("sh", "sha1sum", "sha256sum", "cut", "tar", "cmp", "dd", "grep", "flock")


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
            for remote, data in DEBUGGER_FILES.items():
                (setting / Path(remote).name).write_bytes(data)
        if self.preload is not None:
            (etc / "ld.so.preload").write_bytes(self.preload)
        return ["synthetic trees"]

    def debugger(self) -> dict[str, bytes]:
        return DEBUGGER_FILES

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
        self.enterContext(mock.patch.dict(installer.DEBUGGER_PINS, PINS))
        self.enterContext(
            mock.patch.object(
                rehearsal.Rehearsal,
                "prefix",
                lambda _, camera: [sys.executable, "-c", FAKE_DEBUGGER, str(camera)],
            )
        )

    def rehearse(self, patch: str = "", *, held: bool = False) -> tuple[int, str]:
        """Rehearse with an installer that runs ``patch`` on its own module ``m`` before ``main()``.

        It also waits 15 seconds for a worker's receipt, not 180: one step lets that time run out. The three
        steps that hold a worker take long, so they do nothing unless the test is about them (``held``).
        """
        code = (
            f"{SET_PINS}"
            "m.wait_for_done.__kwdefaults__.update(timeout=15.0, interval=0.5)\n"
            f"{patch}\nraise SystemExit(m.main())\n"
        )
        out = io.StringIO()
        steps = ("killed_shell", "killed_before_sync", "late_worker")
        skipped = {} if held else dict.fromkeys(steps, lambda _: ["left out"])
        with (
            mock.patch.multiple(rehearsal.Rehearsal, **skipped)
            if skipped
            else contextlib.nullcontext(),
            mock.patch.object(
                rehearsal, "INSTALLER_COMMAND", (sys.executable, "-c", code)
            ),
            contextlib.redirect_stdout(out),
            contextlib.redirect_stderr(out),
        ):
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
        rc, text = self.rehearse(held=True)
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
        # Every damaged preload was repaired, and the result says so.
        for kind in ("empty", "missing", "near-copy", "cut-name", "random-bytes"):
            self.assertIn(f"{kind} preload: uninstall refused with exit 2", text)
            self.assertIn(
                f"after the repair of the {kind} preload: `{DEBUGGER_LINE!r}`", text
            )
            repaired = self.run_dir() / f"camera-preload-{kind}/etc/ld.so.preload"
            self.assertEqual(repaired.read_bytes(), DEBUGGER_LINE)
        for count in (1, 2):
            self.assertIn(f"the loader's {count} warning(s) came before", text)
        self.assertIn("disable_usb_debug there: install exited 2", text)
        # Each killed or late worker had its own camera, and nothing of it is left.
        self.assertIn("uninstall exited 0 and the next install exited 0", text)
        self.assertIn("the install ended at its own time limit with exit 4", text)
        self.assertIn("the old worker then ran, stopped with run_not_open", text)
        cameras = {path.name: path for path in self.run_dir().glob("camera*")}
        for name in ("killed-shell", "killed-before-sync", "late-worker"):
            self.assertIn(f"camera-{name}", cameras)
        for camera in cameras.values():
            self.assertFalse((camera / rehearsal.HOLD_DIR).exists(), camera)
            self.assertEqual(list((camera / "etc").glob("*.sdboot_*")), [])
        self.assert_no_worker_left()
        # The result keeps what ran apart from what did not, and the hook is on the second list.
        ran, modelled = text.partition("## What ran")[2].split(
            "## What is only modelled"
        )
        self.assertIn("real flock calls", ran)
        self.assertNotIn("hook", ran)
        self.assertIn("the built ARM library never ran", modelled)
        # The images lacked the debugger's pieces, so the result says they were added.
        for name in ("a6400_usb_debugd.elf", "usb_debug_launcher.so", "ld.so.preload"):
            self.assertRegex(text, rf"added .*{name}")
        # The installer's own files moved out of the checkout into the run folder.
        self.assertTrue(
            (self.run_dir() / "installer/backup/backup-receipt.json").is_file()
        )

    def test_debugger_files_already_in_the_images_are_kept_byte_for_byte(self) -> None:
        self.parts.debugger_files = True
        self.parts.preload = b"\n/setting/usb_debug_launcher.so\n\n"
        rc, text = self.rehearse()
        self.assertEqual(rc, 0, text)
        self.assertNotRegex(text, r"added .*usb_debug")
        camera = self.run_dir() / "camera"
        # An uninstall leaves the debugger's line alone; the blank lines stay in the backup.
        self.assertEqual((camera / "etc/ld.so.preload").read_bytes(), DEBUGGER_LINE)
        self.assertEqual(
            (camera / "etc/ld.so.preload.stock_bak").read_bytes(), self.parts.preload
        )
        self.assertEqual(
            (camera / "setting/a6400_usb_debugd.elf").read_bytes(),
            DEBUGGER_FILES[installer.DEBUGGER_EXE],
        )

    def test_only_the_pinned_debugger_files_go_into_the_trees(self) -> None:
        parts = rehearsal.RealParts(self.out, self.out)
        names = (installer.DEFAULT_PAYLOAD_LAUNCHER, installer.DEFAULT_PAYLOAD_DAEMON)
        for name, data in zip(names, DEBUGGER_FILES.values()):
            with self.assertRaisesRegex(rehearsal.StepFailed, "--debugger-root"):
                parts.debugger()
            (self.out / name).parent.mkdir(parents=True, exist_ok=True)
            (self.out / name).write_bytes(data)
        self.assertEqual(parts.debugger(), DEBUGGER_FILES)
        (self.out / names[1]).write_bytes(b"\x7fELF other")
        with self.assertRaisesRegex(rehearsal.StepFailed, "--debugger-root"):
            parts.debugger()

    def test_an_installer_that_passes_over_a_debugger_not_ready_fails(self) -> None:
        for name, patch, why in (
            (
                "the install starts",
                (
                    "real = m._stage_and_launch\n"
                    "def stage(*a, **kw):\n"
                    "    real(*a, **{**kw, 'check_debugger': False})\n"
                    "m._stage_and_launch = stage"
                ),
                "install exited 4, not 2 with",
            ),
            (
                "the closing answer is not looked at",
                (
                    "real = m.close_run\n"
                    "def close(*a):\n"
                    "    try:\n"
                    "        real(*a)\n"
                    "    except m.StateUnknown:\n"
                    "        pass\n"
                    "m.close_run = close"
                ),
                "uninstall exited 0, not 4 with",
            ),
        ):
            with self.subTest(installer=name):
                shutil.rmtree(self.out)
                self.out.mkdir()
                rc, text = self.rehearse(patch)
                self.assert_failed_at(rc, text, "debugger-not-ready", why)
                self.assertRegex(text, r"\| uninstall +\| NOT RUN +\|")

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

    def test_a_broken_refusal_or_repair_of_a_damaged_preload_fails(self) -> None:
        refusal = (
            "real = m.run_uninstall\n"
            "def run(session, *, nonce, uploads):\n"
            "    try:\n"
            "        return real(session, nonce=nonce, uploads=uploads)\n"
            "    except m.Refused as exc:\n"
            "        if 'repair-preload' in str(exc): {}\n"
            "        raise\n"
            "m.run_uninstall = run"
        )
        # A run that did nothing cannot pass the closing exec, so these leave that out too.
        no_close = "    m.close_run = lambda *a: None\n"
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
                refusal.format("session.exec(m.stage_command(nonce, None, 64))"),
                "the refused uninstall used ['exec'",
            ),
            (
                "uninstall takes a near copy of the hook's line",
                (
                    "real = m.preload_install_problems\n"
                    "m.preload_install_problems = lambda data: "
                    "[p for p in real(data) if 'other entries' not in p]"
                ),
                "near-copy preload: uninstall exited 0, not 2 with",
            ),
            (
                "repair reports success and does nothing",
                (
                    "def run(*a, **kw):\n"
                    f"{no_close}"
                    "    return {'status': 'preload_repaired'}\n"
                    "m.run_repair_preload = run"
                ),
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
                    "    if session.read_or_none(m.PRELOAD_PATH, 'look') is not None:\n"
                    "        return real(session, **kw)\n"
                    f"{no_close}"
                    "    return {'status': 'preload_repaired'}\n"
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
                    "    hook = session.read_or_none(m.COMPANION_DESTS['hook'], 'look-hook', 1)\n"
                    "    after_repair = data == b'/setting/usb_debug_launcher.so\\n' and hook\n"
                    "    if not after_repair:\n"
                    "        return real(session, **kw)\n"
                    f"{no_close}"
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
            (
                "a loader warning counts as an unknown answer",
                "m.split_loader_warnings = lambda output: ([], output)",
                "cut-name preload: repair-preload exited 3",
            ),
            (
                "the loader warnings are not in the record",
                (
                    "real = m.split_loader_warnings\n"
                    "m.split_loader_warnings = lambda output: ([], real(output)[1])"
                ),
                "cut-name preload: repair-preload recorded []",
            ),
        ):
            with self.subTest(installer=name):
                shutil.rmtree(self.out)
                self.out.mkdir()
                rc, text = self.rehearse(patch)
                self.assert_failed_at(rc, text, "damaged-preload", why)
                self.assertRegex(text, r"\| uninstall +\| NOT RUN +\|")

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

    def test_an_installer_that_mishandles_a_killed_or_late_worker_fails(self) -> None:
        # Each edits one line of the install worker.
        worker = (
            "real = m.build_worker_script\n"
            "def build(**kw):\n"
            "    data = real(**kw)\n"
            "    if kw['mode'] != 'install': return data\n"
            "    assert data.count({0}) == 1\n"
            "    return data.replace({0}, {1})\n"
            "m.build_worker_script = build"
        )
        marker_first = "b'\\npublish_marker\\ninstall_one \"$stage_hook\"'"
        not_open = "b'|| stop \"run_not_open\"'"
        unsaid = (
            "m.print = lambda *a, **kw: print("
            "*(str(x).replace('{}', '') for x in a), **kw)"
        )
        for step, name, patch, why in (
            (
                "killed-shell",
                "the worker never reaches the rename",
                worker.format(marker_first, "b'\\nfail broken\\n'"),
                "before its worker came to the point where it is held",
            ),
            (
                "killed-shell",
                "an interrupted install reports a plain failure",
                "m.RC_UNKNOWN = 3",
                "the install exited 3, not 4",
            ),
            (
                "killed-shell",
                "an interrupted install does not name the recovery",
                unsaid.format("until it exits 0"),
                "the install exited 4, not 4 with",
            ),
            (
                "killed-shell",
                "the worker leaves out the marker",
                worker.format(marker_first, "b'\\ninstall_one \"$stage_hook\"'"),
                "/setting differs in",
            ),
            (
                "killed-shell",
                "the worker's mv does not hold the lock",
                worker.format(
                    "b'\\nrun_bb() { '",
                    'b\'\\nrun_bb() { if [ "$1" = mv ]; then "$@" 9>&-; return; fi; \'',
                ),
                "a second run (uninstall) exited 0 while a child",
            ),
            (
                "killed-shell",
                "the refusal does not say that nothing can force the lock",
                unsaid.format("nothing can force the lock"),
                "a second run (uninstall) exited 2 while a child",
            ),
            (
                "killed-shell",
                "the refused run tries twice",
                (
                    "real = m._stage_and_launch\n"
                    "def stage(session, nonce, *rest, **kw):\n"
                    "    try:\n"
                    "        real(session, nonce, *rest, **kw)\n"
                    "    except m.Refused:\n"
                    "        session.exec(m.stage_command(nonce, None, 64))\n"
                    "        raise\n"
                    "m._stage_and_launch = stage"
                ),
                "the refused uninstall used ['exec', 'exec']",
            ),
            (
                "killed-shell",
                "a run does not close its run file",
                "m.close_run = lambda *a: None",
                "the run file holds 'used",
            ),
            (
                "killed-before-sync",
                "files that match are taken for a finished run",
                (
                    "real = m.wait_for_done\n"
                    "def wait(*a):\n"
                    "    try:\n"
                    "        real(*a)\n"
                    "    except m.StateUnknown:\n"
                    "        m.close_run = lambda *a: None\n"
                    "m.wait_for_done = wait"
                ),
                "the install exited 0, not 4",
            ),
            (
                "late-worker",
                "a worker goes on without its authorization",
                worker.format(not_open, "b'|| : >\"$ETC_ROOT/late\"'"),
                "the late worker changed ['etc/late'",
            ),
            (
                "late-worker",
                "the late worker stops for a reason nobody can tell",
                worker.format(not_open, "b'|| exit 1'"),
                "the late worker said ''",
            ),
        ):
            with self.subTest(installer=name):
                shutil.rmtree(self.out)
                self.out.mkdir()
                rc, text = self.rehearse(patch, held=True)
                self.assert_failed_at(rc, text, step, why)
                self.assertRegex(text, r"\| inert-install +\| NOT RUN +\|")
                self.assert_no_worker_left()

    def test_a_held_worker_does_not_outlive_the_rehearsal(self) -> None:
        """Not even a killed rehearsal, whose own clean-up never runs, leaves one behind."""
        for number, stand_in in enumerate(
            (rehearsal.MV_WAITS_BEFORE, rehearsal.MV_WAITS_AFTER)
        ):
            with self.subTest(number):
                camera = self.out / f"camera-{number}"
                (camera / "to/etc").mkdir(parents=True)
                owner = subprocess.Popen(["sleep", "600"])
                self.addCleanup(owner.wait)
                self.addCleanup(owner.kill)
                rehearsal.hold_worker(camera, stand_in, owner.pid)
                (camera / "from").write_text("x", encoding="ascii")
                env = dict([rehearsal.worker_mark(camera)])
                env["PATH"] = f"{camera / rehearsal.HOLD_DIR}:{rehearsal.SAFE_PATH}"
                worker = subprocess.Popen(
                    [
                        "/bin/sh",
                        "-c",
                        "mv from other && mv other to/etc/ld.so.preload || echo stopped",
                    ],
                    cwd=camera,
                    env=env,
                    stdout=subprocess.PIPE,
                )
                self.addCleanup(worker.communicate)
                self.addCleanup(worker.kill)
                held = camera / rehearsal.HOLD_DIR / "held"
                deadline = time.monotonic() + 30
                while not held.exists():
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(0.02)
                # Any other mv went through to the host's, and the worker's shell is the one named.
                self.assertEqual(int(held.read_text(encoding="ascii")), worker.pid)
                self.assertIn(worker.pid, rehearsal.exec_processes(camera))
                self.assertEqual(rehearsal.exec_processes(self.out / "cam"), [])
                renamed = (camera / "to/etc/ld.so.preload").exists()
                self.assertEqual(
                    (renamed, (camera / "other").exists()), (number == 1, number == 0)
                )
                owner.kill()
                owner.wait()
                out, _ = worker.communicate(timeout=30)
                self.assertEqual(out, b"stopped\n")
                self.assertEqual(rehearsal.exec_processes(camera), [])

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
            rehearsal.RealParts(self.out, self.out).build(dest)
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

    def test_the_fake_loader_warns_by_the_cameras_rules(self) -> None:
        camera = self.out / "camera"
        for folder in ("tmp_bt", "setting", "etc"):
            (camera / folder).mkdir(parents=True)
        (camera / "setting/here.so").touch()
        (camera / rehearsal.MOUNTS).write_text(rehearsal.MOUNT_TABLE, encoding="ascii")
        preload = camera / "etc/ld.so.preload"
        for data, names in (
            (b"", []),
            (b"/setting/here.so\n", []),
            (b"/setting/here.so /setting/a:b\tc\n\n", [b"/setting/a", b"b", b"c"]),
            (b"a#b c\nd", [b"a", b"d"]),
            (b"a\0b c\nd\0e", [b"a", b"d"]),
            (b"'\r\xff\x0b", [b"'\r\xff\x0b"]),
        ):
            with self.subTest(data):
                preload.write_bytes(data)
                self.assertEqual(
                    rehearsal.loader_warnings(camera),
                    b"".join(
                        b"ERROR: ld.so: object '" + name + b"' from /etc/ld.so.preload "
                        b"cannot be preloaded: ignored.\n"
                        for name in names
                    ),
                )
        # The shell's own warning comes first, its programs' after it, and a reply over one frame is cut.
        command = rehearsal.MARKER_REMOVE_COMMAND
        for size, cut in ((20, False), (900, True)):
            preload.write_bytes(b"x" * size)
            warning = rehearsal.loader_warnings(camera).decode("ascii")
            _, text = self.fake_exec(camera, command)
            self.assertTrue(text.startswith(warning * 2))
            self.assertEqual(text.endswith("\n[Output truncated]\n"), cut)
            self.assertEqual(text.endswith("\nMARKER_REMOVED\n"), not cut)

    def test_the_fake_debugger_keeps_the_lock_and_runs_only_known_commands(
        self,
    ) -> None:
        camera = self.out / "camera"
        (camera / "tmp_bt").mkdir(parents=True)
        (camera / "setting").mkdir()
        for remote, data in DEBUGGER_FILES.items():
            (camera / remote.lstrip("/")).write_bytes(data)
            (camera / remote.lstrip("/")).chmod(0o755)
        mounts = camera / rehearsal.MOUNTS
        nonce, other = "a" * 32, "b" * 32
        run_file = camera / installer.RUN_PATH.lstrip("/")
        folder = camera / installer.stage_paths(nonce)["dir"].lstrip("/")
        stage = installer.stage_command(nonce, None, 64)
        # Without the RAM disk in the mount table nothing is made, the lock file included.
        mounts.write_text("/dev/nflasha2 /setting vfat rw 0 0\n", encoding="ascii")
        for command, answer in (
            (stage, installer.NO_RAM_TAG),
            (rehearsal.MARKER_REMOVE_COMMAND, "NO_TMP_BT"),
        ):
            self.assertEqual(self.fake_exec(camera, command), (1, f"{answer}\n"))
        self.assertEqual(list((camera / "tmp_bt").iterdir()), [])
        mounts.write_text(rehearsal.MOUNT_TABLE, encoding="ascii")

        self.assertEqual(
            self.fake_exec(camera, stage), (0, f"{installer.STAGE_TAG}:{nonce}:OK\n")
        )
        opened = run_file.read_bytes()
        self.assertEqual(opened, f"open {nonce}\n".encode("ascii"))
        # The run file moved on after the other run read it; then another process holds the lock.
        marker = camera / "setting/disable_sd_boot"
        marker.touch()
        lock = str(camera / installer.LOCK_PATH.lstrip("/"))
        stale = installer.stage_command(other, b"closed\n", 4096)
        fresh = installer.stage_command(other, opened, 64)
        self.assertEqual(self.fake_exec(camera, stale), (1, f"{installer.MOVED_TAG}\n"))
        with open(lock, "ab") as handle:
            subprocess.run(["flock", "-n", "0"], stdin=handle, check=True)
            for command, answer in (
                (fresh, installer.LOCKED_TAG),
                (installer.close_command(nonce, "INSTALLED"), installer.LOCKED_TAG),
                *((line, "LOCK_HELD") for line in rehearsal.RUNBOOK_COMMANDS),
            ):
                self.assertEqual(self.fake_exec(camera, command), (1, f"{answer}\n"))
        for unknown in (
            f"rm -rf {installer.RUN_ROOT}",
            f"{fresh} ; echo {nonce}",
            fresh.replace("count=64", "count=64x"),
            installer.close_command(nonce, "CLOSED"),
            installer.launch_command("/setting/worker.sh", nonce),
            installer.locked_command(f"echo closed {nonce} > {installer.RUN_PATH}"),
        ):
            with self.subTest(command=unknown):
                rc, text = self.fake_exec(camera, unknown)
                self.assertEqual(rc, 1)
                self.assertIn("refuses exec", text)
        self.assertEqual(run_file.read_bytes(), opened)
        self.assertTrue(folder.is_dir())
        self.assertTrue(marker.exists())
        # The lock is free again.
        self.assertEqual(
            self.fake_exec(camera, rehearsal.MARKER_REMOVE_COMMAND),
            (0, "MARKER_REMOVED\n"),
        )
        self.assertFalse(marker.exists())
        self.assertEqual(run_file.read_bytes(), b"manual marker\n")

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
