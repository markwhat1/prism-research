"""Prepare SD card (`MLV2.TAR`) and install/uninstall Option B standalone SD auto-boot on ILCE-6400 FW 2.00 (8.2.6.0).

Modes:
  - ``prep-card``: Copy verified ``MLV2.TAR`` to the root of a FAT32/exFAT SD card and verify readback.
  - ``dry-run``: Offline validation of companion binaries, ``MLV2.TAR`` digest pinning, and worker scripts.
  - ``install`` / ``uninstall`` / ``full-install`` / ``full-uninstall``: Closed by default; physical
    ILCE-6400 FW 2.00 (054C:0CA8 -> 054C:0336) Jiritsu deployment requires explicit owner flags and
    a qualified FW 2.00 ``libJit.so`` session. Disposable QEMU ``/setting`` + ``/etc`` overlay
    verification uses ``build_worker_script`` directly without touching any physical camera.
  - ``backup-etc`` / ``install`` / ``uninstall`` with ``--transport debugger`` (spec #65): the one
    open camera path. It needs the three owner flags, prints its plan and does nothing without
    ``--yes``. ``--debugger-cmd`` is a command prefix that runs ``-m tools.camera_debugger``
    without a subcommand (on cad-doctor: Windows Python through ``pwsh.exe -File`` and a wrapper
    that hands its arguments on unchanged; quote a backslash path in single quotes). The installer
    appends ``info``, ``push LOCAL REMOTE``, ``exec COMMAND`` or ``read PATH --output FILE --limit N``
    as separate arguments. A prefix whose program ends in ``.exe`` gets Windows paths for local
    files (``wslpath -w``). ``backup-etc`` reads the ``/etc`` partition twice, read-only, into a
    new ``--output-dir`` under ``artifacts/`` and writes ``backup-receipt.json`` beside the images.
    ``install`` refuses without a matching ``--backup-receipt`` and unless ``/etc/ld.so.preload``
    holds the USB debugger's entry; it stages its files under ``/tmp/jiritsu/sdboot_<nonce>_stage``,
    starts the worker detached with one ``exec``, polls the worker's done file and reads every
    result back. ``--inert`` keeps ``/setting/disable_sd_boot``. ``full-install`` and
    ``full-uninstall`` stay closed under every flag combination.
  - ``clear-lock --lock-nonce NONCE`` with ``--transport debugger``: every mode that writes holds one
    lock on the camera, in RAM. A worker gives it up after its receipt; one that died leaves it.
    This supervised step takes it from the named run, and refuses while that run's worker is alive.
  - ``repair-preload --preload-copy FILE --preload-sha256 HEX`` with ``--transport debugger``: puts
    the original ``/etc/ld.so.preload`` an install saved back over a damaged, empty or missing one.
    ``uninstall`` refuses such a preload. It writes nothing else.

The debugger transport stays in Python: it is glue around the Python ``tools.camera_debugger``
client and this installer (``tools/AGENTS.md``).
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime
import hashlib
import json
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tarfile
import time
from types import FrameType
from typing import Protocol, Self, cast
import uuid

from project_paths import PROJECT_ROOT
from tools.research.a6400a_sd_boot_install import (
    COMPANION_DESTS,
    DISABLE_MARKERS,
    HOOK_NAME,
    MAX_CARD_ARCHIVE,
    MAX_CONTROL_UPLOAD,
    PRELOAD_ENTRY,
    READER_NAME,
    SCRIPT_NAME,
    prep_sd_card,
    sha256_bytes,
)
from tools.research.package_mlv2_sd import TMP_BT_BYTES, tmp_bt_peak

DEFAULT_SD_BUILD = PROJECT_ROOT / "artifacts" / "tests" / "mlv2-fw200-build-1"
SHIM_CAVE_START = 0x05662000
SHIM_CAVE_END = 0x05663000

# Debugger transport (spec #65): the only camera modes that may use it.
DEBUGGER_MODES = (
    "install",
    "uninstall",
    "backup-etc",
    "clear-lock",
    "repair-preload",
)
DEBUGGER_PRELOAD_ENTRY = "/setting/usb_debug_launcher.so"
PRELOAD_PATH = "/etc/ld.so.preload"
STOCK_BAK_PATH = "/etc/ld.so.preload.stock_bak"
DISABLE_MARKER = "/setting/disable_sd_boot"
# The joint form (spec #65): its hook acts only in the debugger, and its card package is exactly this.
DEBUGGER_EXE = "/setting/a6400_usb_debugd.elf"
IM_EXE = "/usr/bin/im.elf"
JOINT_MEMBERS = [
    "guard",
    "mlv2.req",
    "core.bin",
    "MenuTouchFull.mod",
    "ModsTabIcon.rle",
    "WiFiSync.mod",
]
# /version.txt of the ILCE-6400 FW 2.00 (8.2.6.0) rootfs (docs/WIFISYNC_PORTING.md).
FW200_SYSTEM_VERSION = "38111_06.2021081003"
# The camera daemon's frame payload (a6400_usb_debugd.c DATA); an exec command must be shorter.
EXEC_PAYLOAD_LIMIT = 4064
# The vfat /etc partition and its size; backup-etc reads one byte past it to catch extra data.
ETC_PARTITION_DEVICE = "/dev/nflasha10"
ETC_PARTITION_BYTES = 12_582_912
BACKUP_RECEIPT_KIND = "a6400_sd_boot_etc_backup"
BACKUP_RECEIPT_NAME = "backup-receipt.json"
SMALL_READ_LIMIT = 64 * 1024
DONE_POLL_INTERVAL_S = 2.0
DONE_POLL_TIMEOUT_S = 180.0
# The one lock of every mode that writes: a directory made by an atomic mkdir in the stage exec. It is on
# /tmp_bt, the camera's tmpfs, because /tmp is the vfat partition of /etc (evidence 0086) and would keep a
# lock across a reboot. It holds `nonce` (the holder's) and, once that worker runs, `worker.<nonce>`.
LOCK_PATH = "/tmp_bt/a6400_sdboot.lock"
LOCK_NONCE_PATH = f"{LOCK_PATH}/nonce"
# Line tags the stage exec, the launch exec and the worker print.
LOCKED_TAG = "__A6400_SDBOOT_LOCKED__"
UNLOCK_TAG = "__A6400_SDBOOT_UNLOCKED__"
STAGE_TAG = "__A6400_SDBOOT_STAGE__"
LAUNCH_TAG = "__A6400_SDBOOT_LAUNCHED__"
DONE_TAG = "__A6400_SDBOOT_DONE__"
FAIL_TAG = "__A6400_SDBOOT_FAIL__"
# Exit codes of the debugger modes: refused, or interrupted before the stage, so no camera change; stopped
# with a known state, every file read back if a worker was launched; stopped with the camera state unknown: an
# interrupt once the stage began, and after the launch any lost answer, local error or incomplete read-back.
RC_REFUSED = 2
RC_FAILED = 3
RC_UNKNOWN = 4


def sha1_bytes(data: bytes) -> str:
    return hashlib.sha1(data).hexdigest()


def validate_sd_build(
    build_dir: Path, *, allow_arrivederci: bool = False
) -> dict[str, object]:
    """Validate an ILCE-6400 FW 2.00 (8.2.6.0) Option B build directory and its pinned archive digest."""
    build_dir = build_dir.resolve()
    info = json.loads((build_dir / "build.json").read_text(encoding="utf-8"))
    shim_addr = int(str(info["shim"]["addr"]), 16)
    if not (SHIM_CAVE_START <= shim_addr < SHIM_CAVE_END):
        raise ValueError(
            f"Build at {build_dir} has shim addr {hex(shim_addr)}, "
            f"expected ILCE-6400 FW 2.00 {hex(0x05662800)} cave"
        )

    hook_path = build_dir / "companion" / HOOK_NAME
    sh_path = build_dir / "companion" / SCRIPT_NAME
    read_path = build_dir / "companion" / READER_NAME
    tar_path = build_dir / "card" / "MLV2.TAR"
    for p in (hook_path, sh_path, read_path, tar_path):
        if not p.is_file():
            raise FileNotFoundError(f"Missing required Option B artifact: {p}")

    hook_bytes = hook_path.read_bytes()
    sh_bytes = sh_path.read_bytes()
    read_bytes = read_path.read_bytes()
    tar_bytes = tar_path.read_bytes()

    for label, blob in (
        (HOOK_NAME, hook_bytes),
        (SCRIPT_NAME, sh_bytes),
        (READER_NAME, read_bytes),
    ):
        if not (0 < len(blob) <= MAX_CONTROL_UPLOAD):
            raise ValueError(
                f"{label} is {len(blob)} bytes; must be 1..{MAX_CONTROL_UPLOAD} bytes for single-packet Jiritsu upload"
            )
    if hook_bytes[:4] != b"\x7fELF" or read_bytes[:4] != b"\x7fELF":
        raise ValueError("Companion hook/reader binaries must be valid ARM ELF files")
    if not (0 < len(tar_bytes) <= MAX_CARD_ARCHIVE):
        raise ValueError(
            f"MLV2.TAR size {len(tar_bytes)} exceeds 1 MiB card_read limit"
        )

    tar_sha = sha256_bytes(tar_bytes)
    tar_sha1 = sha1_bytes(tar_bytes)
    sh_text = sh_bytes.decode("ascii")
    m = re.search(r"^set -- ([0-9a-f]{40}|[0-9a-f]{64})$", sh_text, re.M)
    if m is None or m.group(1) not in (tar_sha, tar_sha1):
        raise ValueError(
            "mlv2_sd_boot.sh pinned digest does not match card/MLV2.TAR SHA-256/SHA-1"
        )

    with tarfile.open(tar_path, mode="r:*") as tf:
        names = [m_info.name for m_info in tf.getmembers()]
    for req_member in ("guard", "mlv2.req", "core.bin", "MenuTouchFull.mod"):
        if req_member not in names:
            raise ValueError(f"MLV2.TAR is missing required member {req_member!r}")
    if "UsbStreamingTest.mod" in names:
        raise ValueError(
            "QEMU-only UsbStreamingTest.mod must not be bundled in physical MLV2.TAR"
        )
    if not allow_arrivederci and "Arrivederci.mod" in names:
        raise ValueError(
            "Arrivederci.mod must not be bundled in default physical MLV2.TAR "
            "(color matrix persists in Backup.bin if powered off while ON; pass --allow-arrivederci to override)"
        )

    return {
        "build_dir": str(build_dir),
        "target": "ilce_6400",
        "firmware_version": "2.00 (8.2.6.0)",
        "shim_addr": hex(shim_addr),
        "tar_path": str(tar_path),
        "tar_bytes": len(tar_bytes),
        "tar_sha256": tar_sha,
        "tar_sha1": tar_sha1,
        "tar_members": names,
        "companions": {
            "hook": {
                "name": HOOK_NAME,
                "path": str(hook_path),
                "bytes": len(hook_bytes),
                "sha256": sha256_bytes(hook_bytes),
                "sha1": sha1_bytes(hook_bytes),
            },
            "sh": {
                "name": SCRIPT_NAME,
                "path": str(sh_path),
                "bytes": len(sh_bytes),
                "sha256": sha256_bytes(sh_bytes),
                "sha1": sha1_bytes(sh_bytes),
            },
            "read": {
                "name": READER_NAME,
                "path": str(read_path),
                "bytes": len(read_bytes),
                "sha256": sha256_bytes(read_bytes),
                "sha1": sha1_bytes(read_bytes),
            },
        },
    }


def check_joint_form(build_dir: Path) -> None:
    """ValueError unless the build is the joint form: the hook's paths and the exact MLV2.TAR members."""
    hook = (build_dir / "companion" / HOOK_NAME).read_bytes()
    if IM_EXE.encode("ascii") in hook:
        raise ValueError(
            f"the hook names {IM_EXE}: this is the standalone form, not the joint form"
        )
    for needed in (DEBUGGER_EXE, DISABLE_MARKER, f"/setting/{SCRIPT_NAME}"):
        if needed.encode("ascii") not in hook:
            raise ValueError(f"the hook does not name {needed}")
    with tarfile.open(build_dir / "card" / "MLV2.TAR") as card:
        names = card.getnames()
    if names != JOINT_MEMBERS:
        raise ValueError(
            f"MLV2.TAR holds {names}, not the joint package's {JOINT_MEMBERS}"
        )


