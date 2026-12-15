"""Tests for ILCE-6400 FW 2.00 (8.2.6.0) standalone SD-card auto-boot and installer."""
from __future__ import annotations

import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock

from project_paths import PROJECT_ROOT
from tests.mlv2_sd_boot_harness import make_card_tar
from tools.research import a6400_sd_boot_install as inst6400
from tools.research import package_mlv2_sd

MLV2 = PROJECT_ROOT / "tools" / "native_camera" / "mlv2"
WORKER = MLV2 / "sd_boot_ilce6400.sh"

# The joint form's MLV2.TAR (spec #65, markwhat1/a6400-wifi#67): the default ILCE-6400 bundle plus the
# auto-on WiFiSync, in this order.
JOINT_MEMBERS = ["guard", "mlv2.req", "core.bin", "MenuTouchFull.mod", "ModsTabIcon.rle", "WiFiSync.mod"]
# The default bundle's pinned assets (MenuTouchFull and the Mods tab icon).
PINNED_ASSETS = {
    "MenuTouchFull.mod": "128881e4e274d7aeb5865250594064d90f773ce3f8e6620fce0e1f675ee6edfa",
    "ModsTabIcon.rle": "1690720dce59a39505284190f049425e8fcceef3c6c302288c19b3ff17ae0fc6",
}


def _smod_v2(name: str, flags: int) -> bytes:
    """A minimal SMOD v2 file: header and a two-instruction body."""
    code = b"\x70\x47\x00\xbf"
    return struct.pack("<III32s6I", 0x444F4D53, 2, flags, name.encode("ascii").ljust(32, b"\0"),
                       len(code), 0, 0, 1, 1, 0) + code


def _smod_flags(data: bytes) -> int:
    return struct.unpack_from("<I", data, 8)[0]


def _tar_members(path: Path) -> dict[str, bytes]:
    with tarfile.open(path, mode="r:") as tf:
        return {m.name: tf.extractfile(m).read() for m in tf.getmembers()}  # type: ignore[union-attr]


def _write_core_build(bdir: Path) -> None:
    for name, data in (("mlv2_guard_arm", b"G"), ("mlv2.req", b"R"), ("core.bin", b"C")):
        (bdir / name).write_bytes(data)
    (bdir / "companion").mkdir()
    (bdir / "companion/mlv2_guard_compact.elf").write_bytes(b"SMALL")


ARM_GCC = shutil.which("arm-linux-gnueabi-gcc")
# The camera's libc for the joint build's small guard; scripts/spec65_pytest.sh sets the default path.
COMPACT_LIBC = os.environ.get("SPEC65_COMPACT_LIBC", "")
STANDALONE_DEFINE = "-DMLV2_TARGET_ILCE6400_STANDALONE=1"


