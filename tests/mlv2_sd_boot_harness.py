"""Host harness for the ILCE-6400 FW 2.00 SD worker (``sd_boot_ilce6400.sh``).

Python because it is test glue around a POSIX shell script (tools/AGENTS.md).

The harness runs the real worker with the host's ``sh`` (dash) in the worker's
host mode, on isolated fake roots:

- persistent ``setting`` and ``etc`` trees that every simulated boot shares
  (the camera's ``/setting`` and ``/etc``);
- fresh RAM roots for each boot: ``tmp_bt`` (holding the stage and mods dirs),
  ``proc`` and ``dev``.

Stand-ins replace BusyBox, the card reader and the guard; each records its
calls. Only applets that the camera's BusyBox 1.29.3 has are modelled, and the
worker runs with an empty ``PATH``, so any external command that does not go
through ``"$bb"`` fails the run. Time is simulated: the BusyBox stand-in's
``sleep`` advances the fake ``/proc/uptime`` and applies the boot plan's
scheduled events (readiness, ``im.elf`` exiting or its PID being reused, card
removal and return), so a run is deterministic and takes well under a second.

What it catches: the worker's own logic (strike counter, boot log, cleanup and
outcomes). What it misses: real BusyBox quirks, the real reader and guard, and
the real kernel's ``/proc``.

Shared by ``tests/test_mlv2_sd_boot_strikes.py`` and the spec #65 rehearsal.
"""

from __future__ import annotations

import dataclasses
import hashlib
import io
import os
import re
import shutil
import stat
import subprocess
import tarfile
from collections.abc import Iterable, Mapping
from pathlib import Path

from project_paths import PROJECT_ROOT

WORKER = PROJECT_ROOT / "tools" / "native_camera" / "mlv2" / "sd_boot_ilce6400.sh"

HOST_SWITCH = "MLV2_SD_HOST"
# Every override host mode requires; the worker refuses to start without any of them.
HOST_OVERRIDES = (
    "MLV2_SD_HOST_BUSYBOX",
    "MLV2_SD_HOST_STAGE",
    "MLV2_SD_HOST_MODS",
    "MLV2_SD_HOST_READER",
    "MLV2_SD_HOST_SETTING",
    "MLV2_SD_HOST_PROC",
    "MLV2_SD_HOST_CARD_DEV",
    "MLV2_SD_HOST_GUARD",
    "MLV2_SD_HOST_CLEAR_SECS",
)
CTL_ENV = "MLV2_SD_HARNESS_CTL"
HOST_PATH_ENV = "MLV2_SD_HARNESS_PATH"

STRIKES = "mlv2_sd_strikes"
BOOT_LOG = "mlv2_sd_boot.log"
# The worker's only permitted /setting writes: the two files and their replacements.
SETTING_WRITES = frozenset({STRIKES, BOOT_LOG, f"{STRIKES}.tmp", f"{BOOT_LOG}.tmp"})
GUARD_CHECK_OK = "STATE hooks=stock v1_build=-1 shim=zero"
# What mlv2_guard.c prints for one `guard install`. GUARD_INSTALLED is boot 7 of the
# emulated camera (ticket #72) and GUARD_FREEZE_93 is boot 4; the other two are the
# same lines with the codes freeze() and resume() give those failures. Exit code: 0
# for MLV2_RESULT=0, else 1, as main() returns.
_GUARD_TARGET = "TARGET /proc/321 view_bias=fdb54000 testcmd_bias=ff721000"
GUARD_INSTALLED = (
    f"{_GUARD_TARGET}\n"
    "FREEZE threads=173\n"
    "STATE hooks=stock v1_build=-1 shim=zero\n"
    "INSTALLED shim=04d83800..04d83c90 hooks=04d83b85,04d83bd5,04d83be5\n"
    "RESUME count=173 result=0\n"
    "MLV2_RESULT=0 changed=1"
)
# A thread could not be attached, and every thread stopped so far was let go.
GUARD_FREEZE_93 = f"{_GUARD_TARGET}\nRESUME count=160 result=0\nMLV2_RESULT=-93 freeze"
# The same, but a stopped thread could not be let go.
GUARD_FREEZE_93_NOT_RESUMED = (
    f"{_GUARD_TARGET}\nRESUME count=159 result=-92\nMLV2_RESULT=-93 freeze"
)
# The thread list changed during the freeze: another failure, with a clean resume.
GUARD_FREEZE_95 = f"{_GUARD_TARGET}\nRESUME count=173 result=0\nMLV2_RESULT=-95 freeze"
OUTCOMES = (
    "MLV2_SD_NOT_READY",
    "MLV2_SD_PACKAGE_UNAVAILABLE",
    "MLV2_SD_UNPACK_FAILED",
    "MLV2_SD_GUARD_CHECK_FAILED",
    "MLV2_SD_STRIKE_STOP",
    "MLV2_SD_STAGE_FAILED",
    "MLV2_SD_GUARD_RETRY",
    "MLV2_SD_GUARD_FAILED",
    "MLV2_SD_INSTALLED",
    "MLV2_SD_STRIKES_CLEARED",
    "MLV2_SD_REACTIVATED",
)