def check_tmp_bt_fit(build_dir: Path) -> int:
    """Peak bytes of /tmp_bt the worker needs to unpack MLV2.TAR; ValueError if the camera's is too small."""
    peak = tmp_bt_peak((build_dir / "card" / "MLV2.TAR").read_bytes())
    if peak > TMP_BT_BYTES:
        raise ValueError(
            f"MLV2.TAR needs {peak} bytes of /tmp_bt to unpack; the camera's holds {TMP_BT_BYTES}"
        )
    return peak


def stage_paths(nonce: str) -> dict[str, str]:
    """Camera paths of one debugger run: its own stage dir, the staged files, worker and done file."""
    stage = f"/tmp/jiritsu/sdboot_{nonce}_stage"
    return {
        "dir": stage,
        "hook": f"{stage}/sdboot_{nonce}_hook",
        "sh": f"{stage}/sdboot_{nonce}_sh",
        "read": f"{stage}/sdboot_{nonce}_read",
        "preload_original": f"{stage}/sdboot_{nonce}_preload_original",
        "preload_expected": f"{stage}/sdboot_{nonce}_preload_expected",
        "worker": f"{stage}/sdboot_{nonce}_worker.sh",
        "done": f"/tmp/jiritsu/sdboot_{nonce}.done",
        "claim": f"{LOCK_PATH}/worker.{nonce}",
    }


def build_worker_script(
    *,
    mode: str,
    nonce: str,
    companions: dict[str, dict[str, object]] | None = None,
    inert: bool = False,
) -> bytes:
    """Build the bounded `/bin/sh` worker for ILCE-6400 FW 2.00 install/uninstall.

    Install creates, checks and syncs ``disable_sd_boot`` before it replaces a companion or
    publishes the preload entry. ``inert`` keeps the marker to the end and checks it again before
    the success receipt; a plain install removes it only after the preload is synced. Uninstall
    creates the marker, then removes only this installer's preload line, then the companions and
    the marker. Both never delete ``ld.so.preload.stock_bak``, and fail (no success receipt) on any
    failed write, rename or sync.

    The worker never works out preload bytes. The PC stages the original it read and the exact bytes
    to publish; the worker compares whole files with ``cmp``, where a failed read counts as a
    difference, and stops before the rename on any of them with the live file untouched.

    The worker changes nothing unless the installer lock holds its nonce. It first hard-links its PID
    and start time into the lock as ``worker.<nonce>``, which can succeed only once, so a supervised
    ``clear-lock`` can tell a worker that never started, runs or ended. It gives the lock up itself,
    as its last act, once its receipt is written; a worker that dies leaves the lock behind.
    Temporary files carry the nonce; uninstall removes the ones of every earlier run.

    ``repair-preload`` publishes the staged bytes and touches nothing else. It alone takes a live
    preload that is missing: then the PC stages no original, and the file must still be missing. It
    needs only ``/etc`` mounted, so damage elsewhere does not stop the repair.
    """
    if re.fullmatch(r"[0-9a-f]{32}", nonce) is None:
        raise ValueError("Worker nonce must be 32 lowercase hex characters")
    if mode not in ("install", "uninstall", "repair-preload"):
        raise ValueError(f"Unsupported worker mode: {mode!r}")
    if inert and mode != "install":
        raise ValueError("inert applies only to the install worker")

    if mode == "repair-preload":
        setting_mount = folder_checks = ""
        missing_original = '[ ! -e "$preload" ]'
    else:
        setting_mount = """
    run_bb grep -q ' /setting vfat rw[, ]' /proc/mounts || fail "setting_not_mounted_rw\""""
        folder_checks = """
[ -f "$SETTING_ROOT/Backup.bin" ] || fail "setting_backup_bin_missing"
[ -f "$ETC_ROOT/toprc" ] || fail "etc_toprc_missing\""""
        missing_original = "return 1"
    paths = stage_paths(nonce)
    stage_dir = paths["dir"]
    done_path = paths["done"]
    common_head = f"""#!/bin/sh
set -u
bb=""
if [ -n "${{MLV2_TEST_NO_BUSYBOX:-}}" ]; then bb=""
elif [ -x /bin/busybox ]; then bb=/bin/busybox
elif command -v busybox >/dev/null 2>&1; then bb=busybox
fi
run_bb() {{ if [ -n "$bb" ]; then "$bb" "$@"; else "$@"; fi; }}
STAGE_DIR="${{MLV2_TEST_STAGE_DIR:-{stage_dir}}}"
OUT_LOG="${{MLV2_TEST_OUT_LOG:-$STAGE_DIR/worker.log}}"
exec >"$OUT_LOG" 2>&1
echo "__A6400_WORKER_LOG__:{nonce}"
SETTING_ROOT="${{MLV2_TEST_SETTING_ROOT:-/setting}}"
ETC_ROOT="${{MLV2_TEST_ETC_ROOT:-/etc}}"
DONE_FILE="${{MLV2_TEST_DONE_FILE:-{done_path}}}"
LOCK="${{MLV2_TEST_LOCK:-{LOCK_PATH}}}"
MARKER="$SETTING_ROOT/disable_sd_boot"
preload="$ETC_ROOT/ld.so.preload"
new="sdboot_{nonce}.new"
claimed=""

holds_lock() {{
    holder=""
    read -r holder 2>/dev/null <"$LOCK/nonce"
    [ "$holder" = "{nonce}" ]
}}

# The receipt, then the lock. Without a written receipt the lock stays for clear-lock.
finish() {{
    echo "$1" >"$DONE_FILE.tmp" || return 1
    run_bb mv -f "$DONE_FILE.tmp" "$DONE_FILE" || return 1
    [ -n "$claimed" ] && holds_lock || return 0
    run_bb mv "$LOCK" "$LOCK.{nonce}" || return 1
    run_bb rm -f "$LOCK.{nonce}"/nonce "$LOCK.{nonce}"/claim.* "$LOCK.{nonce}"/worker.*
    run_bb rmdir "$LOCK.{nonce}"
}}

fail() {{
    echo "__A6400_SDBOOT_ERROR__:$1"
    # A second copy of this worker never replaces the receipt of the first.
    if [ -z "$claimed" ] && [ -e "$DONE_FILE" ]; then exit 1; fi
    finish "{FAIL_TAG}:{nonce}:$1"
    exit 1
}}

claim_lock() {{
    proc_stat=""
    read -r proc_stat </proc/$$/stat || fail "proc_stat_unreadable"
    set -- $proc_stat
    [ $# -ge 22 ] || fail "proc_stat_short"
    holds_lock || fail "lock_not_held"
    claim="$LOCK/claim.{nonce}.$$"
    echo "$$ ${{22}}" >"$claim" || fail "lock_claim_write_failed"
    if ! run_bb ln "$claim" "$LOCK/worker.{nonce}"; then
        # Another copy of this worker, or clear-lock, was first: the receipt is not this one's to write.
        run_bb rm -f "$claim"
        echo "__A6400_SDBOOT_ERROR__:lock_already_claimed"
        exit 1
    fi
    # Read again: the lock may have changed hands between the first look and the claim.
    if ! holds_lock; then
        run_bb rm -f "$claim" "$LOCK/worker.{nonce}"
        fail "lock_not_held"
    fi
    claimed=1
}}
claim_lock

if [ -z "${{MLV2_TEST_SKIP_MOUNT_CHECK:-}}" ]; then
    run_bb grep -q ' /tmp_bt tmpfs rw[, ]' /proc/mounts || fail "lock_not_in_ram"{setting_mount}
    run_bb grep -q ' /etc vfat rw[, ]' /proc/mounts || fail "etc_not_mounted_rw"
fi{folder_checks}

# The hook stays inert while this marker exists (sd_boot_hook.c: access F_OK).
publish_marker() {{
    echo 1 > "$MARKER.$new" || fail "marker_write_failed"
    run_bb mv -f "$MARKER.$new" "$MARKER" || fail "marker_mv_failed"
    [ -f "$MARKER" ] || fail "marker_verify_failed"
    run_bb sync || fail "marker_sync_failed"
}}

# The original the PC read and the exact bytes to publish, both staged by the PC.
preload_original="$STAGE_DIR/sdboot_{nonce}_preload_original"
preload_expected="$STAGE_DIR/sdboot_{nonce}_preload_expected"
preload_new="$preload.$new"
same_bytes() {{ run_bb cmp -s "$1" "$2"; }}
live_is_original() {{
    if [ ! -e "$preload_original" ]; then {missing_original}; return; fi
    same_bytes "$preload_original" "$preload"
}}

# Before any change: the new bytes keep the debugger's line and the live file is the one the PC read.
check_preload_inputs() {{
    # No grep -x: BusyBox 1.16.1 has none, and one FW 2.00 build ships the older 1.13.4 (E2763).
    run_bb grep -q '^{DEBUGGER_PRELOAD_ENTRY.replace(".", "[.]")}$' "$preload_expected" || fail "expected_preload_lacks_debugger"
    live_is_original || fail "preload_is_not_the_original"
}}

# The live file is replaced only by a rename of a candidate that was compared and synced.
publish_preload() {{
    if ! same_bytes "$preload_original" "$preload_expected"; then
        run_bb cp -f "$preload_expected" "$preload_new" || fail "preload_candidate_write_failed"
        same_bytes "$preload_expected" "$preload_new" || fail "preload_candidate_mismatch"
        run_bb sync || fail "preload_candidate_sync_failed"
        holds_lock || fail "lock_lost_before_rename"
        live_is_original || fail "preload_changed_before_rename"
        run_bb mv -f "$preload_new" "$preload" || fail "mv_preload_failed"
    fi
    same_bytes "$preload_expected" "$preload" || fail "verify_preload_failed"
    run_bb sync || fail "preload_sync_failed"
}}
"""
    if mode == "install":
        if companions is None:
            raise ValueError("install script requires validated companion metadata")
        h_sha = companions["hook"].get("sha1") or companions["hook"]["sha256"]
        s_sha = companions["sh"].get("sha1") or companions["sh"]["sha256"]
        r_sha = companions["read"].get("sha1") or companions["read"]["sha256"]
        if inert:
            done_word = "INSTALLED_INERT"
            marker_tail = '[ -f "$MARKER" ] || fail "marker_missing_before_receipt"'
        else:
            done_word = "INSTALLED"
            marker_tail = (
                'run_bb rm -f "$MARKER" || fail "marker_rm_failed"\n'
                '[ ! -e "$MARKER" ] || fail "marker_still_present"\n'
                'run_bb sync || fail "marker_sync_failed"'
            )
        body = f"""
verify_digest() {{
    expected=$1; path=$2
    if [ "${{#expected}}" -eq 40 ]; then
        actual=$(run_bb sha1sum "$path" 2>/dev/null | run_bb cut -d' ' -f1) || return 1
    else
        actual=$(run_bb sha256sum "$path" 2>/dev/null | run_bb cut -d' ' -f1) || return 1
    fi
    [ "$actual" = "$expected" ]
}}
stage_hook="$STAGE_DIR/sdboot_{nonce}_hook"
stage_sh="$STAGE_DIR/sdboot_{nonce}_sh"
stage_read="$STAGE_DIR/sdboot_{nonce}_read"

verify_digest '{h_sha}' "$stage_hook" || fail "stage_hook_sha"
verify_digest '{s_sha}' "$stage_sh" || fail "stage_sh_sha"
verify_digest '{r_sha}' "$stage_read" || fail "stage_read_sha"

install_one() {{
    src=$1; dst=$2; expected=$3
    run_bb cp -f "$src" "$dst.$new" || fail "cp_failed_$dst"
    run_bb chmod 755 "$dst.$new" || fail "chmod_failed_$dst"
    verify_digest "$expected" "$dst.$new" || fail "verify_new_$dst"
    run_bb mv -f "$dst.$new" "$dst" || fail "mv_failed_$dst"
    verify_digest "$expected" "$dst" || fail "verify_final_$dst"
}}

check_preload_inputs
publish_marker
install_one "$stage_hook" "$SETTING_ROOT/{HOOK_NAME}" '{h_sha}'
install_one "$stage_sh" "$SETTING_ROOT/{SCRIPT_NAME}" '{s_sha}'
install_one "$stage_read" "$SETTING_ROOT/{READER_NAME}" '{r_sha}'
run_bb sync || fail "companions_sync_failed"

stock_bak="$ETC_ROOT/ld.so.preload.stock_bak"
if [ ! -e "$stock_bak" ]; then
    run_bb cp -f "$preload_original" "$stock_bak.$new" || fail "backup_preload_failed"
    same_bytes "$preload_original" "$stock_bak.$new" || fail "backup_preload_mismatch"
    run_bb mv -f "$stock_bak.$new" "$stock_bak" || fail "backup_preload_mv_failed"
fi
publish_preload
{marker_tail}
finish "{DONE_TAG}:{nonce}:{done_word}"
"""
    elif mode == "repair-preload":
        body = f"""
check_preload_inputs
publish_preload
finish "{DONE_TAG}:{nonce}:PRELOAD_REPAIRED"
"""
    else:
        body = f"""
check_preload_inputs
publish_marker
publish_preload
# The companions, then every earlier run's temporary files: the nonce names, and in /setting the older shared ones.
for f in "$SETTING_ROOT/{HOOK_NAME}" "$SETTING_ROOT/{SCRIPT_NAME}" "$SETTING_ROOT/{READER_NAME}" \\
    "$SETTING_ROOT/{HOOK_NAME}".sdboot_*.new "$SETTING_ROOT/{SCRIPT_NAME}".sdboot_*.new \\
    "$SETTING_ROOT/{READER_NAME}".sdboot_*.new "$MARKER".sdboot_*.new \\
    "$preload".sdboot_*.new "$preload.stock_bak".sdboot_*.new \\
    "$SETTING_ROOT/{HOOK_NAME}.new" "$SETTING_ROOT/{SCRIPT_NAME}.new" "$SETTING_ROOT/{READER_NAME}.new" \\
    "$MARKER.tmp"; do
    run_bb rm -f "$f" || fail "rm_failed_$f"
    [ ! -e "$f" ] || fail "still_present_$f"
done
run_bb sync || fail "companions_sync_failed"
run_bb rm -f "$MARKER" || fail "marker_rm_failed"
[ ! -e "$MARKER" ] || fail "marker_still_present"
run_bb sync || fail "marker_sync_failed"
finish "{DONE_TAG}:{nonce}:UNINSTALLED"
"""
    encoded = (common_head + body).encode("ascii")
    if len(encoded) > MAX_CONTROL_UPLOAD:
        raise ValueError("Generated worker script exceeds single-packet Jiritsu limit")
    return encoded


