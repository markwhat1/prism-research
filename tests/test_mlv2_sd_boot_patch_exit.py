"""Tests for the patch-exit diagnostic worker and its package (markwhat1/a6400-wifi#73).

The worker is the stop-only one plus the changes in CHANGES, so what
tests/test_mlv2_sd_boot_stop_only.py shows for the rest of it holds here too.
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
    GUARD_INSTALLED,
    STRIKES,
    BootPlan,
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
from tests.test_mlv2_sd_boot_stop_only import (
    CAP,
    STOP_ONLY,
    THREAD_LINES,
    THREADS,
    _many,
)
from tools.research import package_mlv2_sd

PATCH_EXIT = PROJECT_ROOT / "tools/native_camera/mlv2/sd_boot_ilce6400_patch_exit.sh"
RECORD = "mlv2_patch_exit.txt"
SHIPPED_TAR = "eb341b97f493333526413acea0b85bb7e46634ac0f485c1d93218c640d72b36b"
# One line as ml_log_to in mlv2_sys.h writes it.
CORE_LOAD = "core_load 0123abcd"
STAGE_FILES = "HOOKS files: core.bin part receipt sd-managed"
PLAN = BootPlan(
    im_threads=THREADS,
    im_exit_at=None,
    guard_installs=(GUARD_INSTALLED,),
    kernel_log="<6>[   30.1] one\n<6>[   31.2] two\n",
)
HOOKS_PART = """\
# core_load in the shim's RAM log: the hooks ran without a MENU press.
{
    echo "HOOKS files:" *
    if [ -e "$mods/mod_loader.log" ]; then
        "$bb" dd if="$mods/mod_loader.log" bs=2048 count=1 2>/dev/null && echo
    else
        echo "no mod_loader.log"
    fi
} > part || lost
put_part hooks 0
"""
ROOM = 'room=$((record_cap - $(size_of "$record") - 1024))\n'
# Every change from the stop-only worker below its header comment.
CHANGES = (
    ("record=$setting/mlv2_stop_only.txt\n", "record=$setting/mlv2_patch_exit.txt\n"),
    (
        (
            "    # 6: the check found less than 128 KiB free in /setting.\n"
            '    if [ "$rc" -eq 6 ]; then sd_log MLV2_SD_RECORD_NO_SPACE; '
            "else sd_log MLV2_SD_GUARD_CHECK_FAILED; fi\n"
        ),
        "    sd_log MLV2_SD_GUARD_CHECK_FAILED\n",
    ),
    ('echo "MLV2_STOP_ONLY 1 boot=', 'echo "MLV2_PATCH_EXIT 1 boot='),
    ("    sd_log MLV2_SD_STOP_ONLY\n", "    sd_log MLV2_SD_PATCHED\n"),
    (ROOM, HOOKS_PART + ROOM),
)


def patch_rig(root: Path, loader_log: str | None = None) -> SdBootRig:
    """A rig with this worker and strikes at 0. loader_log is what the shim logs once installed."""
    rig = SdBootRig(root, worker=PATCH_EXIT)
    rig.strikes_path.write_text("0\n", encoding="ascii")
    if loader_log is not None:
        source = rig.root / "loader.log"
        source.write_text(loader_log, encoding="ascii")
        guard = rig.bin / "guard"
        text = guard.read_text(encoding="ascii")
        case = "    install)\n"
        assert text.count(case) == 1
        copy = f'        cat "{source}" > "$MLV2_SD_HOST_MODS/mod_loader.log"\n'
        guard.write_text(text.replace(case, case + copy), encoding="ascii")
    return rig


def sections(rig: SdBootRig) -> dict[str, list[str]]:
    """The record by section: the first word, or SAMPLE and its label."""
    out: dict[str, list[str]] = {}
    for line in (rig.setting / RECORD).read_text(encoding="ascii").splitlines():
        m = re.match(
            r"(MLV2_PATCH_EXIT|GUARD|SAMPLE \w+|HOOKS|KERNEL|SKIPPED \w+|DONE|FAILED)\b",
            line,
        )
        if m:
            assert m.group(1) not in out, line
            out[m.group(1)] = []
        out[m.group(1) if m else list(out)[-1]].append(line)
    return out


class PatchExitWorkerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def words(self, rig: SdBootRig) -> list[str]:
        return [line.split(" ")[1] for line in rig.log_lines()]

    def assert_no_card_read_after_guard(self, boot: BootResult) -> None:
        # The reader's own calls: unpack, the check before the strike, the check before the guard.
        self.assertEqual(
            boot.reader_calls,
            (("reader",), ("reader", "--present"), ("reader", "--present")),
        )
        self.assertEqual(
            [c for c in boot.guard_calls if c[1] == "install"],
            [("guard", "install", "mlv2.req")],
        )
        calls = boot.busybox_calls
        last_reader = max(
            i for i, c in enumerate(calls) if any(a.endswith("/bin/reader") for a in c)
        )
        self.assertLess(
            last_reader, calls.index(("rm", "-f", "card.tar", "guard", "mlv2.req"))
        )
        dev = str(boot.dirs.dev)
        self.assertFalse([c for c in calls if any(dev in a for a in c)])
        # The shell could open the device itself, which no stand-in would see.
        after = PATCH_EXIT.read_text(encoding="ascii").split('"$guard" install')[1]
        for name in ("reader", "card_dev", "mmca"):
            self.assertNotIn(name, after)

    def test_only_the_listed_changes_from_the_stop_only_worker(self) -> None:
        bodies = []
        for path in (STOP_ONLY, PATCH_EXIT):
            header, mark, body = path.read_text(encoding="ascii").partition(
                "\nset -eu\n"
            )
            self.assertTrue(mark)
            for line in header.split("\n"):
                self.assertTrue(line.startswith("#"), line)
            bodies.append(body)
        want, got = bodies
        for old, new in CHANGES:
            self.assertEqual(want.count(old), 1, old)
            want = want.replace(old, new)
        self.assertEqual(got, want)

    def test_normal_path_records_everything_and_ends(self) -> None:
        rig = patch_rig(self.tmp)
        boot = rig.boot(PLAN)
        self.assertEqual((boot.rc, boot.stderr), (0, ""))
        self.assertFalse(boot.clock_limit_hit)
        sec = sections(rig)
        self.assertEqual(
            list(sec),
            [
                "MLV2_PATCH_EXIT",
                "GUARD",
                "SAMPLE baseline",
                "SAMPLE 5",
                "SAMPLE 30",
                "SAMPLE 90",
                "HOOKS",
                "KERNEL",
                "DONE",
            ],
        )
        self.assertEqual(
            sec["MLV2_PATCH_EXIT"],
            [
                (
                    f"MLV2_PATCH_EXIT 1 boot={boot.boot_id} pid=321 start=1500 "
                    "up_worker=20.00 up_header=20.00"
                )
            ],
        )
        self.assertEqual(
            sec["GUARD"],
            [
                "GUARD rc=0 up_before=20.00 up_after=20.00",
                *GUARD_INSTALLED.splitlines(),
            ],
        )
        for label, up in (("baseline", 20), ("5", 26), ("30", 51), ("90", 111)):
            self.assertEqual(
                sec[f"SAMPLE {label}"],
                [
                    f"SAMPLE {label} up={up}.00 im=same",
                    *THREAD_LINES,
                    "END threads=3 shdpnd=0",
                ],
            )
        # No sd-disabled yet: the hooks work as they do after a shipped install.
        self.assertEqual(sec["HOOKS"], [STAGE_FILES, "no mod_loader.log"])
        self.assertEqual(sec["KERNEL"][1:3], PLAN.kernel_log.splitlines())
        self.assertEqual(sec["DONE"], ["DONE up=111.00"])
        self.assertEqual(self.words(rig), ["MLV2_SD_PATCHED", "MLV2_SD_RECORD_DONE"])
        # The strike of this start is never cleared.
        self.assertEqual(rig.strikes(), b"1\n")
        self.assertEqual(boot.setting_changes, {RECORD, STRIKES, BOOT_LOG})
        self.assertEqual(boot.etc_changes, frozenset())
        self.assert_no_card_read_after_guard(boot)
        # What the patched menu code finds after the exit.
        self.assertEqual(
            {p.name for p in boot.dirs.stage.iterdir()},
            {"core.bin", "receipt", "sd-disabled", "sd-managed"},
        )

    def test_hooks_part_holds_the_start_of_the_loader_log(self) -> None:
        rig = patch_rig(self.tmp / "short", f"{CORE_LOAD}\nmod_on 00000001\n")
        boot = rig.boot(PLAN)
        self.assertEqual(boot.rc, 0)
        self.assertEqual(
            sections(rig)["HOOKS"], [STAGE_FILES, CORE_LOAD, "mod_on 00000001", ""]
        )
        self.assert_no_card_read_after_guard(boot)
        rig = patch_rig(self.tmp / "long", f"{CORE_LOAD}\n" + "x 00000000\n" * 6000)
        self.assertEqual(rig.boot(PLAN).rc, 0)
        sec = sections(rig)
        self.assertEqual(sec["HOOKS"][1], CORE_LOAD)
        self.assertLessEqual(sum(len(line) + 1 for line in sec["HOOKS"]), 2048 + 100)
        self.assertIn("DONE", sec)

    def test_a_lost_hooks_part_is_never_done(self) -> None:
        for name, log, fail in (
            ("read", CORE_LOAD, (0, "dd if=*/mod_loader.log *")),
            ("append", None, (5, "cat part")),
            ("sync", None, (6, "sync")),
        ):
            with self.subTest(name):
                rig = patch_rig(self.tmp / name, log)
                boot = rig.boot(PLAN, fail=(fail,))
                self.assertNotEqual(boot.rc, 0)
                self.assertEqual(
                    self.words(rig), ["MLV2_SD_PATCHED", "MLV2_SD_RECORD_FAILED"]
                )
                text = (rig.setting / RECORD).read_text(encoding="ascii")
                self.assertIn("SAMPLE 90", text)
                self.assertNotRegex(text, r"(?m)^DONE")

    def test_the_record_stays_under_the_cap_with_a_full_hooks_part(self) -> None:
        log = f"{CORE_LOAD}\n" + "x 00000000\n" * 6000
        kernel = ("k" * 79 + "\n") * 2000
        for name, count, wchan, done in (
            ("camera", 175, "osal_uipc_msg_receive", True),
            ("no 5 s", 200, "a_kernel_function_name_of_41_characters__", True),
            ("too many", 500, "a_kernel_function_name_of_41_characters__", False),
        ):
            with self.subTest(name):
                rig = patch_rig(self.tmp / name.replace(" ", "_"), log)
                boot = rig.boot(PLAN, im_threads=_many(count, wchan), kernel_log=kernel)
                self.assertLessEqual((rig.setting / RECORD).stat().st_size, CAP)
                sec = sections(rig)
                self.assertEqual(boot.rc == 0, done)
                self.assertEqual("DONE" in sec, done)
                if done:
                    self.assertEqual(sec["HOOKS"][1], CORE_LOAD)
                    for label in ("baseline", "30", "90"):
                        self.assertEqual(len(sec[f"SAMPLE {label}"]), count + 2)

    def test_guard_failure_is_recorded_and_sampled_without_a_retry(self) -> None:
        rig = patch_rig(self.tmp)
        boot = rig.boot(PLAN, guard_installs=(GUARD_FREEZE_93, GUARD_INSTALLED))
        self.assertEqual(boot.rc, 1)
        sec = sections(rig)
        self.assertEqual(
            sec["GUARD"],
            [
                "GUARD rc=1 up_before=20.00 up_after=20.00",
                *GUARD_FREEZE_93.splitlines(),
            ],
        )
        self.assertIn("SAMPLE 90", sec)
        self.assertEqual(
            self.words(rig), ["MLV2_SD_GUARD_FAILED", "MLV2_SD_RECORD_DONE"]
        )
        self.assertEqual(rig.strikes(), b"1\n")
        self.assert_no_card_read_after_guard(boot)

    def test_a_failed_check_ends_before_the_strike_and_the_install(self) -> None:
        # The shipped guard never exits 6, so that code has no word of its own here.
        for rc in (1, 6):
            with self.subTest(rc=rc):
                rig = patch_rig(self.tmp / str(rc))
                boot = rig.boot(PLAN, guard_check_rc=rc)
                self.assertEqual(boot.rc, rc)
                self.assertFalse(boot.installed)
                self.assertEqual(self.words(rig), ["MLV2_SD_GUARD_CHECK_FAILED"])
                self.assertEqual(boot.setting_changes, {BOOT_LOG})

    def test_one_install_only(self) -> None:
        rig = patch_rig(self.tmp / "record")
        rig.boot(PLAN)
        before = (rig.setting / RECORD).read_bytes()
        boot = rig.boot(PLAN)
        self.assertEqual((boot.guard_calls, boot.reader_calls), ((), ()))
        self.assertEqual((rig.setting / RECORD).read_bytes(), before)
        self.assertEqual(self.words(rig)[-1], "MLV2_SD_RECORD_EXISTS")
        for name, strikes in (("strike", "1\n"), ("none", None)):
            with self.subTest(name):
                rig = patch_rig(self.tmp / name)
                if strikes is None:
                    rig.strikes_path.unlink()
                else:
                    rig.strikes_path.write_text(strikes, encoding="ascii")
                boot = rig.boot(PLAN)
                self.assertFalse(boot.installed)
                self.assertEqual(boot.setting_changes, {BOOT_LOG})
                self.assertEqual(self.words(rig), ["MLV2_SD_STRIKE_STOP"])


class PatchExitPackageTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def _package(self, guard: bytes = b"G", **kwargs: object) -> dict[str, object]:
        if not (self.tmp / "companion").exists():
            _write_core_build(self.tmp)
        (self.tmp / "companion/mlv2_guard_compact.elf").write_bytes(guard)
        auto_on = self.tmp / "auto-on.mod"
        auto_on.write_bytes(_smod_v2("WiFiSync", 8))
        return package_mlv2_sd.build_mlv2_sd_package(
            self.tmp, wifisync_auto_on=auto_on, **kwargs
        )  # type: ignore[arg-type]

    def test_package_is_the_shipped_archive_with_the_diagnostic_worker(self) -> None:
        shipped = self._package()
        tar = Path(str(shipped["tar_path"])).read_bytes()
        with mock.patch.object(
            package_mlv2_sd, "SHIPPED_JOINT_TAR_SHA256", shipped["tar_sha256"]
        ):
            res = self._package(patch_exit=True)
        path = Path(str(res["tar_path"]))
        self.assertEqual(path.read_bytes(), tar)
        self.assertEqual(list(_tar_members(path)), JOINT_MEMBERS)
        text = Path(str(res["script_path"])).read_text(encoding="ascii")
        lines = text.split("\n")
        self.assertRegex(lines[1], r"^set -- [0-9a-f]{40}$")
        del lines[1]
        self.assertEqual("\n".join(lines), PATCH_EXIT.read_text(encoding="ascii"))
        self.assertLessEqual(len(text), 16000)

    def test_any_other_archive_is_refused_before_a_file_is_written(self) -> None:
        self.assertEqual(package_mlv2_sd.SHIPPED_JOINT_TAR_SHA256, SHIPPED_TAR)
        for guard, why in (
            (b"G", "needs the shipped joint archive"),
            (package_mlv2_sd.SKIP_POKE_MARK, "stop-only guard"),
        ):
            with self.subTest(why), self.assertRaisesRegex(ValueError, why):
                self._package(guard, patch_exit=True)
        self.assertFalse((self.tmp / "card/MLV2.TAR").exists())
        self.assertFalse((self.tmp / "companion/mlv2_sd_boot.sh").exists())

    def test_other_forms_are_refused(self) -> None:
        with self.assertRaisesRegex(ValueError, "exclude each other"):
            self._package(patch_exit=True, stop_only=True)
        with self.assertRaisesRegex(ValueError, "patch-exit .* only as the joint"):
            package_mlv2_sd.build_mlv2_sd_package(self.tmp, patch_exit=True)

    def test_build_switch_is_refused_outside_its_form(self) -> None:
        out = self.tmp / "out"
        for env in (
            {"MLV2_ILCE6400_PATCH_EXIT": "1"},
            {"MLV2_ILCE6400_PATCH_EXIT": "yes", "MLV2_ILCE6400_FORM": "joint"},
            {
                "MLV2_ILCE6400_PATCH_EXIT": "1",
                "MLV2_ILCE6400_STOP_ONLY": "1",
                "MLV2_ILCE6400_FORM": "joint",
            },
        ):
            with self.subTest(env):
                res = _run_build(out, env={"PATH": os.environ["PATH"], **env})
                self.assertEqual(res.returncode, 2)
                self.assertIn("MLV2_ILCE6400_PATCH_EXIT", res.stderr)
                self.assertFalse(out.exists())

    def test_posix_syntax(self) -> None:
        subprocess.run(["sh", "-n", str(PATCH_EXIT)], check=True)


if __name__ == "__main__":
    unittest.main()
