"""When the SD boot preload hook (``sd_boot_hook.c``) starts its worker, on every body target."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from typing import ClassVar

from project_paths import PROJECT_ROOT

MLV2 = PROJECT_ROOT / "tools" / "native_camera" / "mlv2"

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

    FORMS: ClassVar[dict[str, tuple[str, ...]]] = {
        "joint": (),
        "ilce6400 standalone": ("-DMLV2_TARGET_ILCE6400_STANDALONE=1",),
        "ilce6400a": ("-DMLV2_TARGET_ILCE6400A=1",),
        "a6100": ("-DMLV2_TARGET_A6100=1",),
        "ilce7rm4a": ("-DMLV2_TARGET_ILCE7RM4A=1",),
    }

    binaries: ClassVar[dict[str, Path]]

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