def stage_command(nonce: str) -> str:
    """The one exec that takes the lock, then makes this run's new stage dir (``push`` makes no parents).

    Only one run can make the lock directory; every other one gets ``LOCKED_TAG`` and stages nothing.
    """
    stage = stage_paths(nonce)["dir"]
    return (
        f"if mkdir {LOCK_PATH} ; then echo {nonce} > {LOCK_NONCE_PATH} && mkdir -p /tmp/jiritsu "
        f"&& mkdir {stage} && [ -d {stage} ] && echo {STAGE_TAG}:{nonce}:OK ; else echo {LOCKED_TAG} ; fi"
    )


def unlock_command(nonce: str, *, claimed: bool) -> str:
    """The one exec that takes the lock away from ``nonce``, whose worker never started or has ended.

    Without ``claimed`` it first claims the worker's place in the lock. That link can be made once, so
    a worker that starts later stops before any change, and one that started first keeps its lock.
    """
    claim = stage_paths(nonce)["claim"]
    gone = f"{LOCK_PATH}.{nonce}"
    link = "" if claimed else f"/bin/busybox ln {LOCK_NONCE_PATH} {claim} && "
    return (
        f"{link}[ -e {claim} ] && /bin/busybox mv {LOCK_PATH} {gone} && echo {UNLOCK_TAG}:{nonce}:OK "
        f"&& /bin/busybox rm -f {gone}/nonce {gone}/claim.* {gone}/worker.* "
        f"&& /bin/busybox rmdir {gone}"
    )


def unlock_empty_command(nonce: str) -> str:
    """The one exec that removes a lock without a nonce: its stage exec broke off, so no worker can use it.

    ``rmdir`` takes only an empty directory. ``nonce`` is this run's, for the answer alone.
    """
    return (
        f"if [ ! -e {LOCK_PATH} ] ; then echo {UNLOCK_TAG}:{nonce}:ABSENT ; "
        f"elif /bin/busybox rmdir {LOCK_PATH} ; then echo {UNLOCK_TAG}:{nonce}:EMPTY ; fi"
    )


def launch_command(worker: str, nonce: str) -> str:
    """The one exec that starts the worker without holding the daemon's output pipe.

    The camera daemon runs ``sh -c`` in a new process group, waits up to five seconds for the shell
    to exit and for EOF on its output pipe, and kills the group otherwise (``a6400_usb_debugd.c``
    ``execute()``). The worker's stdin, stdout and stderr are redirected before it is put in the
    background, so the shell exits at once, the pipe closes and the worker outlives the exec. The
    body's BusyBox 1.29.3 has no ``setsid`` or ``nohup`` applet.
    """
    return f"sh {worker} </dev/null >/dev/null 2>&1 & echo {LAUNCH_TAG}:{nonce}"


def done_receipt(nonce: str, word: str) -> bytes:
    """The exact done-file bytes of a successful worker run (``INSTALLED``, ``INSTALLED_INERT``, ``UNINSTALLED``
    or ``PRELOAD_REPAIRED``)."""
    return f"{DONE_TAG}:{nonce}:{word}\n".encode("ascii")


def preload_without_entry(data: bytes) -> bytes:
    """``data`` without this installer's preload line, every other byte kept: what an uninstall publishes."""
    entry = PRELOAD_ENTRY.encode("ascii")
    parts = data.split(b"\n")
    kept = bytearray()
    for index, part in enumerate(parts):
        if part == entry:
            continue
        kept += part
        if index < len(parts) - 1:
            kept += b"\n"
    return bytes(kept)


def preload_with_entry(data: bytes) -> bytes:
    """What an install publishes: every other byte kept, then this installer's line."""
    kept = preload_without_entry(data)
    if kept and not kept.endswith(b"\n"):
        kept += b"\n"
    return kept + PRELOAD_ENTRY.encode("ascii") + b"\n"


def preload_debugger_problems(data: bytes | None) -> list[str]:
    """Why these are not whole ``ld.so.preload`` bytes that start the USB debugger; empty if they are."""
    if data is None:
        return [
            f"{PRELOAD_PATH} is missing, so the USB debugger's entry {DEBUGGER_PRELOAD_ENTRY} is not there"
        ]
    if len(data) >= SMALL_READ_LIMIT:
        return [
            f"{PRELOAD_PATH} reached the {SMALL_READ_LIMIT}-byte read limit, so it was not read whole"
        ]
    if DEBUGGER_PRELOAD_ENTRY.encode("ascii") not in data.split(b"\n"):
        return [
            f"{PRELOAD_PATH} does not hold the USB debugger's entry {DEBUGGER_PRELOAD_ENTRY}"
        ]
    return []


def preload_install_problems(data: bytes | None) -> list[str]:
    """Why an install must not touch this ``ld.so.preload``: it must hold the USB debugger's entry
    and nothing else but, on a reinstall, this installer's own (blank lines are allowed)."""
    problems = preload_debugger_problems(data)
    if data is None:
        return problems
    entries = [line for line in data.split(b"\n") if line]
    allowed = (DEBUGGER_PRELOAD_ENTRY.encode("ascii"), PRELOAD_ENTRY.encode("ascii"))
    unexpected = [line for line in entries if line not in allowed]
    if unexpected:
        problems.append(
            f"{PRELOAD_PATH} holds other entries: "
            + ", ".join(repr(line.decode("utf-8", "replace")) for line in unexpected)
        )
    return problems