# Applet table of the camera's /bin/busybox (BusyBox v1.29.3, rootfs nflasha7,
# sha256 e68d416a...4904e), read with REA from its packed name list, in its order.
# No head, printf or stat.
_CAMERA_APPLET_TABLE = """
    [ [[ acpid arch ash base64 basename beep blkdiscard blockdev bootchartd bunzip2 bzcat cat
    chgrp chmod chown chroot cmp conspy cp cpio cut date dd dhcprelay dirname dmesg
    dnsdomainname dumpleases echo egrep env expr factor fallocate false fatattr fgconsole
    fgrep flock freeramdisk fsfreeze fstrim fsync ftpd ftpget ftpput fuser getty grep groups
    gunzip gzip halt hexedit i2cdetect i2cdump i2cget i2cset ifconfig ifdown ifplugd ifup
    insmod ionice iostat ipneigh kill killall klogd link linux32 linux64 linuxrc ln logger
    login ls lsmod lsof lspci lsscsi lsusb lzcat lzma lzop md5sum mkdir mkdosfs mke2fs mkfifo
    mkfs.ext2 mkfs.vfat mknod mkpasswd mktemp modinfo modprobe mount mpstat mv nanddump
    nandwrite nbd-client nl nproc ntpd nuke partprobe paste pidof ping ping6 pivot_root pmap
    poweroff powertop pstree pwd pwdx readlink reboot resume rev rm rmdir rmmod route run-init
    scriptreplay sed setfattr setpriv setserial sfdisk sh sha1sum sha256sum sha3sum sha512sum
    shred shuf sleep smemcap sort ssl_client stty svc svok swapoff swapon switch_root sync
    syslogd tail tar taskset tc test timeout touch traceroute6 true truncate tunctl ubiattach
    ubidetach ubimkvol ubirename ubirmvol ubirsvol ubiupdatevol udhcpc udhcpd uevent umount
    uname uniq unlink unshare unxz usleep vconfig volname wc whois xargs xxd xz xzcat zcat
"""
CAMERA_BUSYBOX_APPLETS = frozenset(_CAMERA_APPLET_TABLE.split())
# Applets the stand-in passes to the host's tool of the same name.
HOST_APPLETS = frozenset(
    {
        "cat",
        "chmod",
        "cut",
        "dd",
        "grep",
        "mkdir",
        "mv",
        "rm",
        "rmdir",
        "sed",
        "sha1sum",
        "sha256sum",
        "tail",
        "tar",
        "wc",
    }
)
# Applets the stand-in models itself: sleep moves the fake clock, sync succeeds,
# dmesg prints the plan's kernel log, mount always fails, timeout runs its command without a limit.
MODELLED_APPLETS = HOST_APPLETS | {"dmesg", "mount", "sleep", "sync", "timeout", "true"}

