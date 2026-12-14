"""Builds and runs the WiFiSync adapter host shim (mods/wifisync/test_adapter_shim*.c).

wifisync_mod.c is the code that runs inside Sony's im.elf; the other WiFiSync
suites run the portable core or the host server. The shim compiles the
adapter itself for the host, with its raw syscalls going to an emulator, and
runs its run_ap wrapper, worker loop, sockets, OFF and ON paths.

Linux only (the adapter passes pointers as 32-bit ints: the shim is linked
non-PIE and runs on a stack below 2 GiB); needs gcc. Skipped otherwise.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MOD = ROOT / "mods" / "wifisync"


def build_and_run(out: Path) -> subprocess.CompletedProcess:
    subprocess.run(
        [
            sys.executable,
            "-m",
            "tools.research.wifisync_embed",
            "--out",
            str(out / "wifisync_ap_script.h"),
        ],
        cwd=ROOT,
        check=True,
        capture_output=True,
        timeout=60,
    )
    exe = out / "adapter_shim"
    subprocess.run(
        [
            "gcc",
            "-std=gnu11",
            "-O1",
            "-g",
            "-no-pie",
            "-fno-pie",
            "-Wall",
            "-Wno-pointer-to-int-cast",
            "-Wno-int-to-pointer-cast",
            "-Wno-unused-function",
            "-I",
            str(out),
            "-I",
            str(MOD),
            str(MOD / "test_adapter_shim.c"),
            str(MOD / "test_adapter_shim_sys.c"),
            str(MOD / "wifisync_core.c"),
            # the universal mod's units (the shim stands in for the resolver's camera reads)
            *(
                str(MOD / f"{u}.c")
                for u in (
                    "wifisync_resolver",
                    "wifisync_trampoline",
                    "wifisync_trust",
                    "wifisync_pin",
                    "wifisync_pin_rs",
                    "wifisync_camclk",
                    "wifisync_camclk_rs",
                )
            ),
            "-lpthread",
            "-o",
            str(exe),
        ],
        check=True,
        capture_output=True,
        text=True,
        timeout=120,
    )
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)


@unittest.skipUnless(
    sys.platform.startswith("linux") and shutil.which("gcc"),
    "the adapter shim needs Linux and gcc",
)
class AdapterShimTest(unittest.TestCase):
    def test_adapter_shim(self) -> None:
        with tempfile.TemporaryDirectory(prefix="wifisync-shim-") as tmp:
            try:
                r = build_and_run(Path(tmp))
            except subprocess.CalledProcessError as exc:
                self.fail(f"shim build failed:\n{exc.stdout}\n{exc.stderr}")
        fails = [line for line in r.stdout.splitlines() if line.startswith("FAIL")]
        self.assertEqual(fails, [], r.stdout[-4000:])
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        self.assertRegex(r.stdout, r"checks=[1-9][0-9]* failures=0")


if __name__ == "__main__":
    unittest.main()