class TransportError(RuntimeError):
    """A debugger call failed or answered wrongly: whatever it was meant to change is unknown."""


class RemoteFileMissing(RuntimeError):
    """The camera answered that the path does not exist (ENOENT)."""


@dataclass(frozen=True)
class ExecResult:
    status: int
    output: str
    truncated: bool = False


class DebuggerTransport(Protocol):
    """What the installer needs from ``tools.camera_debugger``; tests inject a fake."""

    def info(self) -> str: ...

    def exec(self, command: str) -> ExecResult: ...

    def push(self, local: Path, remote: str) -> None: ...

    def read(self, remote: str, local: Path, limit: int) -> bool:
        """Copy up to ``limit`` bytes of ``remote`` to the new file ``local``; True when more bytes followed."""
        ...


def is_windows_prefix(prefix: list[str]) -> bool:
    """A prefix whose program is a Windows ``.exe`` (run from WSL) needs Windows paths for local files."""
    return bool(prefix) and prefix[0].lower().endswith(".exe")


class CommandPrefixTransport:
    """The live transport: ``<prefix> <subcommand> <arg>...``, one argv element per argument, no shell."""

    def __init__(self, prefix: list[str]) -> None:
        if not prefix:
            raise ValueError("empty debugger command prefix")
        self.prefix = list(prefix)
        self.windows = is_windows_prefix(self.prefix)

    def _local(self, path: Path) -> str:
        if not self.windows:
            return str(path)
        proc = subprocess.run(
            ["wslpath", "-w", str(path)], capture_output=True, text=True, check=False
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            raise TransportError(f"wslpath -w {path} failed: {proc.stderr.strip()}")
        return proc.stdout.strip()

    def _run(self, args: list[str], timeout: float) -> tuple[int, str]:
        try:
            proc = subprocess.run(
                [*self.prefix, *args], capture_output=True, timeout=timeout, check=False
            )
        except subprocess.TimeoutExpired as exc:
            raise TransportError(
                f"debugger {args[0]} gave no answer within {timeout:.0f} s"
            ) from exc
        except OSError as exc:
            raise TransportError(
                f"could not run debugger prefix {self.prefix[0]!r}: {exc}"
            ) from exc
        out = proc.stdout.decode("utf-8", "replace")
        err = proc.stderr.decode("utf-8", "replace")
        # camera_debugger's main prints `Debugger: Camera error <status>: ...` and exits 1.
        failure = re.search(r"^Debugger: (.*)$", err, re.MULTILINE)
        if failure is not None:
            status = re.match(r"Camera error (-?\d+)", failure.group(1))
            if args[0] == "read" and status is not None and int(status.group(1)) == -2:
                raise RemoteFileMissing(f"{args[1]} does not exist on the camera")
            raise TransportError(
                f"debugger {args[0]} failed: {failure.group(1).strip()}"
            )
        if proc.returncode != 0 and (args[0] != "exec" or err.strip()):
            raise TransportError(
                f"debugger {args[0]} exited {proc.returncode}: {err.strip()[-500:]}"
            )
        return proc.returncode, out

    def info(self) -> str:
        return self._run(["info"], 60)[1]

    def exec(self, command: str) -> ExecResult:
        status, out = self._run(["exec", command], 60)
        tail = "\n[Output truncated]\n"
        truncated = out.endswith(tail)
        return ExecResult(status, out[: -len(tail)] if truncated else out, truncated)

    def push(self, local: Path, remote: str) -> None:
        _, out = self._run(["push", self._local(local), remote], 600)
        try:
            answer = json.loads(out)
        except json.JSONDecodeError as exc:
            raise TransportError(
                f"push of {remote} gave no receipt: {out.strip()[-300:]}"
            ) from exc
        if answer.get("readback_verified") is not True or answer.get(
            "sha256"
        ) != sha256_bytes(local.read_bytes()):
            raise TransportError(
                f"push of {remote} was not verified by read-back: {out.strip()}"
            )

    def read(self, remote: str, local: Path, limit: int) -> bool:
        if local.exists():
            raise FileExistsError(
                f"{local} exists; a read never overwrites a local file"
            )
        _, out = self._run(
            ["read", remote, "--output", self._local(local), "--limit", str(limit)],
            60 + limit / 4064 * 0.5,
        )
        if not local.is_file():
            raise TransportError(f"debugger read of {remote} wrote no {local}")
        return "[Read limit reached]" in out


class Refused(Exception):
    """Stopped before any camera change."""


class RunFailed(Exception):
    """Stopped with a known camera state (a worker failure receipt, a read-back mismatch, a failed read).

    After the launch that holds only if the read-back for the report is complete; if not, the state is unknown.
    """


class StateUnknown(Exception):
    """Stopped after the worker may have started: the camera state is not known."""


class CameraSession:
    """One debugger run: the transport, its local work dir, and the clock used to poll."""

    def __init__(
        self,
        transport: DebuggerTransport,
        workdir: Path,
        *,
        sleep: Callable[[float], None] = time.sleep,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self.transport = transport
        self.workdir = workdir
        self.sleep = sleep
        self.clock = clock
        # Set just before the first exec, which begins the stage: from there an interrupt leaves the state unknown.
        self.stage_begun = False
        # Set just before the launching exec: from there only the worker, or clear-lock, gives up the lock.
        self.launch_begun = False
        self._reads = 0

    def read(self, remote: str, label: str, limit: int = SMALL_READ_LIMIT) -> bytes:
        """``remote``'s bytes (at most ``limit``) through a fresh local file; RemoteFileMissing if absent."""
        self._reads += 1
        local = self.workdir / "reads" / f"{self._reads:03d}-{label}"
        local.parent.mkdir(parents=True, exist_ok=True)
        self.transport.read(remote, local, limit)
        return local.read_bytes()

    def read_or_none(
        self, remote: str, label: str, limit: int = SMALL_READ_LIMIT
    ) -> bytes | None:
        try:
            return self.read(remote, label, limit)
        except RemoteFileMissing:
            return None

    def exec(self, command: str) -> ExecResult:
        if len(command.encode("utf-8")) >= EXEC_PAYLOAD_LIMIT:
            raise ValueError(
                f"exec command is {len(command)} bytes; the daemon takes at most {EXEC_PAYLOAD_LIMIT - 1}"
            )
        return self.transport.exec(command)


def camera_identity(session: CameraSession) -> dict[str, str]:
    """The camera as ``camera_debugger info`` reports it (``pid=`` dropped) and its ``/version.txt``."""
    raw = session.transport.info()
    identity = "\n".join(
        line.strip()
        for line in raw.splitlines()
        if line.strip() and not line.strip().startswith("pid=")
    )
    version = (
        session.read("/version.txt", "version.txt", 256)
        .decode("ascii", "replace")
        .strip()
    )
    return {
        "debugger_info": raw,
        "identity": identity,
        "firmware": version.splitlines()[0].strip() if version else "",
    }


def run_backup_etc(session: CameraSession, out_dir: Path) -> dict[str, object]:
    """Read the vfat /etc partition twice into ``out_dir``; pass only on two exact-size equal reads.

    Read-only: debugger ``info`` and ``read`` calls, no ``push`` and no ``exec``. The one-byte-larger
    limit catches extra data, which camera_debugger's ``read`` reports only as a warning.
    """
    device = ETC_PARTITION_DEVICE
    try:
        camera = camera_identity(session)
    except (TransportError, RemoteFileMissing) as exc:
        raise RunFailed(f"could not read the camera identity: {exc}") from exc
    if camera["firmware"] != FW200_SYSTEM_VERSION:
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, not FW 2.00 {FW200_SYSTEM_VERSION!r}"
        )
    reads: list[dict[str, object]] = []
    for index in (1, 2):
        image = out_dir / f"etc-backup-read{index}.img"
        if image.exists():
            raise Refused(f"{image} exists; a backup never overwrites a file")
        try:
            limit_reached = session.transport.read(
                device, image, ETC_PARTITION_BYTES + 1
            )
        except (TransportError, RemoteFileMissing) as exc:
            raise RunFailed(f"read {index} of {device} failed: {exc}") from exc
        data = image.read_bytes()
        reads.append(
            {
                "file": image.name,
                "bytes": len(data),
                "sha256": sha256_bytes(data),
                "limit_reached": limit_reached,
            }
        )
    problems = []
    for item in reads:
        if cast(int, item["bytes"]) < ETC_PARTITION_BYTES:
            problems.append(
                f"{item['file']}: short read, {item['bytes']} of {ETC_PARTITION_BYTES} bytes"
            )
        elif cast(int, item["bytes"]) > ETC_PARTITION_BYTES or item["limit_reached"]:
            problems.append(f"{item['file']}: data past {ETC_PARTITION_BYTES} bytes")
    if reads[0]["sha256"] != reads[1]["sha256"]:
        problems.append(
            f"the two reads differ: {reads[0]['sha256']} != {reads[1]['sha256']}"
        )
    receipt: dict[str, object] = {
        "kind": BACKUP_RECEIPT_KIND,
        "status": "backup_failed" if problems else "backup_verified",
        "created_utc": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "camera": camera,
        "device": device,
        "mount": "/etc",
        "partition_bytes": ETC_PARTITION_BYTES,
        "read_limit": ETC_PARTITION_BYTES + 1,
        "reads": reads,
        "sha256": None if problems else reads[0]["sha256"],
        "problems": problems,
        "camera_writes": False,
    }
    with open(out_dir / BACKUP_RECEIPT_NAME, "x", encoding="utf-8") as fh:
        fh.write(json.dumps(receipt, indent=2) + "\n")
    if problems:
        raise RunFailed("backup failed: " + "; ".join(problems))
    return receipt


def backup_receipt_problems(receipt: object, folder: Path) -> list[str]:
    """Why ``receipt`` (with its images in ``folder``) cannot gate an install; empty if it can."""
    if not isinstance(receipt, dict):
        return ["not a JSON object"]
    problems = []
    if receipt.get("kind") != BACKUP_RECEIPT_KIND:
        problems.append("not a backup-etc receipt")
    if receipt.get("status") != "backup_verified":
        problems.append(f"status is {receipt.get('status')!r}, not 'backup_verified'")
    if receipt.get("partition_bytes") != ETC_PARTITION_BYTES:
        problems.append(
            f"partition size {receipt.get('partition_bytes')!r} is not {ETC_PARTITION_BYTES}"
        )
    camera = receipt.get("camera")
    if not isinstance(camera, dict) or not camera.get("identity"):
        problems.append("no camera identity")
    elif camera.get("firmware") != FW200_SYSTEM_VERSION:
        problems.append(
            f"firmware {camera.get('firmware')!r} is not FW 2.00 {FW200_SYSTEM_VERSION!r}"
        )
    reads = receipt.get("reads")
    if (
        not isinstance(reads, list)
        or len(reads) != 2
        or not all(isinstance(item, dict) for item in reads)
    ):
        return problems + ["it does not list exactly two reads"]
    for item in reads:
        name = str(item.get("file"))
        digest = str(item.get("sha256"))
        if item.get("bytes") != ETC_PARTITION_BYTES:
            problems.append(
                f"{name}: {item.get('bytes')!r} bytes, not {ETC_PARTITION_BYTES}"
            )
        if re.fullmatch(r"[0-9a-f]{64}", digest) is None:
            problems.append(f"{name}: no SHA-256")
        image = folder / name
        if Path(name).name != name or not image.is_file():
            problems.append(f"{name}: the image is not beside the receipt")
        elif (
            image.stat().st_size != ETC_PARTITION_BYTES
            or sha256_bytes(image.read_bytes()) != digest
        ):
            problems.append(f"{name}: the image no longer matches the receipt")
    if reads[0].get("sha256") != reads[1].get("sha256"):
        problems.append("the two read hashes differ")
    return problems


def load_backup_receipt(path: Path | None) -> dict[str, object]:
    """The backup receipt an install needs, checked offline; Refused if absent or not qualifying."""
    if path is None:
        raise Refused(
            "install needs --backup-receipt from a successful backup-etc of this camera"
        )
    try:
        receipt = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise Refused(f"cannot read backup receipt {path}: {exc}") from exc
    problems = backup_receipt_problems(receipt, path.parent)
    if problems:
        raise Refused(f"backup receipt {path} does not qualify: " + "; ".join(problems))
    return receipt


def stage_preload(
    session: CameraSession, nonce: str, original: bytes | None, expected: bytes
) -> list[tuple[Path, str]]:
    """Save the preload this run read (None: there is none) and the exact bytes it publishes; returns their uploads."""
    problems = preload_debugger_problems(expected)
    if problems:
        raise Refused("the new preload bytes are not usable: " + "; ".join(problems))
    uploads = []
    for key, data in (("preload_original", original), ("preload_expected", expected)):
        if data is None:
            continue
        local = session.workdir / f"sdboot_{nonce}_{key}"
        local.write_bytes(data)
        uploads.append((local, stage_paths(nonce)[key]))
        if key == "preload_original":
            print(
                f"original {PRELOAD_PATH} saved as {local} ({len(data)} bytes, sha256 {sha256_bytes(data)})"
            )
    return uploads


def load_saved_preload(path: Path | None, sha256: str | None) -> bytes:
    """The bytes ``repair-preload`` publishes: a saved original, checked against its recorded SHA-256."""
    if path is None or sha256 is None:
        raise Refused(
            "repair-preload needs --preload-copy and --preload-sha256: the original an install saved, "
            "and its SHA-256 as that run printed it"
        )
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise Refused(f"cannot read the saved preload {path}: {exc}") from exc
    if sha256_bytes(data) != sha256.lower():
        raise Refused(f"{path} has sha256 {sha256_bytes(data)}, not {sha256}")
    problems = preload_install_problems(data)
    if PRELOAD_ENTRY.encode("ascii") in data.split(b"\n"):
        problems.append(
            f"it holds {PRELOAD_ENTRY}, so it was saved after an install; use the copy from before the first one"
        )
    if problems:
        raise Refused(f"the saved preload {path} is not usable: " + "; ".join(problems))
    return data


def lock_holder(session: CameraSession) -> str | None:
    """The nonce in the camera's installer lock; None when there is no lock, or one without a nonce."""
    data = session.read_or_none(LOCK_NONCE_PATH, "lock-nonce", 256)
    return None if data is None else data.decode("ascii", "replace").strip()


def terminal_receipt(session: CameraSession, nonce: str) -> str | None:
    """The last line the worker of ``nonce`` wrote, if it is a whole success or failure receipt."""
    data = session.read_or_none(stage_paths(nonce)["done"], "earlier-done", 4096)
    if data is None:
        return None
    line = re.fullmatch(
        rf"((?:{DONE_TAG}|{FAIL_TAG}):{nonce}:[^\n]+)\n",
        data.decode("ascii", "replace"),
    )
    return None if line is None else line.group(1)


def lock_refusal(session: CameraSession) -> str:
    """Why the stage exec could not take the lock, naming its holder and the supervised way on."""
    try:
        holder = lock_holder(session)
        if holder is None:
            return (
                f"could not take the installer lock {LOCK_PATH}, and it names no holder: another run may be "
                "starting, or /tmp_bt may not be mounted"
            )
        if re.fullmatch(r"[0-9a-f]{32}", holder) is None:
            return f"the installer lock {LOCK_PATH} holds {holder!r}, not a run's nonce"
        receipt = terminal_receipt(session, holder)
    except (TransportError, OSError, ValueError) as exc:
        return f"the installer lock {LOCK_PATH} is taken and its holder could not be read ({exc})"
    return (
        f"run {holder} holds the installer lock {LOCK_PATH}; "
        f"{'its receipt reads ' + receipt if receipt else 'it has written no receipt, so its worker may still be writing'}. "
        f"Wait for it, then use --mode clear-lock --lock-nonce {holder}, which refuses while that worker runs"
    )


def release_own_lock(session: CameraSession, nonce: str) -> str:
    """Give up this run's lock when its worker was never launched; says what became of the lock."""
    try:
        if lock_holder(session) != nonce:
            return "this run holds no installer lock"
        answer = session.exec(unlock_command(nonce, claimed=False))
        if answer.output.strip() == f"{UNLOCK_TAG}:{nonce}:OK":
            return "this run's installer lock was given up"
        problem = f"status {answer.status}, output {answer.output.strip()!r}"
    except (TransportError, OSError, ValueError) as exc:
        problem = str(exc)
    return (
        f"this run's installer lock may still be held ({problem}): "
        f"use --mode clear-lock --lock-nonce {nonce} before the next run"
    )


def _stage_and_launch(
    session: CameraSession, nonce: str, uploads: list[tuple[Path, str]]
) -> None:
    """Take the lock and make the stage dir with one exec, push ``uploads``, launch the worker with one exec."""
    paths = stage_paths(nonce)
    session.stage_begun = True
    try:
        staged = session.exec(stage_command(nonce))
    except TransportError as exc:
        raise RunFailed(
            f"stage exec failed ({exc}); nothing under /setting or /etc was changed"
        ) from exc
    if staged.output.strip().endswith(LOCKED_TAG):
        raise Refused(lock_refusal(session))
    if staged.status != 0 or staged.output.strip() != f"{STAGE_TAG}:{nonce}:OK":
        raise RunFailed(
            f"stage dir {paths['dir']} was not created and verified (status {staged.status}, "
            f"output {staged.output.strip()!r}); nothing under /setting or /etc was changed"
        )
    for local, remote in uploads:
        try:
            session.transport.push(local, remote)
        except TransportError as exc:
            raise RunFailed(
                f"push to {remote} failed ({exc}); the worker was not started and nothing "
                "under /setting or /etc was changed"
            ) from exc
    session.launch_begun = True
    try:
        launched = session.exec(launch_command(paths["worker"], nonce))
    except TransportError as exc:
        raise StateUnknown(
            f"the launching exec failed ({exc}); the worker may have started or been killed"
        ) from exc
    if launched.status != 0 or launched.output.strip() != f"{LAUNCH_TAG}:{nonce}":
        raise StateUnknown(
            f"the launching exec answered status {launched.status} with {launched.output.strip()!r}"
        )


def wait_for_done(
    session: CameraSession,
    nonce: str,
    word: str,
    *,
    timeout: float = DONE_POLL_TIMEOUT_S,
    interval: float = DONE_POLL_INTERVAL_S,
) -> None:
    """Poll the worker's done file with separate reads until this run's exact success receipt."""
    done = stage_paths(nonce)["done"]
    expected = done_receipt(nonce, word)
    deadline = session.clock() + timeout
    polls = 0
    while True:
        polls += 1
        try:
            data = session.read(done, "done", 4096)
        except RemoteFileMissing:
            if session.clock() >= deadline:
                raise StateUnknown(
                    f"the worker's done file {done} did not appear within {timeout:.0f} s "
                    f"({polls} reads)"
                ) from None
            session.sleep(interval)
            continue
        except TransportError as exc:
            raise StateUnknown(
                f"transport failure while polling the done file {done}: {exc}"
            ) from exc
        if data == expected:
            return
        text = data.decode("ascii", "replace")
        failed = re.fullmatch(rf"{FAIL_TAG}:{nonce}:([^\n]+)\n", text)
        if failed is not None:
            raise RunFailed(f"the worker stopped and reported {failed.group(1)}")
        raise StateUnknown(
            f"{done} holds {text!r}, not this run's receipt {expected.decode('ascii').strip()!r}"
        )


def read_back_state(
    session: CameraSession, signals: InterruptSignals
) -> tuple[list[str], bool]:
    """Read back everything the worker touches, for a report after a failure; False when any file was not read.

    One more interrupt ends it early, so a camera that no longer answers cannot hold up the record.
    """
    lines = []
    complete = True
    for remote in (
        *COMPANION_DESTS.values(),
        DISABLE_MARKER,
        PRELOAD_PATH,
        STOCK_BAK_PATH,
    ):
        try:
            signals.held = False
            data = session.read_or_none(remote, "state")
            signals.held = True
        except (TransportError, OSError, ValueError) as exc:
            signals.held = True
            complete = False
            lines.append(f"  {remote}: not readable ({exc})")
            continue
        except KeyboardInterrupt:
            complete = False
            lines.append(
                f"  read-back interrupted at {remote}; it and the files after it were not read"
            )
            break
        if remote == PRELOAD_PATH and preload_debugger_problems(data):
            lines.append(
                f"  {remote}: DOES NOT START THE USB DEBUGGER; use --mode repair-preload before any restart"
            )
        if data is None:
            lines.append(f"  {remote}: absent")
        elif remote in (PRELOAD_PATH, STOCK_BAK_PATH):
            lines.append(f"  {remote}: {data!r}")
        else:
            lines.append(f"  {remote}: {len(data)} bytes, sha256 {sha256_bytes(data)}")
    return lines, complete


def run_install(
    session: CameraSession,
    *,
    nonce: str,
    build_info: dict[str, object],
    receipt: dict[str, object],
    uploads: list[tuple[Path, str]],
    inert: bool,
) -> dict[str, object]:
    """Install (or ``inert`` install) over the debugger; every result is read back before success."""
    try:
        camera = camera_identity(session)
    except (TransportError, RemoteFileMissing) as exc:
        raise Refused(f"could not read the camera identity: {exc}") from exc
    backed_up = cast("dict[str, object]", receipt["camera"])
    if camera["identity"] != backed_up.get("identity"):
        raise Refused(
            "this camera's debugger identity differs from the backup receipt's; take a backup-etc of this camera"
        )
    if camera["firmware"] != backed_up.get("firmware"):
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, the backup receipt {backed_up.get('firmware')!r}"
        )
    try:
        before = session.read_or_none(PRELOAD_PATH, "preload-before")
    except TransportError as exc:
        raise Refused(f"could not read {PRELOAD_PATH}: {exc}") from exc
    problems = preload_install_problems(before)
    if before is None or problems:
        raise Refused("; ".join(problems))
    expected_preload = preload_with_entry(before)

    _stage_and_launch(
        session,
        nonce,
        stage_preload(session, nonce, before, expected_preload) + uploads,
    )
    word = "INSTALLED_INERT" if inert else "INSTALLED"
    wait_for_done(session, nonce, word)

    companions = cast("dict[str, dict[str, object]]", build_info["companions"])
    mismatches = []
    try:
        for key, remote in COMPANION_DESTS.items():
            expected = str(companions[key]["sha256"])
            data = session.read_or_none(
                remote, f"readback-{key}", MAX_CONTROL_UPLOAD + 1
            )
            if data is None:
                mismatches.append(f"{remote} is missing")
            elif sha256_bytes(data) != expected:
                mismatches.append(f"{remote} sha256 {sha256_bytes(data)} != {expected}")
        preload = session.read_or_none(PRELOAD_PATH, "readback-preload")
        marker = session.read_or_none(DISABLE_MARKER, "readback-marker")
    except TransportError as exc:
        raise StateUnknown(
            f"read-back failed after the worker's receipt: {exc}"
        ) from exc
    if preload != expected_preload:
        mismatches.append(
            f"{PRELOAD_PATH} reads {preload!r}, expected {expected_preload!r}"
        )
    if inert and marker is None:
        mismatches.append(f"{DISABLE_MARKER} is missing after an inert install")
    if not inert and marker is not None:
        mismatches.append(f"{DISABLE_MARKER} is still present after a plain install")
    if mismatches:
        raise RunFailed("read-back mismatch: " + "; ".join(mismatches))
    return {
        "status": "installed_inert" if inert else "installed",
        "nonce": nonce,
        "camera": camera,
        "files": {
            remote: companions[key]["sha256"] for key, remote in COMPANION_DESTS.items()
        },
        "preload_before": before.decode("utf-8", "replace"),
        "preload_before_sha256": sha256_bytes(before),
        "preload_after": expected_preload.decode("utf-8", "replace"),
        "disable_marker": "present" if inert else "absent",
        "readback_verified": True,
    }