IM_PID = 321
IM_START_TICKS = 1500
IM_REUSED_START_TICKS = 98765

_RECORD = r"""
us=$(printf '\037')
record() {
    rec=$1
    shift
    for a in "$@"; do rec="$rec$us$a"; done
    printf '%s\n' "$rec" >> "$ctl/CALLS"
}
"""

_BUSYBOX = (
    r"""#!/bin/sh
# BusyBox stand-in (tests/mlv2_sd_boot_harness.py): records the call, applies
# injected failures, then runs the applet.
ctl=${MLV2_SD_HARNESS_CTL:?}
PATH=${MLV2_SD_HARNESS_PATH:?}
"""
    + _RECORD.replace("CALLS", "busybox.calls")
    + r"""
record "$@"
call="$*"
if [ -f "$ctl/fail" ]; then
    n=0
    while IFS=' ' read -r skip pat; do
        n=$((n + 1))
        case "$call" in
            $pat)
                seen=0
                if [ -f "$ctl/fail.$n" ]; then read -r seen < "$ctl/fail.$n"; fi
                seen=$((seen + 1))
                echo "$seen" > "$ctl/fail.$n"
                if [ "$seen" -gt "$skip" ]; then
                    echo "busybox stand-in: injected failure: $call" >&2
                    exit 1
                fi
                ;;
        esac
    done < "$ctl/fail"
fi
applet=${1:?}
shift
case "$applet" in
    HOST_APPLETS)
        exec "$applet" "$@"
        ;;
    true | sync)
        exit 0
        ;;
    mount)
        exit 1
        ;;
    dmesg)
        exec cat "$ctl/dmesg"
        ;;
    timeout)
        if [ "${1:-}" = -t ]; then shift; fi
        shift
        exec "$@"
        ;;
    sleep)
        n=${1:-1}
        case "$n" in '' | *[!0-9]*) n=1 ;; esac
        up=$(cut -d' ' -f1 "$MLV2_SD_HOST_PROC/uptime")
        now=$((${up%%.*} + n))
        echo "$now.00 $now.00" > "$MLV2_SD_HOST_PROC/uptime"
        read -r limit < "$ctl/clock_limit"
        if [ "$now" -gt "$limit" ]; then
            : > "$ctl/clock_limit_hit"
            exit 1
        fi
        done_n=0
        if [ -f "$ctl/events.done" ]; then read -r done_n < "$ctl/events.done"; fi
        i=0
        while read -r due src dst; do
            i=$((i + 1))
            if [ "$i" -le "$done_n" ]; then continue; fi
            if [ "$due" -gt "$now" ]; then break; fi
            if ! mv -f "$src" "$dst"; then
                echo "$due $src $dst" >> "$ctl/event_failed"
            fi
            done_n=$i
        done < "$ctl/events"
        echo "$done_n" > "$ctl/events.done"
        exit 0
        ;;
esac
echo "busybox stand-in: applet not modelled: $applet" >&2
exit 127
""".replace("HOST_APPLETS", " | ".join(sorted(HOST_APPLETS)))
)

_READER = (
    r"""#!/bin/sh
# Card reader stand-in: copies the card's MLV2.TAR to the stage while the card
# is present; rc 3 means no card, as the real reader's open failure.
ctl=${MLV2_SD_HARNESS_CTL:?}
PATH=${MLV2_SD_HARNESS_PATH:?}
"""
    + _RECORD.replace("CALLS", "reader.calls")
    + r"""
record reader "$@"
if [ "$#" -eq 0 ]; then
    [ -e "$ctl/card/present" ] || exit 3
    cat "$ctl/card/MLV2.TAR" > "$MLV2_SD_HOST_STAGE/card.tar" || exit 2
    exit 0
fi
if [ "$#" -eq 1 ] && [ "$1" = --present ]; then
    [ -e "$ctl/card/present" ] || exit 3
    exit 0
fi
exit 2
"""
)

