"""ILCE-6400 joint install and exit (a6400-wifi #73)."""

import tempfile
import unittest
from pathlib import Path
from unittest import mock

from project_paths import PROJECT_ROOT
from tests.mlv2_sd_boot_harness import GUARD_FREEZE_93, GUARD_FREEZE_95, GUARD_INSTALLED, SdBootRig
from tests.test_mlv2_sd_boot_ilce6400 import _run_build, _smod_v2, _write_core_build
from tools.research import package_mlv2_sd

WORKER = PROJECT_ROOT / "tools/native_camera/mlv2/sd_boot_ilce6400_install_exit.sh"


class InstallExitTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.rig = SdBootRig(self.root, worker=WORKER, clear_secs=60)

    def test_success_leaves_mods_active_without_card_polling(self):
        boot = self.rig.boot(im_exit_at=None, card_removed_at=3)
        self.assertEqual((boot.rc, boot.stderr), (0, ""))
        self.assertIn("MLV2_SD_INSTALLED", boot.receipt)
        self.assertEqual(boot.reader_calls, (("reader",), ("reader", "--present"), ("reader", "--present")))
        self.assertEqual({p.name for p in boot.dirs.stage.iterdir()}, {"receipt", "core.bin", "sd-managed"})
        self.assertTrue(any(boot.dirs.mods.glob("*.mod")))
        self.assertEqual([c for c in boot.busybox_calls if c[0] == "sleep"], [("sleep", "60")])
        self.assertEqual(boot.busybox_calls.count(("sync",)), 1)
        self.assertEqual(self.rig.strikes_path.read_text(), "0\n")

    def test_two_early_losses_stop_the_next_install(self):
        self.assertTrue(self.rig.boot(im_exit_at=5).installed)
        self.assertTrue(self.rig.boot(im_exit_at=None, im_pid_reused_at=5).installed)
        self.assertFalse(self.rig.boot(im_exit_at=None).installed)
        self.assertEqual(self.rig.strikes_path.read_text(), "2\n")

    def test_retry_after_clean_detach_still_exits_enabled(self):
        boot = self.rig.boot(im_exit_at=None, guard_installs=(GUARD_FREEZE_93, GUARD_INSTALLED))
        self.assertEqual(boot.guard_calls.count(("guard", "install", "mlv2.req")), 2)
        self.assertEqual(len(boot.reader_calls), 4)
        self.assertFalse((boot.dirs.stage / "sd-disabled").exists())
        self.assertEqual(self.rig.strikes_path.read_text(), "0\n")

    def test_build_refuses_standalone_and_diagnostics(self):
        for extra in ({}, {"MLV2_ILCE6400_STOP_ONLY": "1"}, {"MLV2_ILCE6400_PATCH_EXIT": "1"}):
            env = {"MLV2_ILCE6400_INSTALL_EXIT": "1", **extra}
            if extra:
                env["MLV2_ILCE6400_FORM"] = "joint"
            result = _run_build(self.root / "out", "--target", "ilce_6400", env=env)
            self.assertEqual(result.returncode, 2)
            self.assertIn("MLV2_ILCE6400_INSTALL_EXIT", result.stderr)

    def test_failed_guard_disables_and_keeps_strike(self):
        boot = self.rig.boot(guard_installs=(GUARD_FREEZE_95,))
        self.assertNotEqual(boot.rc, 0)
        self.assertTrue((boot.dirs.stage / "sd-disabled").exists())
        self.assertEqual(self.rig.strikes_path.read_text(), "1\n")

    def test_only_shipped_joint_archive_can_select_worker(self):
        build = self.root / "build"
        build.mkdir()
        _write_core_build(build)
        mod = self.root / "auto.mod"
        mod.write_bytes(_smod_v2("WiFiSync", 8))
        package = package_mlv2_sd.build_mlv2_sd_package
        for kwargs in ({}, {"wifisync_auto_on": mod}, {"wifisync_auto_on": mod, "patch_exit": True}):
            with self.assertRaises(ValueError):
                package(build, install_exit=True, **kwargs)
        normal = package(build, wifisync_auto_on=mod)
        with mock.patch.object(package_mlv2_sd, "SHIPPED_JOINT_TAR_SHA256", normal["tar_sha256"]):
            result = package(build, wifisync_auto_on=mod, install_exit=True)
        script = Path(result["script_path"]).read_bytes()
        self.assertLessEqual(len(script), 16000)
        self.assertEqual(script.split(b"\n", 2)[2], WORKER.read_bytes().split(b"\n", 1)[1])
