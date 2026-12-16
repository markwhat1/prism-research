"""Tests for the stop-only diagnostic worker and its package (markwhat1/a6400-wifi#73)."""

from __future__ import annotations

import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

from project_paths import PROJECT_ROOT
from tests.mlv2_sd_boot_harness import (
    BOOT_LOG,
    GUARD_CHECK_OK,
    GUARD_FREEZE_93,
    STRIKES,
    WORKER,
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
from tools.research import package_mlv2_sd

STOP_ONLY = PROJECT_ROOT / "tools/native_camera/mlv2/sd_boot_ilce6400_stop_only.sh"
RECORD = "mlv2_stop_only.txt"
CAP = 64 * 1024
GUARD_STOP_ONLY = (
    "TARGET /proc/321 view_bias=fdb54000 testcmd_bias=ff721000\n"
    "FREEZE threads=173\n"
    "STATE hooks=stock v1_build=-1 shim=zero\n"
    "SKIP_POKE plan=6 writes=0\n"
    "RESUME count=173 result=0\n"
    "MLV2_RESULT=0 changed=0"
)
THREADS = (
    (321, "im.elf", "futex_wait_queue_me"),
    (330, "App (main) x", "osal_msg_receive"),
    (345, "kw/0:1", "0"),
)
THREAD_LINES = [
    "321 S 50 20 1500 futex_wait_queue_me 0 400 fffffffe7ffbfeff im.elf",
    "330 S 50 20 1500 osal_msg_receive 0 400 fffffffe7ffbfeff App (main) x",
    "345 S 50 20 1500 0 0 400 fffffffe7ffbfeff kw/0:1",
]
PLAN = BootPlan(
    im_threads=THREADS,
    im_exit_at=None,
    guard_installs=(GUARD_STOP_ONLY,),
    kernel_log="<6>[   30.1] one\n<6>[   31.2] two\n",
)


def stop_rig(root: Path) -> SdBootRig:
    """A rig with the diagnostic worker and the strike file that a test start needs."""
    rig = SdBootRig(root, worker=STOP_ONLY)
    rig.strikes_path.write_text("0\n", encoding="ascii")
    return rig


def _many(count: int, wchan: str) -> tuple[tuple[int, str, str], ...]:
    return tuple((1000 + i, f"thread_name_{i:03d}", wchan) for i in range(count))


class StopOnlyWorkerTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.rig = stop_rig(Path(tmp.name))
        self.record = self.rig.setting / RECORD

    def sections(self) -> dict[str, list[str]]:
        """The record by section: the first word, or SAMPLE and its label."""
        out: dict[str, list[str]] = {}
        for line in self.record.read_text(encoding="ascii").splitlines():
            m = re.match(
                r"(MLV2_STOP_ONLY|GUARD|SAMPLE \w+|KERNEL|SKIPPED \w+|DONE|FAILED)\b",
                line,
            )
            if m:
                key = m.group(1)
                self.assertNotIn(key, out)
                out[key] = []
            out[key].append(line)
        return out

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
        # run_tmo is the only way the worker starts the reader.
        last_reader = max(
            i for i, c in enumerate(calls) if str(self.rig.bin / "reader") in c
        )
        unlink = next(
            i
            for i, c in enumerate(calls)
            if c == ("rm", "-f", "card.tar", "guard", "mlv2.req")
        )
        self.assertLess(last_reader, unlink)
        dev = str(boot.dirs.dev)
        self.assertFalse([c for c in calls if any(dev in a for a in c)])
        # The shell could open the device itself, which no stand-in would see.
        after = STOP_ONLY.read_text(encoding="ascii").split('"$guard" install')[1]
        for name in ("reader", "card_dev", "mmca"):
            self.assertNotIn(name, after)

    def test_normal_path_records_everything_and_ends(self) -> None:
        boot = self.rig.boot(PLAN)
        self.assertEqual((boot.rc, boot.stderr), (0, ""))
        self.assertFalse(boot.clock_limit_hit)
        sec = self.sections()
        self.assertEqual(
            list(sec),
            [
                "MLV2_STOP_ONLY",
                "GUARD",
                "SAMPLE baseline",
                "SAMPLE 5",
                "SAMPLE 30",
                "SAMPLE 90",
                "KERNEL",
                "DONE",
            ],
        )
        self.assertEqual(
            sec["MLV2_STOP_ONLY"],
            [
                (
                    f"MLV2_STOP_ONLY 1 boot={boot.boot_id} pid=321 start=1500 "
                    "up_worker=20.00 up_header=20.00"
                )
            ],
        )
        self.assertEqual(
            sec["GUARD"],
            [
                "GUARD rc=0 up_before=20.00 up_after=20.00",
                *GUARD_STOP_ONLY.splitlines(),
            ],
        )
        # The stop ends at 20; whole seconds are rounded up, so each wait is never short.
        for label, up in (("baseline", 20), ("5", 26), ("30", 51), ("90", 111)):
            self.assertEqual(
                sec[f"SAMPLE {label}"],
                [
                    f"SAMPLE {label} up={up}.00 im=same",
                    *THREAD_LINES,
                    "END threads=3 shdpnd=0",
                ],
            )
        self.assertEqual(sec["KERNEL"][1:3], PLAN.kernel_log.splitlines())
        self.assertEqual(sec["DONE"], ["DONE up=111.00"])
        self.assertEqual(boot.uptime_end, 111)
        self.assertEqual(
            self.rig.log_lines(),
            [
                f"{boot.boot_id} MLV2_SD_STOP_ONLY",
                f"{boot.boot_id} MLV2_SD_RECORD_DONE",
            ],
        )
        # The strike of this start is never cleared.
        self.assertEqual(self.rig.strikes(), b"1\n")
        self.assertEqual(boot.setting_changes, {RECORD, STRIKES, BOOT_LOG})
        self.assertEqual(boot.etc_changes, frozenset())
        self.assert_no_card_read_after_guard(boot)

    def test_each_append_is_followed_by_a_sync(self) -> None:
        calls = self.rig.boot(PLAN).busybox_calls
        appends = [i for i, c in enumerate(calls) if c == ("cat", "part")]
        self.assertEqual(len(appends), 7)
        for i in appends:
            self.assertEqual(calls[i + 1], ("sync",))

    def test_camera_sized_record_is_whole_and_under_the_cap(self) -> None:
        self.rig.boot(
            PLAN,
            im_threads=_many(175, "osal_uipc_msg_receive"),
            kernel_log="k" * 79 + "\n",
        )
        sec = self.sections()
        self.assertLessEqual(self.record.stat().st_size, CAP)
        for label in ("baseline", "5", "30", "90"):
            self.assertEqual(len(sec[f"SAMPLE {label}"]), 177)
        self.assertIn("KERNEL", sec)

    def test_cap_drops_the_5_s_sample_and_keeps_the_others_whole(self) -> None:
        self.rig.boot(
            PLAN,
            im_threads=_many(200, "a_kernel_function_name_of_41_characters__"),
            kernel_log=("k" * 79 + "\n") * 2000,
        )
        sec = self.sections()
        self.assertLessEqual(self.record.stat().st_size, CAP)
        self.assertIn("SKIPPED 5", sec)
        self.assertNotIn("SAMPLE 5", sec)
        for label in ("baseline", "30", "90"):
            self.assertEqual(len(sec[f"SAMPLE {label}"]), 202)
        self.assertIn("DONE", sec)

    def test_far_too_many_threads_never_pass_the_cap(self) -> None:
        boot = self.rig.boot(
            PLAN,
            im_threads=_many(500, "a_kernel_function_name_of_41_characters__"),
            kernel_log=("k" * 79 + "\n") * 2000,
        )
        self.assertLessEqual(self.record.stat().st_size, CAP)
        self.assert_failed_recording(boot, self.rig)
        sec = self.sections()
        self.assertIn("SKIPPED 90", sec)
        self.assertIn("FAILED", sec)

    def test_low_space_ends_before_the_strike_and_the_stop(self) -> None:
        # The guard's check finds it (exit 6); the worker writes nothing to find out.
        boot = self.rig.boot(
            PLAN, guard_check_rc=6, guard_check_output="SPACE setting_kib=100"
        )
        self.assertEqual(boot.rc, 6)
        self.assertFalse(boot.installed)
        self.assertEqual(
            self.rig.log_lines(), [f"{boot.boot_id} MLV2_SD_RECORD_NO_SPACE"]
        )
        self.assertEqual(boot.setting_changes, {BOOT_LOG})

    def assert_failed_recording(self, boot: BootResult, rig: SdBootRig) -> None:
        self.assertNotEqual(boot.rc, 0)
        words = [line.split(" ")[1] for line in rig.log_lines()]
        self.assertEqual(words.count("MLV2_SD_RECORD_FAILED"), 1, words)
        self.assertNotIn("MLV2_SD_RECORD_DONE", words)
        self.assertNotRegex(
            (rig.setting / RECORD).read_text(encoding="ascii"), r"(?m)^DONE"
        )

    def test_a_failed_sync_is_never_done_but_later_samples_are_kept(self) -> None:
        # The strike's sync passes; the parts' syncs are the next seven.
        for skip in range(1, 8):
            with self.subTest(skip=skip), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                boot = rig.boot(PLAN, fail=((skip, "sync"),))
                text = (rig.setting / RECORD).read_text(encoding="ascii")
                for label in ("GUARD rc=0", "SAMPLE baseline", "SAMPLE 90", "KERNEL"):
                    self.assertIn(label, text)
                words = [line.split(" ")[1] for line in rig.log_lines()]
                self.assertEqual(words.count("MLV2_SD_RECORD_FAILED"), 1, words)
                self.assertNotIn("MLV2_SD_RECORD_DONE", words)
                self.assertNotEqual(boot.rc, 0)
                if skip < 7:
                    self.assertIn("\nFAILED up=", text)

    def test_a_failed_append_is_never_done(self) -> None:
        for skip in range(6):
            with self.subTest(skip=skip), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                boot = rig.boot(PLAN, fail=((skip, "cat part"),))
                self.assert_failed_recording(boot, rig)
                self.assertEqual(
                    len([c for c in boot.busybox_calls if c == ("cat", "part")]), 7
                )

    def test_an_empty_capture_after_the_stop_is_never_done(self) -> None:
        for skip in (1, 2, 3):
            with self.subTest(skip=skip), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                boot = rig.boot(PLAN, fail=((skip, "grep -h *"),))
                self.assert_failed_recording(boot, rig)
                text = (rig.setting / RECORD).read_text(encoding="ascii")
                self.assertIn("SAMPLE 90", text)
                self.assertEqual(text.count("END threads=3"), skip)

    def test_an_empty_baseline_means_no_stop(self) -> None:
        boot = self.rig.boot(PLAN, fail=((0, "grep -h *"),))
        self.assertEqual(boot.rc, 1)
        self.assertFalse(boot.installed)
        self.assertFalse(self.record.exists())
        self.assertEqual(
            self.rig.log_lines(), [f"{boot.boot_id} MLV2_SD_RECORD_FAILED"]
        )

    def test_missing_guard_text_is_never_done(self) -> None:
        boot = self.rig.boot(PLAN, fail=((0, "tail -n +*"),))
        self.assert_failed_recording(boot, self.rig)
        self.assertIn("SAMPLE 90", self.sections())
        with tempfile.TemporaryDirectory() as tmp:
            rig = stop_rig(Path(tmp))
            boot = rig.boot(PLAN, guard_installs=("FREEZE threads=173",))
            self.assert_failed_recording(boot, rig)

    def test_a_lost_strike_file_or_an_empty_record_before_the_guard_means_no_stop(
        self,
    ) -> None:
        for what in (f'rm -f "{STRIKES}"', f': > "{STRIKES}"', f': > "{RECORD}"'):
            with self.subTest(what), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                # The card check right before the guard does the damage.
                reader = rig.bin / "reader"
                text = reader.read_text(encoding="ascii")
                call = 'record reader "$@"\n'
                self.assertEqual(text.count(call), 1)
                damage = what.replace('"', f'"{rig.setting}/', 1)
                reader.write_text(
                    text.replace(
                        call,
                        f'{call}if [ "$(wc -l < "$ctl/reader.calls")" -eq 3 ]; then {damage}; fi\n',
                    ),
                    encoding="ascii",
                )
                boot = rig.boot(PLAN)
                self.assertEqual(len(boot.reader_calls), 3)
                self.assertEqual(boot.rc, 1)
                self.assertFalse(boot.installed)
                self.assertEqual(
                    rig.log_lines(), [f"{boot.boot_id} MLV2_SD_RECORD_FAILED"]
                )

    def test_second_start_neither_stops_again_nor_touches_the_record(self) -> None:
        self.rig.boot(PLAN)
        before = self.record.read_bytes()
        boot = self.rig.boot(PLAN)
        self.assertEqual(boot.rc, 0)
        self.assertEqual((boot.guard_calls, boot.reader_calls), ((), ()))
        self.assertEqual(self.record.read_bytes(), before)
        self.assertEqual(self.rig.strikes(), b"1\n")
        self.assertEqual(boot.setting_changes, {BOOT_LOG})
        self.assertEqual(
            self.rig.log_lines()[-1], f"{boot.boot_id} MLV2_SD_RECORD_EXISTS"
        )

    def test_guard_failure_is_recorded_and_sampled_without_a_retry(self) -> None:
        boot = self.rig.boot(PLAN, guard_installs=(GUARD_FREEZE_93, GUARD_STOP_ONLY))
        self.assertEqual(boot.rc, 1)
        sec = self.sections()
        self.assertEqual(
            sec["GUARD"],
            [
                "GUARD rc=1 up_before=20.00 up_after=20.00",
                *GUARD_FREEZE_93.splitlines(),
            ],
        )
        self.assertIn("SAMPLE 90", sec)
        self.assertIn(f"{boot.boot_id} MLV2_SD_GUARD_FAILED", self.rig.log_lines())
        self.assertNotIn(f"{boot.boot_id} MLV2_SD_STOP_ONLY", self.rig.log_lines())
        self.assertEqual(self.rig.strikes(), b"1\n")
        self.assert_no_card_read_after_guard(boot)

    def test_a_start_without_a_stop_leaves_no_record(self) -> None:
        for name, changes in (
            ("no card", {"card": False}),
            (
                "check failed",
                {"guard_check_rc": 1, "guard_check_output": "STATE hooks=v2"},
            ),
            ("strike write failed", {"fail": ((0, "mv -f *mlv2_sd_strikes.tmp *"),)}),
            ("mods move failed", {"fail": ((0, "mv -f *.mod *"),)}),
        ):
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                boot = rig.boot(PLAN, **changes)
                self.assertFalse(boot.installed)
                self.assertFalse((rig.setting / RECORD).exists())

    def test_any_strike_or_no_strike_file_stops_before_the_record(self) -> None:
        for content in ("1\n", "2\n", "", "x\n", None):
            with self.subTest(content), tempfile.TemporaryDirectory() as tmp:
                rig = stop_rig(Path(tmp))
                if content is None:
                    rig.strikes_path.unlink()
                else:
                    rig.strikes_path.write_text(content, encoding="ascii")
                boot = rig.boot(PLAN)
                self.assertFalse(boot.installed)
                self.assertEqual(boot.setting_changes, {BOOT_LOG})
                self.assertEqual(
                    rig.log_lines(), [f"{boot.boot_id} MLV2_SD_STRIKE_STOP"]
                )

    def test_im_elf_gone_or_replaced_is_named(self) -> None:
        boot = self.rig.boot(PLAN, im_exit_at=40)
        self.assert_failed_recording(boot, self.rig)
        sec = self.sections()
        self.assertIn("im=same", sec["SAMPLE 5"][0])
        self.assertEqual(sec["SAMPLE 90"][1:], ["END threads=0 shdpnd=-"])
        self.assertIn("im=gone", sec["SAMPLE 90"][0])
        with tempfile.TemporaryDirectory() as tmp:
            rig = stop_rig(Path(tmp))
            rig.boot(PLAN, im_pid_reused_at=40)
            self.assertIn(
                "SAMPLE 90 up=111.00 im=changed",
                (rig.setting / RECORD).read_text(encoding="ascii"),
            )

    def test_steps_up_to_the_guard_are_the_shipped_workers(self) -> None:
        """Same commands with the same arguments in the same order, but for the recorder's own."""
        plan = BootPlan(
            im_threads=THREADS,
            guard_check_output=GUARD_CHECK_OK,
            im_exit_at=None,
            clock_limit=200,
        )
        seen = []
        for worker in (WORKER, STOP_ONLY):
            with tempfile.TemporaryDirectory() as tmp:
                rig = SdBootRig(Path(tmp), worker=worker)
                rig.strikes_path.write_text("0\n", encoding="ascii")
                calls = rig.boot(plan).busybox_calls
                end = calls.index(("wc", "-l")) + 1
                root = str(rig.root)
                # A cut without a file reads a pipe. It runs beside the command that feeds
                # it, so the order of the two calls is not fixed.
                seen.append(
                    [
                        tuple(a.replace(root, "") for a in c)
                        for c in calls[:end]
                        if c != ("cut", "-d ", "-f1")
                    ]
                )
        shipped, diag = seen
        rest = iter(diag)
        extra = []
        for want in shipped:
            for got in rest:
                if got == want:
                    break
                extra.append(got)
            else:
                self.fail(f"the diagnostic worker lacks {want}")
        extra += rest
        self.assertEqual([c[0] for c in extra], ["grep"])


class StopOnlyPackageTests(unittest.TestCase):
    def _package(self, tmp: Path, guard: bytes, **kwargs: object) -> dict[str, object]:
        _write_core_build(tmp)
        (tmp / "companion/mlv2_guard_compact.elf").write_bytes(guard)
        auto_on = tmp / "auto-on.mod"
        auto_on.write_bytes(_smod_v2("WiFiSync", 8))
        return package_mlv2_sd.build_mlv2_sd_package(
            tmp, wifisync_auto_on=auto_on, **kwargs
        )  # type: ignore[arg-type]

    def test_package_has_the_joint_members_and_the_diagnostic_worker(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            res = self._package(
                Path(tmp), b"G" + package_mlv2_sd.SKIP_POKE_MARK, stop_only=True
            )
            self.assertEqual(
                list(_tar_members(Path(str(res["tar_path"])))), JOINT_MEMBERS
            )
            text = Path(str(res["script_path"])).read_text(encoding="ascii")
            lines = text.split("\n")
            self.assertRegex(lines[1], r"^set -- [0-9a-f]{40}$")
            del lines[1]
            self.assertEqual("\n".join(lines), STOP_ONLY.read_text(encoding="ascii"))
            self.assertLessEqual(len(text), 16000)

    def test_guard_and_form_must_match(self) -> None:
        for guard, stop_only in ((b"G", True), (package_mlv2_sd.SKIP_POKE_MARK, False)):
            with (
                self.subTest(stop_only=stop_only),
                tempfile.TemporaryDirectory() as tmp,
                self.assertRaisesRegex(ValueError, "stop-only guard"),
            ):
                self._package(Path(tmp), guard, stop_only=stop_only)
        with (
            tempfile.TemporaryDirectory() as tmp,
            self.assertRaisesRegex(ValueError, "only as the joint"),
        ):
            _write_core_build(Path(tmp))
            package_mlv2_sd.build_mlv2_sd_package(Path(tmp), stop_only=True)

    def test_build_switch_is_refused_outside_the_joint_form(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            for env in (
                {"MLV2_ILCE6400_STOP_ONLY": "1"},
                {"MLV2_ILCE6400_STOP_ONLY": "yes", "MLV2_ILCE6400_FORM": "joint"},
            ):
                res = _run_build(out, env={"PATH": os.environ["PATH"], **env})
                self.assertEqual(res.returncode, 2)
                self.assertIn("MLV2_ILCE6400_STOP_ONLY", res.stderr)
                self.assertFalse(out.exists())

    def test_posix_syntax(self) -> None:
        subprocess.run(["sh", "-n", str(STOP_ONLY)], check=True)


if __name__ == "__main__":
    unittest.main()