_GUARD = (
    r"""#!/bin/sh
# Guard stand-in: prints the planned check state and install output, and returns the
# codes that go with them. Install runs past the plan repeat its last one.
ctl=${MLV2_SD_HARNESS_CTL:?}
PATH=${MLV2_SD_HARNESS_PATH:?}
"""
    + _RECORD.replace("CALLS", "guard.calls")
    + r"""
record guard "$@"
case "${1:-}" in
    check)
        cat "$ctl/guard.check_out"
        read -r rc < "$ctl/guard.check_rc"
        exit "$rc"
        ;;
    install)
        n=0
        if [ -f "$ctl/guard.installs" ]; then read -r n < "$ctl/guard.installs"; fi
        n=$((n + 1))
        if [ ! -f "$ctl/guard.install_out.$n" ]; then n=$((n - 1)); fi
        echo "$n" > "$ctl/guard.installs"
        cat "$ctl/guard.install_out.$n"
        read -r rc < "$ctl/guard.install_rc.$n"
        exit "$rc"
        ;;
esac
exit 2
"""
)


def make_card_tar(members: Mapping[str, bytes] | None = None) -> bytes:
    """A deterministic USTAR ``MLV2.TAR`` with synthetic members."""
    if members is None:
        members = {
            "guard": b"GUARD-STAND-IN",
            "mlv2.req": b"ML2QREQ",
            "core.bin": b"MLCRCORE",
            "MenuTouchFull.mod": b"SMODMTF",
            "ModsTabIcon.rle": b"RLEICON",
        }
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        for name, data in members.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mode = 0o600
            info.mtime = 0
            tf.addfile(info, io.BytesIO(data))
    return buf.getvalue()


def proc_stat_line(pid: int, comm: str, start_ticks: int) -> str:
    """A 52-field ``/proc/<pid>/stat`` line whose field 22 is ``start_ticks``."""
    fields = [
        str(pid),
        f"({comm})",
        "S",
        "1",
        str(pid),
        str(pid),
        "0",
        "-1",
        "4194560",
        "1200",
        "0",
        "0",
        "0",
        "50",
        "20",
        "0",
        "0",
        "20",
        "0",
        "12",
        "0",
        str(start_ticks),
        "123456789",
        "2000",
    ]
    fields += ["0"] * (52 - len(fields))
    return " ".join(fields) + "\n"


def proc_status(tid: int, name: str) -> str:
    """The lines of ``/proc/<pid>/task/<tid>/status`` around the signal masks."""
    return (
        f"Name:\t{name}\nState:\tS (sleeping)\nTgid:\t{IM_PID}\nPid:\t{tid}\n"
        "TracerPid:\t0\nThreads:\t3\nSigQ:\t0/1500\nSigPnd:\t0000000000000400\n"
        "ShdPnd:\t0000000000000000\nSigBlk:\tfffffffe7ffbfeff\n"
        "SigIgn:\t0000000000001000\nCapBnd:\tffffffffffffffff\n"
    )


@dataclasses.dataclass(frozen=True)
class BootPlan:
    """One simulated cold boot. Times are seconds of fake uptime after the boot starts."""

    # When the card device and a single im.elf with both libraries mapped appear; None is never.
    ready_at: int | None = 0
    # When im.elf exits (its /proc entry goes away); None is never.
    im_exit_at: int | None = 30
    # When im.elf's PID is taken by another im.elf with a later start time.
    im_pid_reused_at: int | None = None
    # Whether the card with the package is in at boot.
    card: bool = True
    card_removed_at: int | None = None
    card_returned_at: int | None = None
    # When the core's stop acknowledgment (sd-stopped) appears in the stage dir.
    stop_ack_at: int | None = None
    guard_check_output: str = GUARD_CHECK_OK
    guard_check_rc: int = 0
    # What each `guard install` run of the boot prints, in order; the exit code follows from it.
    guard_installs: tuple[str, ...] = (GUARD_INSTALLED,)
    # Injected BusyBox failures: (calls to let through first, shell glob over "applet args...").
    fail: tuple[tuple[int, str], ...] = ()
    # Whether /proc/sys/kernel/random/boot_id exists.
    kernel_boot_id: bool = True
    # im.elf's threads as (tid, name, wchan); none leaves /proc/<pid>/task out, which the
    # shipped worker never reads.
    im_threads: tuple[tuple[int, str, str], ...] = ()
    # What dmesg prints.
    kernel_log: str = ""
    tmp_bt_mounted: bool = True
    uptime_start: int = 20
    # Fake-time ceiling: a sleep past it fails the run (catches a worker that never ends).
    clock_limit: int = 900
    # Environment overrides to leave out, and extra variables (set last).
    drop_env: tuple[str, ...] = ()
    env: tuple[tuple[str, str], ...] = ()


