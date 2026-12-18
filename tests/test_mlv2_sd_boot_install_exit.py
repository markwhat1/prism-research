"""Tests for the install-exit worker and its package, the fix for markwhat1/a6400-wifi#73.

The worker is the shipped one up to the end of the guard install, line for line except as the first test
lists, so what tests/test_mlv2_sd_boot_strikes.py shows for that part holds here too.
"""

from __future__ import annotations

import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from project_paths import PROJECT_ROOT
from tests.mlv2_sd_boot_harness import (
    BOOT_LOG,
    GUARD_FREEZE_93,
    GUARD_FREEZE_95,
    OUTCOMES,
    SETTING_WRITES,
    STRIKES,
    WORKER,
    BootResult,
    SdBootRig,
)
from tests.test_mlv2_sd_boot_ilce6400 import (
    JOINT_MEMBERS,
    _run_build,
    _smod_v2,
    _tar_members,
    _write_core_build,
)
from tools.research import package_mlv2_sd

INSTALL_EXIT = (
    PROJECT_ROOT / "tools/native_camera/mlv2/sd_boot_ilce6400_install_exit.sh"
)
# What the menu code must find for the mods to be ON: sd-managed and core.bin, no sd-disabled.
MODS_ON = {"core.bin", "receipt", "sd-managed"}
MODS_OFF = MODS_ON | {"sd-disabled"}
MOD_FILES = {"MenuTouchFull.mod", "ModsTabIcon.rle"}
INSTALLED = "MLV2_SD_INSTALLED"
CLEARED = "MLV2_SD_STRIKES_CLEARED"


def names(path: Path) -> set[str]:
    return {p.name for p in path.iterdir()}


class InstallExitWorkerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.rig = self.new_rig("rig")

    def new_rig(self, name: str) -> SdBootRig:
        return SdBootRig(self.tmp / name, worker=INSTALL_EXIT, clear_secs=6)

    def boot(self, rig: SdBootRig | None = None, **plan: object) -> BootResult:
        result = (rig or self.rig).boot(**plan)
        self.assertFalse(result.clock_limit_hit)
        self.assertLessEqual(result.setting_changes, SETTING_WRITES)
        self.assertEqual(result.etc_changes, frozenset())
        return result

    def words(self, rig: SdBootRig, result: BootResult) -> list[str]:
        return [
            line.split(" ")[1]
            for line in rig.log_lines()
            if line.startswith(result.boot_id)
        ]

    def test_same_as_the_shipped_worker_before_the_install(self) -> None:
        # From the first command to the good install, only these lines differ.
        shipped, ours = (
            path.read_text(encoding="ascii").partition("\nset -eu\n")[2]
            for path in (WORKER, INSTALL_EXIT)
        )
        shipped = shipped.partition("installed_at=")[0]
        ours = ours.partition("installed=1\n")[0]
        uptime = shipped[
            shipped.index("# Whole seconds since boot.\n") : shipped.index(
                "# Start time of process $1"
            )
        ]
        for old, new in (
            (uptime, ""),
            (
                "guard_started=0\n# 1 from",
                (
                    "guard_started=0\n# 1 once the guard has installed the patches: "
                    "from then on no exit switches the mods off.\ninstalled=0\n# 1 from"
                ),
            ),
            (
                '        : > "$stage/sd-disabled"\n',
                '        if [ "$installed" -eq 0 ]; then : > "$stage/sd-disabled"; fi\n',
            ),
        ):
            self.assertEqual(shipped.count(old), 1, old)
            shipped = shipped.replace(old, new)
        self.assertEqual(ours, shipped)

    def test_nothing_after_the_install_can_read_the_card_or_loop(self) -> None:
        # The shell could open the device itself, which no stand-in would see.
        after = INSTALL_EXIT.read_text(encoding="ascii").split("\ninstalled=1\n")[1]
        for word in ("reader", "card_dev", "mmca", "while", "until", "for "):
            self.assertNotIn(word, after)

    def test_a_good_start_ends_with_the_mods_on(self) -> None:
        # im.elf never exits here, so the worker can only end by itself.
        boot = self.boot(im_exit_at=None)
        self.assertEqual((boot.rc, boot.stderr), (0, ""))
        self.assertEqual(names(boot.dirs.stage), MODS_ON)
        self.assertEqual(names(boot.dirs.mods), MOD_FILES)
        self.assertEqual(self.words(self.rig, boot), [INSTALLED, CLEARED])
        self.assertEqual(self.rig.strikes(), b"0\n")
        self.assertEqual(boot.setting_changes, {STRIKES, BOOT_LOG})
        # One wait of the clear interval, and nothing else after it.
        self.assertEqual(boot.uptime_end, 20 + 6)
        self.assertEqual(
            boot.reader_calls,
            (("reader",), ("reader", "--present"), ("reader", "--present")),
        )

    def test_one_proc_look_and_one_sync_after_the_install(self) -> None:
        boot = self.boot(im_exit_at=None)
        calls = boot.busybox_calls
        after = calls[calls.index(("rm", "-f", "card.tar", "guard", "mlv2.req")) :]
        self.assertEqual([c for c in after if c[0] == "sleep"], [("sleep", "6")])
        self.assertEqual(after.count(("sync",)), 1)
        proc = str(boot.dirs.proc)
        self.assertEqual(
            [c for c in after if any(proc in a for a in c)],
            [("cat", f"{proc}/321/stat")],
        )
        dev = str(boot.dirs.dev)
        self.assertFalse(
            [c for c in after if any(dev in a or a.endswith("reader") for a in c)]
        )

    def test_the_mods_stay_on_whatever_fails_after_the_install(self) -> None:
        # (name, plan, strikes after, outcomes).
        for name, plan, strikes, outcomes in (
            ("im.elf gone", {"im_exit_at": 3}, b"1\n", [INSTALLED]),
            ("pid reused", {"im_pid_reused_at": 3}, b"1\n", [INSTALLED]),
            (
                "delete",
                {"fail": ((0, "rm -f card.tar guard *"),)},
                b"0\n",
                [INSTALLED, CLEARED],
            ),
            ("wait", {"fail": ((0, "sleep 6"),)}, b"1\n", [INSTALLED]),
            ("clear's sync", {"fail": ((1, "sync"),)}, b"0\n", [INSTALLED]),
            ("card pulled", {"card_removed_at": 1}, b"0\n", [INSTALLED, CLEARED]),
        ):
            with self.subTest(name):
                rig = self.new_rig(re.sub(r"\W", "_", name))
                boot = self.boot(rig, **{"im_exit_at": None, **plan})
                self.assertEqual(boot.rc, 0)
                self.assertEqual(names(boot.dirs.stage), MODS_ON)
                self.assertEqual(names(boot.dirs.mods), MOD_FILES)
                self.assertEqual(rig.strikes(), strikes)
                self.assertEqual(self.words(rig, boot), outcomes)

    def test_a_failed_install_ends_with_the_mods_off(self) -> None:
        for name, plan, outcomes in (
            (
                "failed",
                {"guard_installs": (GUARD_FREEZE_95,)},
                ["MLV2_SD_GUARD_FAILED"],
            ),
            (
                "failed_twice",
                {"guard_installs": (GUARD_FREEZE_93,)},
                ["MLV2_SD_GUARD_RETRY", "MLV2_SD_GUARD_FAILED"],
            ),
            (
                "card_gone_before_the_retry",
                {"guard_installs": (GUARD_FREEZE_93,), "card_removed_at": 1},
                ["MLV2_SD_PACKAGE_UNAVAILABLE"],
            ),
        ):
            with self.subTest(name):
                rig = self.new_rig(name)
                boot = self.boot(rig, im_exit_at=None, **plan)
                self.assertEqual(names(boot.dirs.stage), MODS_OFF)
                self.assertEqual(rig.strikes(), b"1\n")
                self.assertEqual(self.words(rig, boot), outcomes)

    def test_a_start_that_dies_in_the_wait_counts_and_a_good_one_resets(self) -> None:
        self.boot(im_exit_at=3)
        self.assertEqual(self.rig.strikes(), b"1\n")
        self.boot(im_exit_at=None)
        self.assertEqual(self.rig.strikes(), b"0\n")
        for strikes in (b"1\n", b"2\n"):
            self.assertTrue(self.boot(im_exit_at=3).installed)
            self.assertEqual(self.rig.strikes(), strikes)
        third = self.boot(im_exit_at=None)
        self.assertFalse(third.installed)
        self.assertEqual(self.words(self.rig, third), ["MLV2_SD_STRIKE_STOP"])

    def test_outcomes_are_the_shipped_ones_without_the_reactivation(self) -> None:
        logged = re.findall(
            r"^[^#\n]*\bsd_log (\S+?);?(?:\s|$)",
            INSTALL_EXIT.read_text(encoding="ascii"),
            re.MULTILINE,
        )
        self.assertEqual(set(logged), set(OUTCOMES) - {"MLV2_SD_REACTIVATED"})

    def test_real_clear_interval(self) -> None:
        # The camera starts the worker without host mode, so this is the wait there.
        text = INSTALL_EXIT.read_text(encoding="ascii")
        self.assertEqual(text.count("\nclear_secs=60\n"), 1)


class InstallExitPackageTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def _package(self, **kwargs: object) -> dict[str, object]:
        if not (self.tmp / "companion").exists():
            _write_core_build(self.tmp)
        (self.tmp / "companion/mlv2_guard_compact.elf").write_bytes(b"G")
        auto_on = self.tmp / "auto-on.mod"
        auto_on.write_bytes(_smod_v2("WiFiSync", 8))
        return package_mlv2_sd.build_mlv2_sd_package(
            self.tmp, wifisync_auto_on=auto_on, **kwargs
        )  # type: ignore[arg-type]

    def test_package_is_the_shipped_archive_with_this_worker(self) -> None:
        shipped = self._package()
        tar = Path(str(shipped["tar_path"])).read_bytes()
        with mock.patch.object(
            package_mlv2_sd, "SHIPPED_JOINT_TAR_SHA256", shipped["tar_sha256"]
        ):
            res = self._package(install_exit=True)
        path = Path(str(res["tar_path"]))
        self.assertEqual(path.read_bytes(), tar)
        self.assertEqual(list(_tar_members(path)), JOINT_MEMBERS)
        text = Path(str(res["script_path"])).read_text(encoding="ascii")
        lines = text.split("\n")
        self.assertRegex(lines[1], r"^set -- [0-9a-f]{40}$")
        del lines[1]
        self.assertEqual("\n".join(lines), INSTALL_EXIT.read_text(encoding="ascii"))
        self.assertLessEqual(len(text), 16000)

    def test_any_other_archive_is_refused_before_a_file_is_written(self) -> None:
        with self.assertRaisesRegex(
            ValueError, "install-exit package needs the shipped joint archive"
        ):
            self._package(install_exit=True)
        self.assertFalse((self.tmp / "card/MLV2.TAR").exists())
        self.assertFalse((self.tmp / "companion/mlv2_sd_boot.sh").exists())

    def test_other_forms_are_refused(self) -> None:
        for other in ("stop_only", "patch_exit"):
            with (
                self.subTest(other),
                self.assertRaisesRegex(ValueError, "exclude each other"),
            ):
                self._package(install_exit=True, **{other: True})
        with self.assertRaisesRegex(ValueError, "install-exit .* only as the joint"):
            package_mlv2_sd.build_mlv2_sd_package(self.tmp, install_exit=True)

    def test_build_switch_is_refused_outside_its_form(self) -> None:
        out = self.tmp / "out"
        joint = {"MLV2_ILCE6400_FORM": "joint"}
        for env in (
            {"MLV2_ILCE6400_INSTALL_EXIT": "1"},
            {"MLV2_ILCE6400_INSTALL_EXIT": "yes", **joint},
            {
                "MLV2_ILCE6400_INSTALL_EXIT": "1",
                "MLV2_ILCE6400_STOP_ONLY": "1",
                **joint,
            },
            {
                "MLV2_ILCE6400_INSTALL_EXIT": "1",
                "MLV2_ILCE6400_PATCH_EXIT": "1",
                **joint,
            },
        ):
            with self.subTest(env):
                res = _run_build(out, env={"PATH": os.environ["PATH"], **env})
                self.assertEqual(res.returncode, 2)
                self.assertIn("MLV2_ILCE6400_INSTALL_EXIT", res.stderr)
                self.assertFalse(out.exists())

    def test_posix_syntax(self) -> None:
        subprocess.run(["sh", "-n", str(INSTALL_EXIT)], check=True)


if __name__ == "__main__":
    unittest.main()