def run_uninstall(
    session: CameraSession, *, nonce: str, uploads: list[tuple[Path, str]]
) -> dict[str, object]:
    """Uninstall over the debugger: marker first, own preload line only, then companions and marker.

    Refused unless the live preload starts the debugger: a damaged one is not this mode's to publish.
    """
    try:
        camera = camera_identity(session)
    except (TransportError, RemoteFileMissing) as exc:
        raise Refused(f"could not read the camera identity: {exc}") from exc
    if camera["firmware"] != FW200_SYSTEM_VERSION:
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, not FW 2.00 {FW200_SYSTEM_VERSION!r}"
        )
    try:
        before = session.read_or_none(PRELOAD_PATH, "preload-before")
    except TransportError as exc:
        raise Refused(f"could not read {PRELOAD_PATH}: {exc}") from exc
    problems = preload_debugger_problems(before)
    if before is None or problems:
        raise Refused(
            "; ".join(problems)
            + ". Put the saved original back with --mode repair-preload first"
        )
    expected_preload = preload_without_entry(before)

    _stage_and_launch(
        session,
        nonce,
        stage_preload(session, nonce, before, expected_preload) + uploads,
    )
    wait_for_done(session, nonce, "UNINSTALLED")

    mismatches = []
    try:
        for remote in (*COMPANION_DESTS.values(), DISABLE_MARKER):
            if session.read_or_none(remote, "readback-absent", 1) is not None:
                mismatches.append(f"{remote} is still present")
        preload = session.read_or_none(PRELOAD_PATH, "readback-preload")
    except TransportError as exc:
        raise StateUnknown(
            f"read-back failed after the worker's receipt: {exc}"
        ) from exc
    if preload != expected_preload:
        mismatches.append(
            f"{PRELOAD_PATH} reads {preload!r}, expected {expected_preload!r}"
        )
    if mismatches:
        raise RunFailed("read-back mismatch: " + "; ".join(mismatches))
    return {
        "status": "uninstalled",
        "nonce": nonce,
        "camera": camera,
        "preload_before": before.decode("utf-8", "replace"),
        "preload_before_sha256": sha256_bytes(before),
        "preload_after": expected_preload.decode("utf-8", "replace"),
        "readback_verified": True,
    }