@dataclasses.dataclass(frozen=True)
class BootDirs:
    boot: Path
    tmp_bt: Path
    stage: Path
    mods: Path
    proc: Path
    dev: Path
    ctl: Path
    wings: Path
    graveyard: Path


@dataclasses.dataclass(frozen=True)
class BootResult:
    index: int
    rc: int
    stdout: str
    stderr: str
    # The id the worker's log lines must start with, from the files the harness wrote.
    boot_id: str
    busybox_calls: tuple[tuple[str, ...], ...]
    reader_calls: tuple[tuple[str, ...], ...]
    guard_calls: tuple[tuple[str, ...], ...]
    # /tmp_bt/mlv2/receipt when the stage dir survived cleanup, else None.
    receipt: str | None
    # Paths under the persistent roots that were created, changed or removed.
    setting_changes: frozenset[str]
    etc_changes: frozenset[str]
    clock_limit_hit: bool
    uptime_end: int
    dirs: BootDirs

    @property
    def installed(self) -> bool:
        return ("guard", "install", "mlv2.req") in self.guard_calls


def _snapshot(root: Path) -> dict[str, tuple[object, ...]]:
    """Path -> identity of everything under ``root``; any write changes an entry."""
    out: dict[str, tuple[object, ...]] = {}
    for dirpath, dirnames, filenames in os.walk(root):
        for name in sorted(dirnames + filenames):
            path = Path(dirpath) / name
            st = path.lstat()
            ident: tuple[object, ...] = (
                st.st_mode,
                st.st_ino,
                st.st_size,
                st.st_mtime_ns,
            )
            if stat.S_ISLNK(st.st_mode):
                ident += (os.readlink(path),)
            elif stat.S_ISREG(st.st_mode):
                try:
                    ident += (hashlib.sha256(path.read_bytes()).hexdigest(),)
                except OSError:
                    ident += ("unreadable",)
            out[path.relative_to(root).as_posix()] = ident
    return out


def _changes(
    before: Mapping[str, object], after: Mapping[str, object]
) -> frozenset[str]:
    return frozenset(
        k for k in before.keys() | after.keys() if before.get(k) != after.get(k)
    )


def _calls(path: Path) -> tuple[tuple[str, ...], ...]:
    if not path.exists():
        return ()
    return tuple(
        tuple(line.split("\x1f"))
        for line in path.read_text(encoding="utf-8").splitlines()
    )