def _run_build(out: Path, *args: str, env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    """build_wsl.sh OUT ARGS with the form, the small guard's libc and CI_SKIP_SYSROOT taken only from env."""
    dropped = ("MLV2_ILCE6400_FORM", "MLV2_COMPACT_LIBC", "CI_SKIP_SYSROOT")
    full = {k: v for k, v in os.environ.items() if k not in dropped}
    full.update(env)
    return subprocess.run(
        ["bash", str(MLV2 / "build_wsl.sh"), str(out), *args], env=full, capture_output=True, text=True, check=False
    )


def _make_fw200_sd_build(
    build_dir: Path,
    *,
    shim_addr: int = 0x05662800,
    include_usb_mod: bool = False,
    include_arrivederci: bool = False,
    joint: bool = False,
    guard: bytes = b"\x7fELFGUARD_FW200",
) -> dict[str, object]:
    (build_dir / "companion").mkdir(parents=True, exist_ok=True)
    (build_dir / "card").mkdir(parents=True, exist_ok=True)
    (build_dir / "build.json").write_text(
        json.dumps({"shim": {"addr": hex(shim_addr)}, "core": {"sha256": "0" * 64}}),
        encoding="utf-8",
    )
    buf = io.BytesIO()
    members = {
        "guard": guard,
        "mlv2.req": b"ML2QREQ",
        "core.bin": b"MLCRCORE",
        "MenuTouchFull.mod": b"SMODMTF",
        "ModsTabIcon.rle": b"RLEICON",
    }
    if include_usb_mod:
        members["UsbStreamingTest.mod"] = b"SMODUSB"
    if include_arrivederci:
        members["Arrivederci.mod"] = b"SMODARRI"
    hook = b"\x7fELF\x01\x01\x01" + b"\x00" * 57 + b"HOOKSO"
    if joint:
        members["WiFiSync.mod"] = b"SMODWIFISYNC"
        hook += b"\0/setting/a6400_usb_debugd.elf\0/setting/disable_sd_boot\0/setting/mlv2_sd_boot.sh\0"
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        for name, data in members.items():
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mode = 0o600
            tf.addfile(ti, io.BytesIO(data))
    tar_bytes = buf.getvalue()
    tar_sha = inst6400.sha256_bytes(tar_bytes)
    (build_dir / "card" / "MLV2.TAR").write_bytes(tar_bytes)
    (build_dir / "companion" / inst6400.HOOK_NAME).write_bytes(hook)
    (build_dir / "companion" / inst6400.READER_NAME).write_bytes(b"\x7fELF\x01\x01\x01" + b"\x00" * 57 + b"CARDREAD")
    (build_dir / "companion" / inst6400.SCRIPT_NAME).write_bytes(
        f"#!/bin/sh\nset -- {tar_sha}\necho ok\n".encode("ascii")
    )
    return {"tar_bytes": tar_bytes, "tar_sha": tar_sha}


class SdBootIlce6400WorkerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = WORKER.read_text(encoding="ascii")

    @unittest.skipUnless(os.name != "nt" and shutil.which("sh"), "no POSIX sh on this host")
    def test_posix_syntax(self) -> None:
        subprocess.run(["sh", "-n", str(WORKER)], check=True)

    def test_dynamic_pid_and_guards(self) -> None:
        self.assertIn("find_im_pid()", self.text)
        self.assertNotIn("/proc/149", self.text)
        self.assertIn("timeout 1", self.text)
        self.assertIn("timeout -t 8", self.text)
        self.assertIn("mount -t tmpfs -o size=4096k tmpfs /tmp_bt", self.text)
        self.assertIn("MLV2_SD_INSTALLED", self.text)
        self.assertIn("MLV2_SD_PACKAGE_UNAVAILABLE", self.text)
        self.assertIn("MLV2_SD_REACTIVATED", self.text)

    def test_hook_and_build_wiring(self) -> None:
        hook = (MLV2 / "sd_boot_hook.c").read_text(encoding="ascii")
        self.assertIn("MLV2_TARGET_ILCE6400_STANDALONE", hook)
        self.assertIn('#define DISABLE_FLAG    "/setting/disable_sd_boot"', hook)
        build = (MLV2 / "build_wsl.sh").read_text(encoding="ascii")
        self.assertIn("MLV2_TARGET_ILCE6400_STANDALONE=1", build)

    def test_package_ilce6400_uses_standalone_worker_and_excludes_arrivederci(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            for name, data in (("mlv2_guard_arm", b"G"), ("mlv2.req", b"R"), ("core.bin", b"C")):
                (bdir / name).write_bytes(data)
            res = package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400")
            self.assertIn("MenuTouchFull.mod", res["members"])
            self.assertIn("ModsTabIcon.rle", res["members"])
            self.assertNotIn("Arrivederci.mod", res["members"])
            self.assertNotIn("UsbStreamingTest.mod", res["members"])
            script = (bdir / "companion/mlv2_sd_boot.sh").read_text(encoding="ascii")
            payload = (bdir / "card/MLV2.TAR").read_bytes()
            self.assertEqual(script.splitlines()[1], f"set -- {hashlib.sha1(payload).hexdigest()}")
            self.assertIn("ILCE-6400 FW 2.00 (8.2.6.0) SD worker of the standalone and the joint form", script)
            self.assertIn("find_im_pid()", script)


# Host build of the real sd_boot_hook.c: everything after its syscall wrappers, over fake ones.
# argv: exe, uid, marker lookup result, worker lookup result. Prints "fork" if launch() got that far.
HOOK_HOST_PRELUDE = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TARGET_IM       "/usr/bin/im.elf"
#define TARGET_DEBUGGER "/setting/a6400_usb_debugd.elf"
#define DISABLE_FLAG    "/setting/disable_sd_boot"
#define WORKER          "/setting/mlv2_sd_boot.sh"
#define constructor     used
static char **args;
static long unexpected(long n) { printf("unexpected syscall %ld\n", n); exit(3); }
static long sc0(long n) {
    if (n == 199) return atol(args[2]);
    if (n == 2) { puts("fork"); exit(0); }
    return unexpected(n);
}
static long sc1(long n, long a) { (void)a; return unexpected(n); }
static long sc2(long n, long a, long b) {
    if (n == 33 && b == 0 && !strcmp((const char *)a, DISABLE_FLAG)) return atol(args[3]);
    if (n == 33 && b == 4 && !strcmp((const char *)a, WORKER)) return atol(args[4]);
    return unexpected(n);
}
static long sc3(long n, long a, long b, long c) {
    long len = (long)strlen(args[1]);
    if (n != 85 || strcmp((const char *)a, "/proc/self/exe")) return unexpected(n);
    if (len > c) len = c;
    memcpy((void *)b, args[1], (size_t)len);
    return len;
}
static long sc4(long n, long a, long b, long c, long d) {
    (void)a; (void)b; (void)c; (void)d;
    return unexpected(n);
}
"""
HOOK_HOST_MAIN = """
int main(int argc, char **argv) { if (argc != 5) return 2; args = argv; launch(); puts("return"); return 0; }
"""
HOST_CC = os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")
DEBUGGER_EXE = "/setting/a6400_usb_debugd.elf"
IM_EXE = "/usr/bin/im.elf"
ENOENT = -2


@unittest.skipUnless(HOST_CC and os.name != "nt", "needs a host C compiler")
class SdBootHookLaunchTests(unittest.TestCase):
    """When the hook forks, for every body target's form of its one launch condition."""

    FORMS = {
        "joint": (),
        "ilce6400 standalone": ("-DMLV2_TARGET_ILCE6400_STANDALONE=1",),
        "ilce6400a": ("-DMLV2_TARGET_ILCE6400A=1",),
        "a6100": ("-DMLV2_TARGET_A6100=1",),
        "ilce7rm4a": ("-DMLV2_TARGET_ILCE7RM4A=1",),
    }

    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        hook = (MLV2 / "sd_boot_hook.c").read_text(encoding="ascii")
        start = hook.index("static int eq_n(")
        source = Path(tmp.name) / "hook_host.c"
        source.write_text(HOOK_HOST_PRELUDE + hook[start:] + HOOK_HOST_MAIN, encoding="ascii")
        cls.binaries = {}
        for number, (form, defines) in enumerate(cls.FORMS.items()):
            binary = Path(tmp.name) / f"hook{number}"
            subprocess.run([str(HOST_CC), "-O2", "-w", *defines, str(source), "-o", str(binary)], check=True)
            cls.binaries[form] = binary

    def launches(self, form: str, exe: str = DEBUGGER_EXE, uid: int = 0, marker: int = ENOENT, worker: int = 0) -> bool:
        args = [str(self.binaries[form]), exe, str(uid), str(marker), str(worker)]
        out = subprocess.run(args, capture_output=True, text=True, check=False).stdout
        self.assertIn(out, ("fork\n", "return\n"))
        return out == "fork\n"

    def test_launches_when_the_marker_is_absent(self) -> None:
        for form in self.FORMS:
            with self.subTest(form):
                self.assertTrue(self.launches(form))

    def test_any_other_marker_lookup_result_stays_inert(self) -> None:
        # Present, then EPERM, EINTR, EIO, ENOMEM, EACCES, ENOTDIR, ENAMETOOLONG, ELOOP, ESTALE, and a positive value.
        for form in self.FORMS:
            for result in (0, -1, -4, -5, -12, -13, -20, -36, -40, -116, 2):
                with self.subTest(form, marker=result):
                    self.assertFalse(self.launches(form, marker=result))

    def test_other_process_other_user_or_unreadable_worker_stays_inert(self) -> None:
        for form in self.FORMS:
            with self.subTest(form):
                self.assertFalse(self.launches(form, exe="/usr/bin/other.elf"))
                self.assertFalse(self.launches(form, exe=DEBUGGER_EXE + "x"))
                self.assertFalse(self.launches(form, exe="/" + "x" * 80))
                self.assertFalse(self.launches(form, uid=1000))
                self.assertFalse(self.launches(form, worker=ENOENT))
                self.assertEqual(self.launches(form, exe=IM_EXE), form != "joint")


class Ilce6400JointPackageTests(unittest.TestCase):
    """package_mlv2_sd's joint form: the default bundle, its checks, and an auto-on WiFiSync."""

    def test_joint_package_keeps_the_default_bundle_and_adds_auto_on_wifisync(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            _write_core_build(bdir)
            ws = bdir / "wifisync" / "WiFiSync-auto-on.mod"
            ws.parent.mkdir()
            ws.write_bytes(_smod_v2("WiFiSync", 0x2C))
            res = package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=ws)
            payload = (bdir / "card/MLV2.TAR").read_bytes()
            members = _tar_members(bdir / "card/MLV2.TAR")
            self.assertEqual(list(members), JOINT_MEMBERS)
            self.assertEqual(res["members"], JOINT_MEMBERS)
            for name, digest in PINNED_ASSETS.items():
                self.assertEqual(hashlib.sha256(members[name]).hexdigest(), digest, name)
            self.assertEqual(members["guard"], b"SMALL")
            self.assertEqual(members["WiFiSync.mod"], ws.read_bytes())
            script = (bdir / "companion/mlv2_sd_boot.sh").read_text(encoding="ascii")
            self.assertEqual(script.splitlines()[1], f"set -- {hashlib.sha1(payload).hexdigest()}")

    def test_joint_package_refuses_the_tracked_mod_manager_wifisync(self) -> None:
        # mods/wifisync/WiFiSync.mod is the Mod Manager prebuilt: RELOC | SUBMENU, no auto-on bit.
        prebuilt = PROJECT_ROOT / "mods/wifisync/WiFiSync.mod"
        self.assertEqual(_smod_flags(prebuilt.read_bytes()), 0x24)
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            _write_core_build(bdir)
            with self.assertRaisesRegex(ValueError, "auto-on"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=prebuilt)
            self.assertFalse((bdir / "card/MLV2.TAR").exists())

    def test_joint_package_refuses_another_mod_or_another_body(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            _write_core_build(bdir)
            other = bdir / "Other.mod"
            other.write_bytes(_smod_v2("Other", 0x2C))
            with self.assertRaisesRegex(ValueError, "WiFiSync"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=other)
            ws = bdir / "WiFiSync.mod"
            ws.write_bytes(_smod_v2("WiFiSync", 0x2C))
            with self.assertRaisesRegex(ValueError, "ILCE-6400"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400a", wifisync_auto_on=ws)
            with self.assertRaisesRegex(ValueError, "default bundle"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=ws, mods=[other])
            self.assertFalse((bdir / "card/MLV2.TAR").exists())

    def test_joint_package_never_takes_the_static_guard(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            _write_core_build(bdir)
            (bdir / "companion/mlv2_guard_compact.elf").unlink()
            ws = bdir / "WiFiSync.mod"
            ws.write_bytes(_smod_v2("WiFiSync", 0x2C))
            with self.assertRaisesRegex(ValueError, "MLV2_COMPACT_LIBC"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=ws)
            self.assertFalse((bdir / "card/MLV2.TAR").exists())

    def test_joint_package_that_overfills_tmp_bt_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp)
            _write_core_build(bdir)
            # The static guard's size in the package that filled the emulated camera's /tmp_bt (ticket #72).
            (bdir / "companion/mlv2_guard_compact.elf").write_bytes(b"G" * 620_732)
            ws = bdir / "WiFiSync.mod"
            ws.write_bytes(_smod_v2("WiFiSync", 0x2C))
            with self.assertRaisesRegex(ValueError, "/tmp_bt.*1048576"):
                package_mlv2_sd.build_mlv2_sd_package(bdir, target="ilce_6400", wifisync_auto_on=ws)
            self.assertFalse((bdir / "card/MLV2.TAR").exists())
            self.assertFalse((bdir / "companion/mlv2_sd_boot.sh").exists())

    def test_tmp_bt_peak_counts_pages_of_the_archive_its_members_and_the_worker_files(self) -> None:
        for label, members, pages in (
            # 10,240-byte archive: 3 pages. Members: 2 + 1. The worker's receipt and check.log: 2.
            ("small files", {"guard": b"G" * 5000, "core.bin": b"C"}, 8),
            # 71,680-byte archive: 18 pages and 2 index pages. Member: 17 and 2 index pages. Worker: 2.
            ("past 16 pages", {"guard": b"G" * 65_537}, 41),
        ):
            with self.subTest(label):
                self.assertEqual(package_mlv2_sd.tmp_bt_peak(make_card_tar(members)), pages * 4096)


class Ilce6400FormSwitchTests(unittest.TestCase):
    """MLV2_ILCE6400_FORM in build_wsl.sh: unset or standalone is today's build, joint the joint form."""

    def test_unknown_form_other_body_or_skipped_companions_are_refused_before_any_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for label, args, env in (
                ("bogus", ("--target", "ilce_6400"), {"MLV2_ILCE6400_FORM": "bogus"}),
                ("a7c", ("--target", "a7c"), {"MLV2_ILCE6400_FORM": "joint"}),
                ("ci", ("--target", "ilce_6400"), {"MLV2_ILCE6400_FORM": "joint", "CI_SKIP_SYSROOT": "1"}),
            ):
                out = Path(tmp) / label
                res = _run_build(out, *args, env=env)
                self.assertEqual(res.returncode, 2, f"{label}: {res.stderr}")
                self.assertIn("MLV2_ILCE6400_FORM", res.stderr, label)
                self.assertFalse(out.exists(), label)

    def test_joint_form_without_this_cameras_libc_is_refused_before_any_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            other = Path(tmp) / "other" / "libc-2.11.2.so"
            other.parent.mkdir()
            other.write_bytes(b"\x7fELF another body's libc")
            for label, env in (
                ("unset", {}),
                ("missing file", {"MLV2_COMPACT_LIBC": str(Path(tmp) / "absent.so")}),
                ("another libc", {"MLV2_COMPACT_LIBC": str(other)}),
            ):
                with self.subTest(label):
                    out = Path(tmp) / label.replace(" ", "-")
                    res = _run_build(
                        out, "--target", "ilce_6400", env={"MLV2_ILCE6400_FORM": "joint", **env}
                    )
                    self.assertEqual(res.returncode, 2, res.stderr)
                    self.assertIn("MLV2_COMPACT_LIBC", res.stderr)
                    self.assertFalse(out.exists())


@unittest.skipUnless(
    ARM_GCC and COMPACT_LIBC and os.name != "nt",
    "needs arm-linux-gnueabi-gcc on PATH and SPEC65_COMPACT_LIBC (scripts/spec65_pytest.sh sets both)",
)
class Ilce6400JointBuildTests(unittest.TestCase):
    """One real standalone (form unset) and one joint build, with every ARM gcc call logged."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls._tmp.name)
        (tmp / "bin").mkdir()
        wrapper = tmp / "bin" / "arm-linux-gnueabi-gcc"
        wrapper.write_text(f'#!/bin/sh\nprintf \'%s\\n\' "$*" >> "$GCC_CALL_LOG"\nexec \'{ARM_GCC}\' "$@"\n')
        wrapper.chmod(0o755)
        path = f"{tmp / 'bin'}{os.pathsep}{os.environ['PATH']}"
        cls.out, cls.gcc_calls = {}, {}
        joint = {"MLV2_ILCE6400_FORM": "joint", "MLV2_COMPACT_LIBC": COMPACT_LIBC}
        for form, env in (("standalone", {}), ("joint", joint)):
            out, log = tmp / form, tmp / f"gcc-{form}.log"
            res = _run_build(out, "--target", "ilce_6400", env={**env, "PATH": path, "GCC_CALL_LOG": str(log)})
            if res.returncode:
                cls._tmp.cleanup()
                raise AssertionError(f"{form} build failed ({res.returncode}):\n{res.stdout}\n{res.stderr}")
            cls.out[form] = out
            cls.gcc_calls[form] = log.read_text().splitlines()

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _hook_compile_args(self, form: str) -> list[str]:
        lines = [line for line in self.gcc_calls[form] if "sd_boot_hook.c" in line]
        self.assertEqual(len(lines), 1, f"{form} hook compile lines: {lines}")
        return lines[0].split()

    def test_joint_form_leaves_the_standalone_define_out_of_the_hook_compile_line(self) -> None:
        self.assertIn(STANDALONE_DEFINE, self._hook_compile_args("standalone"))
        self.assertNotIn(STANDALONE_DEFINE, self._hook_compile_args("joint"))

    def test_joint_hook_matches_only_the_debugger_executable(self) -> None:
        for form, im_target in (("standalone", True), ("joint", False)):
            hook = (self.out[form] / "companion" / inst6400.HOOK_NAME).read_bytes()
            self.assertIn(b"/setting/a6400_usb_debugd.elf\0", hook, form)
            self.assertEqual(b"/usr/bin/im.elf\0" in hook, im_target, form)

    def test_joint_archive_adds_the_auto_on_wifisync_and_passes_the_installer_validation(self) -> None:
        self.assertEqual(list(_tar_members(self.out["standalone"] / "card/MLV2.TAR")), JOINT_MEMBERS[:5])
        joint = self.out["joint"]
        members = _tar_members(joint / "card/MLV2.TAR")
        self.assertEqual(list(members), JOINT_MEMBERS)
        for name, digest in PINNED_ASSETS.items():
            self.assertEqual(hashlib.sha256(members[name]).hexdigest(), digest, name)
        sd_mod = members["WiFiSync.mod"]
        mm_mod = (joint / "wifisync" / "WiFiSync.mod").read_bytes()  # the same build's Mod Manager pack
        self.assertEqual(_smod_flags(sd_mod), 0x2C)
        self.assertEqual(_smod_flags(mm_mod), 0x24)
        self.assertEqual(sd_mod[:8] + sd_mod[12:], mm_mod[:8] + mm_mod[12:], "only the flags word differs")
        info = inst6400.validate_sd_build(joint)
        self.assertEqual(info["tar_members"], JOINT_MEMBERS)
        self.assertLessEqual((joint / "card/MLV2.TAR").stat().st_size, inst6400.MAX_CARD_ARCHIVE)

    def test_joint_archive_holds_the_small_guard_and_fits_the_cameras_tmp_bt(self) -> None:
        joint = self.out["joint"]
        guard = _tar_members(joint / "card/MLV2.TAR")["guard"]
        self.assertEqual(guard, (joint / "companion/mlv2_guard_compact.elf").read_bytes())
        self.assertLess(len(guard), 20_000)
        self.assertLessEqual(package_mlv2_sd.tmp_bt_peak((joint / "card/MLV2.TAR").read_bytes()), 1_048_576)


class Ilce6400InstallerTests(unittest.TestCase):
    def test_validate_sd_build_and_closed_default_entry(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            good = tdir / "fw200-good"
            _make_fw200_sd_build(good)
            info = inst6400.validate_sd_build(good)
            self.assertEqual(info["shim_addr"], "0x5662800")

            bad_shim = tdir / "fw200-bad-shim"
            _make_fw200_sd_build(bad_shim, shim_addr=0x05D76800)
            with self.assertRaisesRegex(ValueError, "0x5662800"):
                inst6400.validate_sd_build(bad_shim)

            arr = tdir / "fw200-arr"
            _make_fw200_sd_build(arr, include_arrivederci=True)
            with self.assertRaisesRegex(ValueError, "Arrivederci.mod"):
                inst6400.validate_sd_build(arr)
            info_arr = inst6400.validate_sd_build(arr, allow_arrivederci=True)
            self.assertIn("Arrivederci.mod", info_arr["tar_members"])

            for mode in ("install", "uninstall", "full-install", "full-uninstall"):
                self.assertEqual(inst6400.main(["--mode", mode, "--build", str(good)]), 2)

    @unittest.skipUnless(os.name != "nt" and shutil.which("sh") and shutil.which("sha256sum"), "requires POSIX sh and sha256sum")
    def test_worker_install_and_full_uninstall_overlay_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            bdir = tdir / "build"
            _make_fw200_sd_build(bdir)
            info = inst6400.validate_sd_build(bdir)

            setting = tdir / "setting"
            etc = tdir / "etc"
            stage = tdir / "stage"
            setting.mkdir()
            etc.mkdir()
            stage.mkdir()
            (setting / "Backup.bin").write_bytes(b"BACKUP")
            (setting / "disable_sd_boot").write_bytes(b"1")
            (etc / "toprc").write_bytes(b"TOPRC")
            (etc / "ld.so.preload").write_text("/setting/other_lib.so\n", encoding="ascii")

            nonce = "a" * 32
            companions = info["companions"]
            for key, st_name in (
                ("hook", f"sdboot_{nonce}_hook"),
                ("sh", f"sdboot_{nonce}_sh"),
                ("read", f"sdboot_{nonce}_read"),
            ):
                (stage / st_name).write_bytes(Path(str(companions[key]["path"])).read_bytes())

            inst_sh = inst6400.build_worker_script(mode="install", nonce=nonce, companions=companions)
            uninst_sh = inst6400.build_worker_script(mode="uninstall", nonce=nonce)

            done_file = stage / f"sdboot_{nonce}.done"
            out_log = stage / "out.txt"
            env = dict(
                os.environ,
                MLV2_TEST_SETTING_ROOT=str(setting),
                MLV2_TEST_ETC_ROOT=str(etc),
                MLV2_TEST_STAGE_DIR=str(stage),
                MLV2_TEST_DONE_FILE=str(done_file),
                MLV2_TEST_OUT_LOG=str(out_log),
                MLV2_TEST_SKIP_MOUNT_CHECK="1",
            )
            subprocess.run(["sh", "-c", inst_sh.decode("ascii")], env=env, check=True)
            self.assertEqual(done_file.read_text(encoding="ascii").strip(), f"__A6400_SDBOOT_DONE__:{nonce}:INSTALLED")
            self.assertFalse((setting / "disable_sd_boot").exists())
            self.assertEqual(
                (etc / "ld.so.preload").read_text(encoding="ascii"),
                f"/setting/other_lib.so\n{inst6400.PRELOAD_ENTRY}\n",
            )

            subprocess.run(["sh", "-c", uninst_sh.decode("ascii")], env=env, check=True)
            self.assertEqual(done_file.read_text(encoding="ascii").strip(), f"__A6400_SDBOOT_DONE__:{nonce}:UNINSTALLED")
            self.assertEqual((etc / "ld.so.preload").read_text(encoding="ascii"), "/setting/other_lib.so\n")
            self.assertFalse((setting / inst6400.HOOK_NAME).exists())
            self.assertFalse((setting / inst6400.SCRIPT_NAME).exists())
            self.assertFalse((setting / inst6400.READER_NAME).exists())


if __name__ == "__main__":
    unittest.main()