def run_repair_preload(
    session: CameraSession,
    *,
    nonce: str,
    saved: bytes,
    uploads: list[tuple[Path, str]],
) -> dict[str, object]:
    """Put the saved original preload back over whatever the camera has now, a missing file included."""
    try:
        camera = camera_identity(session)
    except (TransportError, RemoteFileMissing) as exc:
        raise Refused(f"could not read the camera identity: {exc}") from exc
    if camera["firmware"] != FW200_SYSTEM_VERSION:
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, not FW 2.00 {FW200_SYSTEM_VERSION!r}"
        )
    try:
        before = session.read_or_none(PRELOAD_PATH, "preload-before")
    except TransportError as exc:
        raise Refused(f"could not read {PRELOAD_PATH}: {exc}") from exc
    if before is not None and len(before) >= SMALL_READ_LIMIT:
        raise Refused(
            f"{PRELOAD_PATH} reached the {SMALL_READ_LIMIT}-byte read limit, so it was not read whole"
        )

    _stage_and_launch(
        session, nonce, stage_preload(session, nonce, before, saved) + uploads
    )
    wait_for_done(session, nonce, "PRELOAD_REPAIRED")

    try:
        preload = session.read_or_none(PRELOAD_PATH, "readback-preload")
    except TransportError as exc:
        raise StateUnknown(
            f"read-back failed after the worker's receipt: {exc}"
        ) from exc
    if preload != saved:
        raise RunFailed(
            f"read-back mismatch: {PRELOAD_PATH} reads {preload!r}, expected {saved!r}"
        )
    return {
        "status": "preload_repaired",
        "nonce": nonce,
        "camera": camera,
        "preload_before": None if before is None else before.decode("utf-8", "replace"),
        "preload_after": saved.decode("utf-8", "replace"),
        "preload_after_sha256": sha256_bytes(saved),
        "changed": before != saved,
        "readback_verified": True,
    }


def worker_end_evidence(session: CameraSession, nonce: str) -> tuple[str, bool]:
    """What shows that the worker of ``nonce`` cannot write any more, and whether its place is claimed.

    Refused while that worker runs, and whenever its claim or its process entry cannot be judged. The
    PID alone is not enough: the start time tells the worker from a later process with the same PID.
    """
    claim = session.read_or_none(stage_paths(nonce)["claim"], "lock-claim", 256)
    if claim is None:
        return "worker_never_started", False
    text = claim.decode("ascii", "replace")
    if text.strip() == nonce:
        return "worker_never_started", True  # claimed by an interrupted clear-lock
    started = re.fullmatch(r"(\d+) (\d+)\n", text)
    if started is None:
        raise Refused(
            f"the lock's worker claim reads {text!r}, not a PID and start time"
        )
    pid, start_time = started.groups()
    stat = session.read_or_none(f"/proc/{pid}/stat", "lock-worker-stat", 4096)
    if stat is None:
        return f"worker_ended (no process {pid})", True
    # proc(5): the state is field 3, the first after the command name, and the start time is field 22.
    fields = stat.decode("ascii", "replace").rpartition(")")[2].split()
    if len(fields) < 20:
        raise Refused(f"/proc/{pid}/stat is not readable as a process entry")
    if fields[19] != start_time:
        return f"worker_ended (PID {pid} is now another process)", True
    if fields[0] in ("Z", "X"):
        return f"worker_ended (process {pid} is in state {fields[0]})", True
    raise Refused(
        f"the worker of run {nonce} still runs as PID {pid} (state {fields[0]}); wait and run clear-lock again"
    )


def run_clear_lock(
    session: CameraSession, *, nonce: str, lock_nonce: str
) -> dict[str, object]:
    """Take the installer lock from run ``lock_nonce`` once its worker is shown never to write again."""
    try:
        camera = camera_identity(session)
        if camera["firmware"] != FW200_SYSTEM_VERSION:
            raise Refused(
                f"/version.txt reads {camera['firmware']!r}, not FW 2.00 {FW200_SYSTEM_VERSION!r}"
            )
        holder = lock_holder(session)
        if holder not in (None, lock_nonce):
            raise Refused(f"the installer lock is held by {holder!r}, not {lock_nonce}")
        if holder is None:
            command = unlock_empty_command(nonce)
            answers = {
                f"{UNLOCK_TAG}:{nonce}:ABSENT": "no_lock",
                f"{UNLOCK_TAG}:{nonce}:EMPTY": "lock_without_holder_removed",
            }
        else:
            evidence, claimed = worker_end_evidence(session, lock_nonce)
            command = unlock_command(lock_nonce, claimed=claimed)
            answers = {f"{UNLOCK_TAG}:{lock_nonce}:OK": evidence}
        receipt = terminal_receipt(session, lock_nonce)
    except (TransportError, RemoteFileMissing) as exc:
        raise Refused(f"could not read the lock and its worker: {exc}") from exc
    session.stage_begun = True
    try:
        answer = session.exec(command)
    except TransportError as exc:
        raise RunFailed(
            f"the unlocking exec failed ({exc}); run clear-lock again. It writes only to RAM"
        ) from exc
    found = answers.get(answer.output.strip())
    if found is None:
        raise RunFailed(
            f"the lock was not cleared (status {answer.status}, output {answer.output.strip()!r}); "
            "run clear-lock again. It writes only to RAM"
        )
    return {
        "status": "no_lock" if found == "no_lock" else "lock_cleared",
        "lock_nonce": lock_nonce,
        "evidence": found,
        "receipt_of_that_run": receipt,
        "camera": camera,
    }