class SdBootRig:
    """A fake camera: persistent ``/setting`` and ``/etc``, one worker run per :meth:`boot`."""

    def __init__(
        self,
        root: Path,
        *,
        worker: Path = WORKER,
        setting: Path | None = None,
        etc: Path | None = None,
        card_tar: bytes | None = None,
        digest: str | None = None,
        clear_secs: int = 6,
        wall_timeout: float = 60.0,
    ) -> None:
        root = root.resolve()
        if re.search(r"\s", str(root)):
            raise ValueError(f"harness root must not contain whitespace: {root}")
        self.root = root
        self.worker = worker
        self.setting = setting if setting is not None else root / "setting"
        self.etc = etc if etc is not None else root / "etc"
        self.setting.mkdir(parents=True, exist_ok=True)
        if etc is None:
            self.etc.mkdir(parents=True, exist_ok=True)
            (self.etc / "toprc").write_bytes(b"TOPRC")
        self.card_tar = card_tar if card_tar is not None else make_card_tar()
        self.digest = (
            digest if digest is not None else hashlib.sha256(self.card_tar).hexdigest()
        )
        self.clear_secs = clear_secs
        self.wall_timeout = wall_timeout
        sh = shutil.which("sh")
        if sh is None:
            raise FileNotFoundError("the harness needs a POSIX sh on PATH")
        self.sh = sh
        self.bin = root / "bin"
        self.bin.mkdir(parents=True, exist_ok=True)
        for name, text in (
            ("busybox", _BUSYBOX),
            ("reader", _READER),
            ("guard", _GUARD),
        ):
            path = self.bin / name
            path.write_text(text, encoding="ascii")
            path.chmod(0o755)
        self.boots: list[BootResult] = []

    # Persistent state readers.
    @property
    def strikes_path(self) -> Path:
        return self.setting / STRIKES

    @property
    def log_path(self) -> Path:
        return self.setting / BOOT_LOG

    def strikes(self) -> bytes | None:
        return self.strikes_path.read_bytes() if self.strikes_path.exists() else None

    def log_lines(self) -> list[str]:
        if not self.log_path.exists():
            return []
        return self.log_path.read_text(encoding="ascii").splitlines()

    def boot_id_for(self, index: int) -> str:
        return f"b007{index:04x}"

    def boot(self, plan: BootPlan | None = None, /, **changes: object) -> BootResult:
        plan = dataclasses.replace(plan or BootPlan(), **changes)  # type: ignore[arg-type]
        index = len(self.boots) + 1
        dirs = self._fresh_ram(index)
        self._prepare(plan, dirs, index)
        env = self._env(plan, dirs)
        before = (_snapshot(self.setting), _snapshot(self.etc))
        with self.worker.open("r", encoding="ascii") as fh:
            fh.readline()
            packaged = fh.readline().startswith("set -- ")
        # A packaged worker pins its digest with "set --" on line 2; the template takes it as $1.
        args = [] if packaged else [self.digest]
        proc = subprocess.run(
            [self.sh, str(self.worker), *args],
            cwd=dirs.boot,
            env=env,
            capture_output=True,
            text=True,
            timeout=self.wall_timeout,
            check=False,
        )
        event_failed = dirs.ctl / "event_failed"
        if event_failed.exists():
            raise RuntimeError(
                f"boot plan event could not be applied: {event_failed.read_text(encoding='ascii')}"
            )
        receipt_path = dirs.stage / "receipt"
        uptime = (dirs.proc / "uptime").read_text(encoding="ascii").split()[0]
        # The worker reads its boot id once, at start, before any sleep.
        if plan.kernel_boot_id:
            boot_id = self.boot_id_for(index)
        else:
            boot_id = f"{plan.uptime_start}.00"
        result = BootResult(
            index=index,
            rc=proc.returncode,
            stdout=proc.stdout,
            stderr=proc.stderr,
            boot_id=boot_id,
            busybox_calls=_calls(dirs.ctl / "busybox.calls"),
            reader_calls=_calls(dirs.ctl / "reader.calls"),
            guard_calls=_calls(dirs.ctl / "guard.calls"),
            receipt=receipt_path.read_text(encoding="utf-8")
            if receipt_path.exists()
            else None,
            setting_changes=_changes(before[0], _snapshot(self.setting)),
            etc_changes=_changes(before[1], _snapshot(self.etc)),
            clock_limit_hit=(dirs.ctl / "clock_limit_hit").exists(),
            uptime_end=int(uptime.split(".")[0]),
            dirs=dirs,
        )
        self.boots.append(result)
        return result

    def _fresh_ram(self, index: int) -> BootDirs:
        boot = self.root / "boots" / f"{index:02d}"
        if boot.exists():
            raise FileExistsError(boot)
        tmp_bt = boot / "tmp_bt"
        dirs = BootDirs(
            boot=boot,
            tmp_bt=tmp_bt,
            stage=tmp_bt / "mlv2",
            mods=tmp_bt / "mods",
            proc=boot / "proc",
            dev=boot / "dev",
            ctl=boot / "ctl",
            wings=boot / "wings",
            graveyard=boot / "graveyard",
        )
        for d in (
            tmp_bt,
            dirs.proc,
            dirs.dev,
            dirs.ctl / "card",
            dirs.ctl / "nopath",
            dirs.wings,
            dirs.graveyard,
        ):
            d.mkdir(parents=True)
        return dirs

    def _prepare(self, plan: BootPlan, dirs: BootDirs, index: int) -> None:
        start = plan.uptime_start
        proc = dirs.proc
        mounts = [
            "rootfs / rootfs rw 0 0",
            "/dev/nflasha2 /setting vfat rw,noatime 0 0",
        ]
        if plan.tmp_bt_mounted:
            mounts.append("tmpfs /tmp_bt tmpfs rw,relatime,size=4096k 0 0")
        (proc / "mounts").write_text("\n".join(mounts) + "\n", encoding="ascii")
        (proc / "uptime").write_text(f"{start}.00 {start}.00\n", encoding="ascii")
        if plan.kernel_boot_id:
            (proc / "sys/kernel/random").mkdir(parents=True)
            (proc / "sys/kernel/random/boot_id").write_text(
                f"{self.boot_id_for(index)}-1c2d-4e5f-8a9b-0c1d2e3f4a5b\n",
                encoding="ascii",
            )
        init = proc / "1"
        init.mkdir()
        (init / "comm").write_text("init\n", encoding="ascii")
        (init / "stat").write_text(proc_stat_line(1, "init", 5), encoding="ascii")

        # im.elf and the card device, built in the wings and moved in at readiness.
        im_wing = dirs.wings / f"proc-{IM_PID}"
        im_wing.mkdir()
        (im_wing / "comm").write_text("im.elf\n", encoding="ascii")
        (im_wing / "maps").write_text(
            "00008000-0000d000 r-xp 00000000 1f:0f 101        /usr/bin/im.elf\n"
            "40000000-40100000 r-xp 00000000 1f:0f 102        /usr/lib/libtestcmd.so\n"
            "40200000-40800000 r-xp 00000000 1f:0f 103        /usr/lib/viewUnified2.so\n",
            encoding="ascii",
        )
        (im_wing / "stat").write_text(
            proc_stat_line(IM_PID, "im.elf", IM_START_TICKS), encoding="ascii"
        )
        for tid, name, wchan in plan.im_threads:
            task = im_wing / "task" / str(tid)
            task.mkdir(parents=True)
            (task / "stat").write_text(
                proc_stat_line(tid, name, IM_START_TICKS), encoding="ascii"
            )
            # The kernel writes no newline after wchan.
            (task / "wchan").write_text(wchan, encoding="ascii")
            (task / "status").write_text(proc_status(tid, name), encoding="ascii")
        (dirs.ctl / "dmesg").write_text(plan.kernel_log, encoding="ascii")
        (dirs.wings / "mmca1").write_bytes(b"")
        reused_stat = dirs.wings / "stat-reused"
        reused_stat.write_text(
            proc_stat_line(IM_PID, "im.elf", IM_REUSED_START_TICKS), encoding="ascii"
        )
        (dirs.wings / "present").write_bytes(b"")
        (dirs.wings / "sd-stopped").write_bytes(b"")

        card = dirs.ctl / "card"
        (card / "MLV2.TAR").write_bytes(self.card_tar)
        if plan.card:
            (card / "present").write_bytes(b"")

        events: list[tuple[int, Path, Path]] = []
        if plan.ready_at is not None:
            events.append((plan.ready_at, im_wing, proc / str(IM_PID)))
            events.append((plan.ready_at, dirs.wings / "mmca1", dirs.dev / "mmca1"))
        # An im.elf that never appears can neither exit nor lose its PID.
        if plan.im_pid_reused_at is not None and plan.ready_at is not None:
            events.append(
                (plan.im_pid_reused_at, reused_stat, proc / str(IM_PID) / "stat")
            )
        if plan.im_exit_at is not None and plan.ready_at is not None:
            events.append(
                (plan.im_exit_at, proc / str(IM_PID), dirs.graveyard / f"proc-{IM_PID}")
            )
        if plan.card_removed_at is not None:
            events.append(
                (plan.card_removed_at, card / "present", dirs.graveyard / "present")
            )
        if plan.card_returned_at is not None:
            events.append(
                (plan.card_returned_at, dirs.wings / "present", card / "present")
            )
        if plan.stop_ack_at is not None:
            events.append(
                (plan.stop_ack_at, dirs.wings / "sd-stopped", dirs.stage / "sd-stopped")
            )
        events.sort(key=lambda e: e[0])
        # Events due at boot start are applied before the worker runs.
        due_now = [e for e in events if e[0] <= 0]
        for _, src, dst in due_now:
            src.rename(dst)
        later = events[len(due_now) :]
        (dirs.ctl / "events").write_text(
            "".join(f"{start + t} {src} {dst}\n" for t, src, dst in later),
            encoding="ascii",
        )
        (dirs.ctl / "clock_limit").write_text(
            f"{start + plan.clock_limit}\n", encoding="ascii"
        )
        (dirs.ctl / "guard.check_out").write_text(
            plan.guard_check_output + "\n", encoding="ascii"
        )
        (dirs.ctl / "guard.check_rc").write_text(
            f"{plan.guard_check_rc}\n", encoding="ascii"
        )
        for n, output in enumerate(plan.guard_installs, start=1):
            (dirs.ctl / f"guard.install_out.{n}").write_text(
                output + "\n", encoding="ascii"
            )
            rc = 0 if "\nMLV2_RESULT=0 " in output else 1
            (dirs.ctl / f"guard.install_rc.{n}").write_text(f"{rc}\n", encoding="ascii")
        if plan.fail:
            (dirs.ctl / "fail").write_text(
                "".join(f"{skip} {pattern}\n" for skip, pattern in plan.fail),
                encoding="ascii",
            )

    def _env(self, plan: BootPlan, dirs: BootDirs) -> dict[str, str]:
        env = {
            # Empty: every external command must go through "$bb".
            "PATH": str(dirs.ctl / "nopath"),
            "LC_ALL": "C",
            CTL_ENV: str(dirs.ctl),
            HOST_PATH_ENV: os.environ.get("PATH", "/usr/bin:/bin"),
            HOST_SWITCH: "1",
            "MLV2_SD_HOST_BUSYBOX": str(self.bin / "busybox"),
            "MLV2_SD_HOST_STAGE": str(dirs.stage),
            "MLV2_SD_HOST_MODS": str(dirs.mods),
            "MLV2_SD_HOST_READER": str(self.bin / "reader"),
            "MLV2_SD_HOST_SETTING": str(self.setting),
            "MLV2_SD_HOST_PROC": str(dirs.proc),
            "MLV2_SD_HOST_CARD_DEV": str(dirs.dev / "mmca1"),
            "MLV2_SD_HOST_GUARD": str(self.bin / "guard"),
            "MLV2_SD_HOST_CLEAR_SECS": str(self.clear_secs),
        }
        for name in plan.drop_env:
            env.pop(name, None)
        env.update(dict(plan.env))
        return env


def log_with_lines(lines: Iterable[str]) -> bytes:
    """Log bytes for ``lines``, one newline-terminated line each."""
    return "".join(f"{line}\n" for line in lines).encode("ascii")