def _new_artifacts_dir(path: Path) -> Path:
    out = path.resolve()
    if not out.is_relative_to(PROJECT_ROOT / "artifacts"):
        raise Refused(f"--output-dir {path} must stay under artifacts/")
    if out.exists():
        raise Refused(
            f"--output-dir {out} exists; a run never reuses or overwrites one"
        )
    return out


def _file_line(label: str, local: Path, remote: str, data: bytes) -> str:
    return f"  push {label}: {local} -> {remote} ({len(data)} bytes, sha256 {sha256_bytes(data)})"


class InterruptSignals:
    """While entered, SIGINT (Ctrl-C) and SIGTERM raise one KeyboardInterrupt that names the signal.

    That first one sets ``held``, and further signals are dropped while it is set, so the report and the
    record are finished. A signal the caller already ignores stays ignored; exit restores the handlers.
    """

    def __init__(self) -> None:
        self.held = False
        self._previous: list[
            tuple[
                signal.Signals,
                signal.Handlers | Callable[[int, FrameType | None], object] | int,
            ]
        ] = []

    def _handle(self, signum: int, _frame: FrameType | None) -> None:
        if not self.held:
            self.held = True
            raise KeyboardInterrupt(signal.Signals(signum).name)

    def __enter__(self) -> Self:
        for sig in (signal.SIGINT, signal.SIGTERM):
            previous = signal.getsignal(sig)
            if previous is not None and previous != signal.SIG_IGN:
                self._previous.append((sig, previous))
                signal.signal(sig, self._handle)
        return self

    def __exit__(self, *_exc: object) -> None:
        for sig, previous in self._previous:
            signal.signal(sig, previous)


def _allow_interrupt(
    signals: InterruptSignals, call: Callable[[], str], interrupted: str
) -> str:
    """``call()`` during a failure report; one more interrupt ends it early and gives ``interrupted``."""
    try:
        signals.held = False
        answer = call()
        signals.held = True
    except KeyboardInterrupt:
        return interrupted
    return answer


def run_debugger_mode(
    args: argparse.Namespace,
    *,
    transport_factory: Callable[[list[str]], DebuggerTransport] | None = None,
    sleep: Callable[[float], None] = time.sleep,
    clock: Callable[[], float] = time.monotonic,
) -> int:
    """One of ``DEBUGGER_MODES`` over the debugger, owner flags already checked."""
    mode = args.mode

    def refuse(message: str) -> int:
        print(f"{mode}: {message}", file=sys.stderr)
        return RC_REFUSED

    if not args.debugger_cmd:
        return refuse('--transport debugger needs --debugger-cmd "<command prefix>"')
    try:
        prefix = shlex.split(args.debugger_cmd)
    except ValueError as exc:
        return refuse(f"cannot split --debugger-cmd: {exc}")
    if not prefix:
        return refuse("--debugger-cmd is empty")
    if args.inert and mode != "install":
        return refuse("--inert applies only to --mode install")
    lock_nonce: str = args.lock_nonce or ""
    if lock_nonce and mode != "clear-lock":
        return refuse("--lock-nonce applies only to --mode clear-lock")
    if mode == "clear-lock" and re.fullmatch(r"[0-9a-f]{32}", lock_nonce) is None:
        return refuse(
            "--mode clear-lock needs --lock-nonce, the 32-character nonce of the run whose lock it clears"
        )

    if (args.preload_copy or args.preload_sha256) and mode != "repair-preload":
        return refuse(
            "--preload-copy and --preload-sha256 apply only to --mode repair-preload"
        )

    nonce = uuid.uuid4().hex
    paths = stage_paths(nonce)
    worker = saved_preload = b""
    done_word = state = ""
    staged: list[tuple[Path, str, bytes]] = []
    build_info: dict[str, object] = {}
    receipt: dict[str, object] = {}
    try:
        if mode == "backup-etc":
            if args.output_dir is None:
                return refuse(
                    "--mode backup-etc requires a new --output-dir under artifacts/"
                )
            out_dir = _new_artifacts_dir(args.output_dir)
            plan = [
                f"PLAN backup-etc over the USB debugger (read-only, no push and no exec) into {out_dir}",
                "  read: debugger info and /version.txt (must be FW 2.00 "
                + FW200_SYSTEM_VERSION
                + ")",
                f"  read the /etc partition twice, {ETC_PARTITION_BYTES} bytes each, limit {ETC_PARTITION_BYTES + 1}:",
                f"    {out_dir / 'etc-backup-read1.img'} and {out_dir / 'etc-backup-read2.img'}",
                (
                    f"  pass only on two reads of exactly {ETC_PARTITION_BYTES} bytes with equal SHA-256; "
                    f"receipt {out_dir / BACKUP_RECEIPT_NAME}"
                ),
            ]
        else:
            default_dir = (
                PROJECT_ROOT
                / "artifacts"
                / "a6400-sd-boot-debugger"
                / (f"{mode}-{datetime.now(UTC).strftime('%Y%m%dT%H%M%SZ')}-{nonce[:8]}")
            )
            out_dir = _new_artifacts_dir(args.output_dir or default_dir)
            preload_change = (
                f"{'gains' if mode == 'install' else 'loses'} the line {PRELOAD_ENTRY}; every other byte stays, "
                f"{DEBUGGER_PRELOAD_ENTRY} included; {STOCK_BAK_PATH} is never removed"
            )
            if mode == "clear-lock":
                plan = [
                    f"PLAN clear-lock over the USB debugger: take {LOCK_PATH} (RAM only) from run {lock_nonce}",
                    (
                        f"  read first: {LOCK_NONCE_PATH} must name that run, its worker's claim and /proc entry, "
                        f"and its receipt {stage_paths(lock_nonce)['done']}"
                    ),
                    "  stop while that worker runs; clear only if it never started or has ended",
                    f"  one exec: {unlock_command(lock_nonce, claimed=True)}",
                    f"    or, if it never started: {unlock_command(lock_nonce, claimed=False)}",
                    f"    or, if no lock names a holder: {unlock_empty_command(nonce)}",
                    f"  no file under /setting or /etc is touched; local files: {out_dir}",
                ]
            elif mode == "install":
                try:
                    build_info = validate_sd_build(
                        args.build, allow_arrivederci=args.allow_arrivederci
                    )
                    check_joint_form(args.build)
                    check_tmp_bt_fit(args.build)
                except (OSError, ValueError, KeyError) as exc:
                    raise Refused(f"build {args.build} is not usable: {exc}") from exc
                receipt = load_backup_receipt(args.backup_receipt)
                companions = cast(
                    "dict[str, dict[str, object]]", build_info["companions"]
                )
                worker = build_worker_script(
                    mode="install", nonce=nonce, companions=companions, inert=args.inert
                )
                for key in ("hook", "sh", "read"):
                    data = Path(str(companions[key]["path"])).read_bytes()
                    if sha256_bytes(data) != companions[key]["sha256"]:
                        raise Refused(
                            f"{companions[key]['path']} changed after validation"
                        )
                    staged.append((out_dir / f"sdboot_{nonce}_{key}", paths[key], data))
                done_word = "INSTALLED_INERT" if args.inert else "INSTALLED"
                state = (
                    "created and synced first and kept (inert)"
                    if args.inert
                    else "created and synced first, removed after the preload is synced"
                )
                plan = [
                    f"PLAN {'inert ' if args.inert else ''}install over the USB debugger, nonce {nonce}",
                    f"  backup receipt: {args.backup_receipt} (sha256 {receipt.get('sha256')})",
                    (
                        "  read first: debugger info and /version.txt must match the receipt; "
                        f"{PRELOAD_PATH} must hold {DEBUGGER_PRELOAD_ENTRY} and nothing else but {PRELOAD_ENTRY}"
                    ),
                    f"  exec (stage): {stage_command(nonce)}",
                ]
                for (local, remote, data), key in zip(staged, ("hook", "sh", "read")):
                    plan.append(_file_line(key, local, remote, data))
                    plan.append(f"    installed as {COMPANION_DESTS[key]}")
            elif mode == "repair-preload":
                saved_preload = load_saved_preload(
                    args.preload_copy, args.preload_sha256
                )
                worker = build_worker_script(mode=mode, nonce=nonce)
                done_word = "PRELOAD_REPAIRED"
                state = "not touched, and neither are the companions: only the preload is written"
                preload_change = (
                    f"becomes exactly {args.preload_copy} ({len(saved_preload)} bytes, "
                    f"sha256 {sha256_bytes(saved_preload)}): {saved_preload!r}"
                )
                plan = [
                    f"PLAN repair-preload over the USB debugger, nonce {nonce}",
                    (
                        f"  read first: debugger info and /version.txt (must be FW 2.00 {FW200_SYSTEM_VERSION}), and "
                        f"{PRELOAD_PATH}, which may be damaged, empty or missing"
                    ),
                    f"  exec (stage): {stage_command(nonce)}",
                ]
            else:
                worker = build_worker_script(mode="uninstall", nonce=nonce)
                done_word = "UNINSTALLED"
                state = (
                    "created and synced first; then the preload line goes, then the companions and the "
                    "marker; mlv2_sd_strikes and mlv2_sd_boot.log stay"
                )
                plan = [
                    f"PLAN uninstall over the USB debugger, nonce {nonce}",
                    (
                        f"  read first: debugger info and /version.txt (must be FW 2.00 {FW200_SYSTEM_VERSION}); "
                        f"{PRELOAD_PATH} must hold {DEBUGGER_PRELOAD_ENTRY}"
                    ),
                    f"  exec (stage): {stage_command(nonce)}",
                ]
                for remote in COMPANION_DESTS.values():
                    plan.append(f"  remove {remote}")
            if mode != "clear-lock":
                staged.append(
                    (out_dir / f"sdboot_{nonce}_worker.sh", paths["worker"], worker)
                )
                plan += [
                    _file_line("worker", *staged[-1]),
                    (
                        f"  push preload: the original {PRELOAD_PATH} just read and the exact new bytes -> "
                        f"{paths['preload_original']} and {paths['preload_expected']}"
                    ),
                    f"  lock: the stage exec takes {LOCK_PATH}; the worker gives it up after its receipt",
                    f"  marker: {DISABLE_MARKER} is {state}",
                    f"  preload: {PRELOAD_PATH} {preload_change}",
                    f"  exec (launch): {launch_command(paths['worker'], nonce)}",
                    (
                        f"  wait: read {paths['done']} every {DONE_POLL_INTERVAL_S:.0f} s for up to "
                        f"{DONE_POLL_TIMEOUT_S:.0f} s for {done_receipt(nonce, done_word).decode('ascii').strip()}"
                    ),
                    "  read back: "
                    + ", ".join(
                        [PRELOAD_PATH]
                        if mode == "repair-preload"
                        else [*COMPANION_DESTS.values(), PRELOAD_PATH, DISABLE_MARKER]
                    ),
                    f"  local files: {out_dir}",
                ]
    except Refused as exc:
        return refuse(str(exc))

    print("\n".join(plan))
    if not args.yes:
        print(
            f"{mode}: plan only; nothing was sent to the camera. Re-run with --yes to carry it out.",
            file=sys.stderr,
        )
        return RC_REFUSED

    uploads = [(local, remote) for local, remote, _ in staged]
    record: dict[str, object] = {
        "mode": mode,
        "nonce": nonce,
        "inert": bool(args.inert),
    }
    try:
        out_dir.mkdir(parents=True, exist_ok=False)
    except OSError as exc:
        return refuse(f"cannot make {out_dir}: {exc}; nothing was sent to the camera")

    def warn_unknown() -> None:
        print(
            f"{mode}: the camera state is UNKNOWN. Read back the files below before any retry, and do not "
            "reboot, power-cycle or pull the battery while the state is unknown.",
            file=sys.stderr,
        )

    with InterruptSignals() as signals:
        session: CameraSession | None = None
        try:
            try:
                for local, _, data in staged:
                    local.write_bytes(data)
                transport = (
                    transport_factory(prefix)
                    if transport_factory is not None
                    else CommandPrefixTransport(prefix)
                )
                session = CameraSession(transport, out_dir, sleep=sleep, clock=clock)
                if mode == "backup-etc":
                    result = run_backup_etc(session, out_dir)
                elif mode == "clear-lock":
                    result = run_clear_lock(session, nonce=nonce, lock_nonce=lock_nonce)
                elif mode == "install":
                    result = run_install(
                        session,
                        nonce=nonce,
                        build_info=build_info,
                        receipt=receipt,
                        uploads=uploads,
                        inert=args.inert,
                    )
                elif mode == "repair-preload":
                    result = run_repair_preload(
                        session, nonce=nonce, saved=saved_preload, uploads=uploads
                    )
                else:
                    result = run_uninstall(session, nonce=nonce, uploads=uploads)
                signals.held = True
            except KeyboardInterrupt as exc:
                if session is None or not session.stage_begun:
                    raise Refused(f"interrupted ({exc}) before the stage exec") from exc
                if mode == "clear-lock":
                    raise RunFailed(
                        f"interrupted ({exc}) at the unlocking exec, which writes only to RAM; run clear-lock again"
                    ) from exc
                raise StateUnknown(
                    f"interrupted ({exc}) after the stage began; the worker may be running"
                ) from exc
            except (OSError, ValueError, RuntimeError) as exc:
                # A local file, or anything else no step expected: what it means depends on how far the run was.
                problem = f"unexpected error ({type(exc).__name__}: {exc})"
                if session is None or not session.stage_begun:
                    raise Refused(f"{problem} before the stage exec") from exc
                if session.launch_begun:
                    raise StateUnknown(
                        f"{problem} after the worker was launched"
                    ) from exc
                raise RunFailed(
                    f"{problem}; no worker was launched and nothing under /setting or /etc was changed"
                ) from exc
        except Refused as exc:
            signals.held = True
            record.update(outcome="refused", error=str(exc))
            _write_record(out_dir, record)
            return refuse(f"{exc}; nothing was changed on the camera")
        except (RunFailed, StateUnknown) as exc:
            signals.held = True
            unknown = isinstance(exc, StateUnknown)
            print(
                f"{mode}: {'STOPPED, STATE UNKNOWN' if unknown else 'FAILED'}: {exc}",
                file=sys.stderr,
            )
            if unknown:
                warn_unknown()
            state_lines: list[str] = []
            if mode not in ("backup-etc", "clear-lock") and session is not None:
                if session.launch_begun:
                    lock_note = (
                        "the worker gives up the installer lock itself after its receipt. Before any other run that "
                        f"writes, use --mode clear-lock --lock-nonce {nonce}; it refuses while the worker runs"
                    )
                else:
                    lock_note = _allow_interrupt(
                        signals,
                        lambda: release_own_lock(session, nonce),
                        "giving up this run's installer lock was interrupted: use --mode clear-lock "
                        f"--lock-nonce {nonce} before the next run",
                    )
                print(f"{mode}: {lock_note}", file=sys.stderr)
                record["lock"] = lock_note
                state_lines, complete = read_back_state(session, signals)
                if session.launch_begun and not complete and not unknown:
                    unknown = True
                    print(
                        f"{mode}: the worker was launched and not every file could be read back",
                        file=sys.stderr,
                    )
                    warn_unknown()
                print(f"{mode}: camera state read back now:", file=sys.stderr)
                print("\n".join(state_lines), file=sys.stderr)
            record.update(
                outcome="unknown" if unknown else "failed",
                error=str(exc),
                state=state_lines,
            )
            _write_record(out_dir, record)
            return RC_UNKNOWN if unknown else RC_FAILED
        record.update(outcome="ok", result=result)
        _write_record(out_dir, record)
        print(json.dumps(result, indent=2))
        return 0


def _write_record(out_dir: Path, record: dict[str, object]) -> None:
    """Save the run's record; a failure is reported and never changes the exit code, which is about the camera."""
    path = out_dir / "run-receipt.json"
    try:
        with open(path, "x", encoding="utf-8") as fh:
            fh.write(json.dumps(record, indent=2, default=str) + "\n")
    except (OSError, ValueError) as exc:
        print(
            f"{record['mode']}: the record {path} could not be saved ({exc}); keep this output instead. "
            f"Outcome: {record.get('outcome')}",
            file=sys.stderr,
        )


def main(
    argv: list[str] | None = None,
    *,
    transport_factory: Callable[[list[str]], DebuggerTransport] | None = None,
    sleep: Callable[[float], None] = time.sleep,
    clock: Callable[[], float] = time.monotonic,
) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--mode",
        required=True,
        choices=(
            "prep-card",
            "dry-run",
            "install",
            "uninstall",
            "full-install",
            "full-uninstall",
            "backup-etc",
            "clear-lock",
            "repair-preload",
        ),
    )
    parser.add_argument("--build", type=Path, default=DEFAULT_SD_BUILD)
    parser.add_argument(
        "--sd-root", type=Path, help="Mounted SD card root directory for prep-card"
    )
    parser.add_argument("--clear-disable-markers", action="store_true")
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--identity-receipt", type=Path)
    parser.add_argument("--loader-manifest", type=Path)
    parser.add_argument("--owner-authorized-sd-boot", action="store_true")
    parser.add_argument("--confirm-firmware-200", action="store_true")
    parser.add_argument("--permit-control-pipe", action="store_true")
    parser.add_argument(
        "--allow-arrivederci",
        action="store_true",
        help="Allow MLV2.TAR builds that explicitly opted in to bundling Arrivederci.mod. "
        "A --transport debugger install still refuses them: it takes only the joint package.",
    )
    parser.add_argument(
        "--transport",
        choices=("debugger",),
        help=f"Use the USB debugger already on the camera ({', '.join(DEBUGGER_MODES)} only).",
    )
    parser.add_argument(
        "--debugger-cmd",
        help="Command prefix that runs `-m tools.camera_debugger` without a subcommand.",
    )
    parser.add_argument(
        "--inert", action="store_true", help="install: keep /setting/disable_sd_boot."
    )
    parser.add_argument(
        "--yes",
        action="store_true",
        help="Carry out the printed plan; without it nothing is sent.",
    )
    parser.add_argument(
        "--backup-receipt",
        type=Path,
        help="install: backup-receipt.json of a successful backup-etc of this camera.",
    )
    parser.add_argument(
        "--lock-nonce",
        help="clear-lock: the nonce of the run that holds the installer lock, as its output names it.",
    )
    parser.add_argument(
        "--preload-copy",
        type=Path,
        help="repair-preload: the original ld.so.preload an install saved in its output folder "
        "(sdboot_NONCE_preload_original).",
    )
    parser.add_argument(
        "--preload-sha256",
        help="repair-preload: the SHA-256 that install printed for that file.",
    )
    args = parser.parse_args(argv)

    if args.mode == "prep-card":
        if args.sd_root is None:
            parser.error("--mode prep-card requires --sd-root")
        build_info = validate_sd_build(
            args.build, allow_arrivederci=args.allow_arrivederci
        )
        res = prep_sd_card(
            args.sd_root, build_info, clear_disable_markers=args.clear_disable_markers
        )
        print(json.dumps(res, indent=2))
        return 0

    if args.mode == "dry-run":
        if args.output_dir is None:
            parser.error("--mode dry-run requires --output-dir under artifacts/")
        out = args.output_dir.resolve()
        if not out.is_relative_to(PROJECT_ROOT / "artifacts"):
            raise ValueError("--output-dir must stay under artifacts/")
        out.mkdir(parents=True, exist_ok=False)
        build_info = validate_sd_build(
            args.build, allow_arrivederci=args.allow_arrivederci
        )
        nonce = "0" * 32
        inst_sh = build_worker_script(
            mode="install", nonce=nonce, companions=build_info["companions"]
        )
        uninst_sh = build_worker_script(mode="uninstall", nonce=nonce)
        (out / "install_worker.sh").write_bytes(inst_sh)
        (out / "uninstall_worker.sh").write_bytes(uninst_sh)
        manifest = {
            "status": "dry_run_verified",
            "usb_contacted": False,
            "sd_build": build_info,
            "install_script_bytes": len(inst_sh),
            "install_script_sha256": sha256_bytes(inst_sh),
            "uninstall_script_bytes": len(uninst_sh),
            "uninstall_script_sha256": sha256_bytes(uninst_sh),
        }
        (out / "dry-run-manifest.json").write_text(
            json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
        )
        print(json.dumps(manifest, indent=2))
        return 0

    if not (
        args.owner_authorized_sd_boot
        and args.confirm_firmware_200
        and args.permit_control_pipe
    ):
        print(
            f"{args.mode}: Camera entry is closed by default. Explicit --owner-authorized-sd-boot, "
            "--confirm-firmware-200, and --permit-control-pipe are required.",
            file=sys.stderr,
        )
        return 2

    if args.mode in DEBUGGER_MODES and args.transport == "debugger":
        return run_debugger_mode(
            args, transport_factory=transport_factory, sleep=sleep, clock=clock
        )

    print(
        f"{args.mode}: ILCE-6400 FW 2.00 (054C:0CA8 -> 054C:0336) physical Jiritsu deployment is not yet "
        "qualified in this standalone module; use --mode dry-run / prep-card or QEMU overlay testing. "
        f"Only {', '.join(DEBUGGER_MODES)} with --transport debugger are open.",
        file=sys.stderr,
    )
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
