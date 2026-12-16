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
    holds the USB debugger's entry; it stages its files in RAM under ``/tmp_bt/a6400_sdboot/<nonce>``,
    starts the worker detached with one ``exec``, polls the worker's done file, reads every result
    back and closes the run with one more ``exec``. ``--inert`` keeps ``/setting/disable_sd_boot``.
    ``--inert --worker-only`` replaces ``/setting/mlv2_sd_boot.sh`` and writes nothing else.
    ``full-install`` and ``full-uninstall`` stay closed under every flag combination.
  - ``repair-preload --preload-copy FILE --preload-sha256 HEX`` with ``--transport debugger``: puts
    the original ``/etc/ld.so.preload`` an install saved back over a damaged, empty or missing one.
    ``uninstall`` refuses such a preload, and one with other entries. It writes nothing else.

Every mode that writes holds one kernel lock on the camera, ``flock`` on a file in RAM. The worker and
its children hold it until the last of them ends. Nothing can force it: while it is held a run is
refused (exit 2), so wait and run the same command again.

An ``install`` and a ``repair-preload`` are refused, and no mode that writes exits 0, unless the USB debugger can
start again: its two files have their pinned SHA-256, its daemon is executable, and neither
``/setting/disable_usb_debug`` nor ``/setting/run_once.sh`` exists. At the end a loader warning counts as not ready
too. A run that did its work and then finds that ends with exit 4: leave the camera on.

The debugger transport stays in Python: it is glue around the Python ``tools.camera_debugger``
client and this installer (``tools/AGENTS.md``).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import tarfile
import time
import uuid
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from types import FrameType
from typing import Protocol, Self, cast

from project_paths import PROJECT_ROOT
from src.a6400.targets.usb_debugger_compat import (
    DEFAULT_PAYLOAD_DAEMON,
    DEFAULT_PAYLOAD_LAUNCHER,
    PAYLOAD_ASSETS,
)
from tools.research.a6400a_sd_boot_install import (
    COMPANION_DESTS,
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
    "repair-preload",
)
DEBUGGER_PRELOAD_ENTRY = "/setting/usb_debug_launcher.so"
PRELOAD_PATH = "/etc/ld.so.preload"
STOCK_BAK_PATH = "/etc/ld.so.preload.stock_bak"
DISABLE_MARKER = "/setting/disable_sd_boot"
# The joint form (spec #65): its hook acts only in the debugger, and its card package is exactly this.
DEBUGGER_EXE = "/setting/a6400_usb_debugd.elf"
# What the debugger needs to start again after a restart: its two files whole, the daemon executable, and
# neither of the two files that stop or replace a start.
DEBUGGER_PINS = {
    DEBUGGER_PRELOAD_ENTRY: str(PAYLOAD_ASSETS[DEFAULT_PAYLOAD_LAUNCHER]["sha256"]),
    DEBUGGER_EXE: str(PAYLOAD_ASSETS[DEFAULT_PAYLOAD_DAEMON]["sha256"]),
}
DEBUGGER_STOPS = ("/setting/disable_usb_debug", "/setting/run_once.sh")
READY_RULE = (
    f"{' and '.join(DEBUGGER_PINS)} must be the pinned files, {DEBUGGER_EXE} must be executable, and neither "
    f"{' nor '.join(DEBUGGER_STOPS)} may exist"
)
# The runbook quotes this sentence.
NOT_READY = "the USB debugger may not start again after a restart; leave the camera on"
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
# How long the closing exec may find the lock held: the worker's shell ends just after its receipt.
CLOSE_LOCK_WAIT_S = 10.0
# The one lock of every mode that writes: a kernel flock on this file, made when missing, never removed or
# renamed. It, the run file and the run folders are on /tmp_bt, the camera's tmpfs; /tmp is flash, the vfat
# partition of /etc (evidence 0086).
TMP_BT = "/tmp_bt"
LOCK_PATH = f"{TMP_BT}/a6400_sdboot.flock"
# One line: `open <nonce>` (staged, that worker may start once), `used <nonce>` (it took its authorization),
# `closed <nonce>` (the PC read everything back) or `manual <word>` (a person's locked command).
RUN_PATH = f"{TMP_BT}/a6400_sdboot.run"
RUN_ROOT = f"{TMP_BT}/a6400_sdboot"
# RAM a run needs beside its uploads: the worker's log and receipt.
STAGE_SPARE_KIB = 32
# Line tags the locked execs, the launch exec and the worker print.
NO_RAM_TAG = "__A6400_SDBOOT_NO_RAM__"
LOCKED_TAG = "__A6400_SDBOOT_LOCKED__"
MOVED_TAG = "__A6400_SDBOOT_MOVED__"
FULL_TAG = "__A6400_SDBOOT_FULL__"
NOT_READY_TAG = "__A6400_SDBOOT_DEBUGGER_NOT_READY__"
CLOSED_TAG = "__A6400_SDBOOT_CLOSED__"
STAGE_TAG = "__A6400_SDBOOT_STAGE__"
LAUNCH_TAG = "__A6400_SDBOOT_LAUNCHED__"
DONE_TAG = "__A6400_SDBOOT_DONE__"
FAIL_TAG = "__A6400_SDBOOT_FAIL__"
# What the camera's loader (glibc 2.11.2) writes to stderr for each preload name it cannot load, every time a
# program starts. It splits the file at spaces, tabs, newlines and colons and ends a name at a NUL, so whatever
# bytes the file holds, one warning is one whole line.
LOADER_WARNING = re.compile(
    r"ERROR: ld\.so: object '[^ \t\n:\0]+' from /etc/ld\.so\.preload cannot be preloaded: ignored\."
)
# Exit codes of the debugger modes: refused, or interrupted before the stage, so no camera change; stopped
# with a known state, every file read back if a worker was launched; stopped with the camera state unknown: an
# interrupt once the stage began, and after the launch any lost answer (the closing exec's too), local error or
# incomplete read-back. RC_UNKNOWN is also the end of a run that did its work and then found NOT_READY.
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
    m = re.search(r"^set -- ([0-9a-f]{40}|[0-9a-f]{64})$", sh_text, re.MULTILINE)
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
    """Camera paths of one debugger run: its own folder in RAM, the staged files, worker and done file."""
    stage = f"{RUN_ROOT}/{nonce}"
    return {
        "dir": stage,
        "hook": f"{stage}/hook",
        "sh": f"{stage}/sh",
        "read": f"{stage}/read",
        "preload_original": f"{stage}/preload_original",
        "preload_expected": f"{stage}/preload_expected",
        "worker": f"{stage}/worker.sh",
        "done": f"{stage}/done",
    }


def build_worker_script(
    *,
    mode: str,
    nonce: str,
    companions: dict[str, dict[str, object]] | None = None,
    inert: bool = False,
    worker_only: bool = False,
) -> bytes:
    """Build the bounded `/bin/sh` worker for ILCE-6400 FW 2.00 install/uninstall.

    Install creates, checks and syncs ``disable_sd_boot`` before it replaces a companion or
    publishes the preload entry. ``inert`` keeps the marker to the end and checks it again before
    the success receipt; a plain install removes it only after the preload is synced. Uninstall
    creates the marker, then publishes the debugger's preload line alone, checks the live file for
    exactly that, and only then removes the companions and the marker. Both never delete ``ld.so.preload.stock_bak``, and fail (no success receipt) on any
    failed write, rename or sync.

    The worker never works out preload bytes. The PC stages the original it read and the exact bytes
    to publish; the worker compares whole files with ``cmp``, where a failed read counts as a
    difference, and stops before the rename on any of them with the live file untouched.

    The worker changes nothing unless it gets the installer lock and the run file says ``open`` with its
    nonce. It turns that into ``used`` first, so it can start only once. Descriptor 9 holds the lock and
    stays open to the end: a child that outlives the shell still holds it. A worker that may not start
    writes no receipt, because the receipt may be another copy's to write.
    Temporary files carry the nonce; uninstall removes the ones of every earlier run.

    ``repair-preload`` publishes the staged bytes and touches nothing else. It alone takes a live
    preload that is missing: then the PC stages no original, and the file must still be missing. It
    needs only ``/etc`` mounted, so damage elsewhere does not stop the repair.

    ``worker_only`` (an inert install) replaces the installed script and nothing else, and its script holds no
    code that writes the marker, ``/etc``, the hook or the reader. All of them must already be as an inert
    install of the same build leaves them.
    """
    if re.fullmatch(r"[0-9a-f]{32}", nonce) is None:
        raise ValueError("Worker nonce must be 32 lowercase hex characters")
    if mode not in ("install", "uninstall", "repair-preload"):
        raise ValueError(f"Unsupported worker mode: {mode!r}")
    if inert and mode != "install":
        raise ValueError("inert applies only to the install worker")
    if worker_only and not inert:
        raise ValueError("worker_only applies only to the inert install worker")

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
    common_head = f"""#!/bin/sh
set -u
bb=/bin/busybox
if [ -n "${{MLV2_TEST_NO_BUSYBOX:-}}" ]; then bb=""; fi
run_bb() {{ if [ -n "$bb" ]; then "$bb" "$@"; else "$@"; fi; }}
TMP_BT="${{MLV2_TEST_TMP_BT:-{TMP_BT}}}"
RUN_FILE="$TMP_BT{RUN_PATH.removeprefix(TMP_BT)}"
STAGE_DIR="$TMP_BT{stage_paths(nonce)["dir"].removeprefix(TMP_BT)}"
DONE_FILE="$STAGE_DIR/done"
SETTING_ROOT="${{MLV2_TEST_SETTING_ROOT:-/setting}}"
ETC_ROOT="${{MLV2_TEST_ETC_ROOT:-/etc}}"
MARKER="$SETTING_ROOT/disable_sd_boot"
preload="$ETC_ROOT/ld.so.preload"
new="sdboot_{nonce}.new"

stop() {{ echo "__A6400_SDBOOT_ERROR__:$1"; exit 1; }}
if [ -z "${{MLV2_TEST_SKIP_MOUNT_CHECK:-}}" ]; then
    run_bb grep -q ' {TMP_BT} tmpfs rw[, ]' /proc/mounts || stop "lock_not_in_ram"
fi
# The lock, held by this shell and by every child until the last of them ends. Nothing here closes descriptor 9.
exec 9>>"$TMP_BT{LOCK_PATH.removeprefix(TMP_BT)}"
run_bb flock -n 9 || stop "lock_held"
# The authorization works once, and is used up before anything on flash changes.
[ "$(run_bb cat "$RUN_FILE")" = "open {nonce}" ] || stop "run_not_open"
echo "used {nonce}" >"$RUN_FILE"
[ "$(run_bb cat "$RUN_FILE")" = "used {nonce}" ] || stop "run_not_used"
exec >"$STAGE_DIR/worker.log" 2>&1
echo "__A6400_WORKER_LOG__:{nonce}"

finish() {{ echo "$1" >"$DONE_FILE.tmp" && run_bb mv -f "$DONE_FILE.tmp" "$DONE_FILE"; }}
fail() {{
    echo "__A6400_SDBOOT_ERROR__:$1"
    finish "{FAIL_TAG}:{nonce}:$1"
    exit 1
}}

if [ -z "${{MLV2_TEST_SKIP_MOUNT_CHECK:-}}" ]; then
    run_bb grep -q ' /etc vfat rw[, ]' /proc/mounts || fail "etc_not_mounted_rw"{setting_mount}
fi{folder_checks}
"""
    marker_writer = """
# The hook stays inert while this marker exists (sd_boot_hook.c: access F_OK).
publish_marker() {
    echo 1 > "$MARKER.$new" || fail "marker_write_failed"
    run_bb mv -f "$MARKER.$new" "$MARKER" || fail "marker_mv_failed"
    [ -f "$MARKER" ] || fail "marker_verify_failed"
    run_bb sync || fail "marker_sync_failed"
}
"""
    preload_checks = f"""
# The original the PC read and the exact bytes to publish, both staged by the PC.
preload_original="$STAGE_DIR/preload_original"
preload_expected="$STAGE_DIR/preload_expected"
preload_new="$preload.$new"
same_bytes() {{ run_bb cmp -s "$1" "$2"; }}
live_is_original() {{
    if [ ! -e "$preload_original" ]; then {missing_original}; return; fi
    same_bytes "$preload_original" "$preload"
}}

# Before any change: what an earlier run left is on flash, the new bytes keep the debugger's line and the live
# file is the one the PC read.
check_preload_inputs() {{
    run_bb sync || fail "first_sync_failed"
    # No grep -x: BusyBox 1.16.1 has none, and one FW 2.00 build ships the older 1.13.4 (E2763).
    run_bb grep -q '^{DEBUGGER_PRELOAD_ENTRY.replace(".", "[.]")}$' "$preload_expected" || fail "expected_preload_lacks_debugger"
    live_is_original || fail "preload_is_not_the_original"
}}
"""
    preload_writer = """
# The live file is replaced only by a rename of a candidate that was compared and synced.
publish_preload() {
    if ! same_bytes "$preload_original" "$preload_expected"; then
        run_bb cp -f "$preload_expected" "$preload_new" || fail "preload_candidate_write_failed"
        same_bytes "$preload_expected" "$preload_new" || fail "preload_candidate_mismatch"
        run_bb sync || fail "preload_candidate_sync_failed"
        live_is_original || fail "preload_changed_before_rename"
        run_bb mv -f "$preload_new" "$preload" || fail "mv_preload_failed"
    fi
    same_bytes "$preload_expected" "$preload" || fail "verify_preload_failed"
    run_bb sync || fail "preload_sync_failed"
}
"""
    digest_check = """
verify_digest() {
    expected=$1; path=$2
    if [ "${#expected}" -eq 40 ]; then
        actual=$(run_bb sha1sum "$path" 2>/dev/null | run_bb cut -d' ' -f1) || return 1
    else
        actual=$(run_bb sha256sum "$path" 2>/dev/null | run_bb cut -d' ' -f1) || return 1
    fi
    [ "$actual" = "$expected" ]
}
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
        body = f"""{digest_check}stage_hook="$STAGE_DIR/hook"
stage_sh="$STAGE_DIR/sh"
stage_read="$STAGE_DIR/read"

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
        if worker_only:
            body = f"""{digest_check}
script="$SETTING_ROOT/{SCRIPT_NAME}"
stock_bak="$ETC_ROOT/ld.so.preload.stock_bak"
drop() {{ run_bb rm -f "$script.$new"; fail "$1"; }}
# Everything but the script is as an inert install of this build leaves it. A failed read is a difference.
unchanged() {{
    [ -f "$MARKER" ] || drop "marker_missing_$1"
    same_bytes "$preload_expected" "$preload" || drop "preload_not_expected_$1"
    [ -s "$stock_bak" ] && run_bb cat "$stock_bak" >/dev/null || drop "stock_bak_missing_or_unreadable_$1"
    verify_digest '{h_sha}' "$SETTING_ROOT/{HOOK_NAME}" || drop "hook_not_the_builds_$1"
    verify_digest '{r_sha}' "$SETTING_ROOT/{READER_NAME}" || drop "reader_not_the_builds_$1"
}}
verify_digest '{s_sha}' "$STAGE_DIR/sh" || fail "stage_sh_sha"
[ -f "$script" ] || fail "no_installed_script"
check_preload_inputs
unchanged before
run_bb cp -f "$STAGE_DIR/sh" "$script.$new" || drop "cp_failed"
run_bb chmod 755 "$script.$new" || drop "chmod_failed"
run_bb sync || drop "new_script_sync_failed"
verify_digest '{s_sha}' "$script.$new" || drop "verify_new_script"
unchanged before_rename
run_bb mv -f "$script.$new" "$script" || drop "mv_failed"
run_bb sync || fail "script_sync_failed"
verify_digest '{s_sha}' "$script" || fail "verify_final_script"
unchanged after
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
# No library goes while the live preload could still name it.
[ "$(run_bb cat "$preload")" = "{DEBUGGER_PRELOAD_ENTRY}" ] || fail "preload_not_debugger_only"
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
    if worker_only:
        marker_writer = preload_writer = ""
    encoded = (
        common_head + marker_writer + preload_checks + preload_writer + body
    ).encode("ascii")
    if len(encoded) > MAX_CONTROL_UPLOAD:
        raise ValueError("Generated worker script exceeds single-packet Jiritsu limit")
    return encoded


def locked_command(body: str) -> str:
    """One exec that runs ``body`` while its shell holds the installer lock, and stops if ``/tmp_bt`` is not RAM.

    Its stderr goes first: over a damaged preload the loader warns there for every program the shell starts, which
    could push the tag past the reply's size limit. The exit status and the tags still tell every failure.
    No double quotes, here or in ``body``: the command may pass through a Windows command line.
    """
    return (
        "exec 2>/dev/null ; b=/bin/busybox ; "
        f"$b grep -q ' {TMP_BT} tmpfs rw[, ]' /proc/mounts || {{ echo {NO_RAM_TAG} ; exit 1 ; }} ; "
        f"exec 9>>{LOCK_PATH} ; $b flock -n 9 || {{ echo {LOCKED_TAG} ; exit 1 ; }} ; {body}"
    )


def ready_check() -> str:
    """Shell for a ``locked_command`` body: stop unless the USB debugger can start again (``READY_RULE``)."""
    tests = [f"[ -x {DEBUGGER_EXE} ]"]
    tests += [f"[ ! -e {path} ]" for path in DEBUGGER_STOPS]
    tests += [
        f"$b sha256sum {path} | $b grep -q ^{pin}"
        for path, pin in DEBUGGER_PINS.items()
    ]
    return f"{' && '.join(tests)} || {{ echo {NOT_READY_TAG} ; exit 1 ; }}"


def stage_command(
    nonce: str,
    run_before: bytes | None,
    need_kib: int,
    *,
    check_debugger: bool = True,
) -> str:
    """The one exec that makes this run's folder and authorizes its worker, if no other run came between.

    It makes nothing unless the debugger can start again; an uninstall leaves that check to its closing exec,
    so that the hook can always be removed. ``run_before`` is the run file as the PC read it (None: missing).
    The older folders go before the space check, so that leftovers cannot block every later run. The camera's
    BusyBox has no ``df``: writing a file of ``need_kib`` is the check.
    """
    stage = stage_paths(nonce)["dir"]
    unchanged = (
        f"[ ! -e {RUN_PATH} ]"
        if run_before is None
        else f"$b sha1sum {RUN_PATH} | $b grep -q ^{sha1_bytes(run_before)}"
    )
    return locked_command(
        f"{unchanged} || {{ echo {MOVED_TAG} ; exit 1 ; }} ; "
        f"{f'{ready_check()} ; ' if check_debugger else ''}"
        f"$b rm -rf {RUN_ROOT} && $b mkdir {RUN_ROOT} {stage} || exit 1 ; "
        f"$b dd if=/dev/zero of={stage}/space bs=1024 count={need_kib} || "
        f"{{ $b rm -rf {RUN_ROOT} ; echo {FULL_TAG} ; exit 1 ; }} ; "
        f"$b rm {stage}/space && echo open {nonce} > {RUN_PATH} && "
        f"case $($b cat {RUN_PATH}) in 'open {nonce}') echo {STAGE_TAG}:{nonce}:OK ;; *) exit 1 ;; esac"
    )


def close_command(nonce: str, word: str) -> str:
    """The one exec that ends a run the PC has read back: its worker is gone, its receipt is there, the debugger
    can start again, all is synced."""
    receipt = done_receipt(nonce, word).decode("ascii").strip()
    return locked_command(
        f"case $($b cat {RUN_PATH}) in 'used {nonce}') ;; *) exit 1 ;; esac ; "
        f"case $($b cat {stage_paths(nonce)['done']}) in '{receipt}') ;; *) exit 1 ;; esac ; "
        f"{ready_check()} ; "
        f"$b sync && echo closed {nonce} > {RUN_PATH} && "
        f"case $($b cat {RUN_PATH}) in 'closed {nonce}') echo {CLOSED_TAG}:{nonce}:OK ;; *) exit 1 ;; esac"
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

    @property
    def answer(self) -> str:
        """The output without its last newline; a truncated one says so, and then equals no tag line."""
        cut = "\n[Output truncated]" if self.truncated else ""
        return self.output.removesuffix("\n") + cut


def split_loader_warnings(output: str) -> tuple[list[str], str]:
    """The loader warnings ``output`` starts with, and everything from the first line that is not one."""
    warnings = []
    while True:
        line, newline, rest = output.partition("\n")
        if not newline or LOADER_WARNING.fullmatch(line) is None:
            return warnings, output
        warnings.append(line)
        output = rest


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
        # A Windows Python writes to a pipe in the ANSI code page and fails on a character outside it, which a
        # loader warning about random bytes holds. WSLENV hands the variable on to Windows programs.
        shared = [v for v in (os.environ.get("WSLENV"), "PYTHONIOENCODING") if v]
        env = {
            **os.environ,
            "PYTHONIOENCODING": "utf-8",
            "WSLENV": ":".join(shared),
        }
        try:
            proc = subprocess.run(
                [*self.prefix, *args],
                env=env,
                capture_output=True,
                timeout=timeout,
                check=False,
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
        if self.windows:
            out = out.replace("\r\n", "\n")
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
        # Set just before the launching exec: from there the worker may have written to flash.
        self.launch_begun = False
        # Every loader warning taken off a reply, for the run's record.
        self.loader_warnings: list[str] = []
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
        """The reply to ``command``, without the loader warnings it starts with."""
        if len(command.encode("utf-8")) >= EXEC_PAYLOAD_LIMIT:
            raise ValueError(
                f"exec command is {len(command)} bytes; the daemon takes at most {EXEC_PAYLOAD_LIMIT - 1}"
            )
        reply = self.transport.exec(command)
        warnings, rest = split_loader_warnings(reply.output)
        self.loader_warnings += warnings
        for line in warnings:
            # A name can be any bytes, control characters too.
            print(f"camera loader: {line!r}", file=sys.stderr)
        return ExecResult(reply.status, rest, reply.truncated)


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


def read_live_state(
    session: CameraSession,
) -> tuple[dict[str, str], bytes | None, bytes | None]:
    """The camera's identity, its run file and its preload, in that order: a run that comes between the two
    reads moves the run file on, and the stage exec then refuses."""
    try:
        return (
            camera_identity(session),
            session.read_or_none(RUN_PATH, "run-file"),
            session.read_or_none(PRELOAD_PATH, "preload-before"),
        )
    except (TransportError, RemoteFileMissing) as exc:
        raise Refused(
            f"could not read the camera identity, {RUN_PATH} and {PRELOAD_PATH}: {exc}"
        ) from exc


def check_firmware(camera: dict[str, str]) -> None:
    if camera["firmware"] != FW200_SYSTEM_VERSION:
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, not FW 2.00 {FW200_SYSTEM_VERSION!r}"
        )


def stage_need_kib(uploads: list[tuple[Path, str]]) -> int:
    """The KiB of ``/tmp_bt`` this run needs: every upload in whole 4 KiB pages, and the spare."""
    pages = sum(-(-local.stat().st_size // 4096) for local, _ in uploads)
    return STAGE_SPARE_KIB + 4 * pages


def _stage_and_launch(
    session: CameraSession,
    nonce: str,
    run_before: bytes | None,
    uploads: list[tuple[Path, str]],
    *,
    check_debugger: bool = True,
    allow_warnings: bool = True,
) -> None:
    """Make and authorize the run's folder with one exec, push ``uploads``, launch the worker with one exec.

    Without ``allow_warnings`` a loader warning in the stage's reply is refused, with nothing pushed or launched.
    """
    paths = stage_paths(nonce)
    need_kib = stage_need_kib(uploads)
    refusals = {
        NO_RAM_TAG: f"{TMP_BT} is not mounted as the camera's RAM disk, so there is no lock to take",
        LOCKED_TAG: f"another run or command still holds the installer lock {LOCK_PATH}. Wait and run the same "
        "command again; nothing can force the lock",
        MOVED_TAG: f"another run or command changed {RUN_PATH} after this run read it. Run the same command again",
        FULL_TAG: f"{TMP_BT} does not have the {need_kib} KiB this run needs",
        NOT_READY_TAG: f"{NOT_READY}. This was checked and did not hold: {READY_RULE}",
    }
    session.stage_begun = True
    try:
        staged = session.exec(
            stage_command(nonce, run_before, need_kib, check_debugger=check_debugger)
        )
    except TransportError as exc:
        raise RunFailed(
            f"stage exec failed ({exc}); nothing under /setting or /etc was changed"
        ) from exc
    answer = staged.answer
    refusal = refusals.get(answer)
    if refusal is not None:
        raise Refused(refusal)
    if staged.status != 0 or answer != f"{STAGE_TAG}:{nonce}:OK":
        raise RunFailed(
            f"stage dir {paths['dir']} was not created and verified (status {staged.status}, "
            f"output {answer!r}); nothing under /setting or /etc was changed"
        )
    if session.loader_warnings and not allow_warnings:
        raise Refused(
            f"the camera's loader cannot load a library that {PRELOAD_PATH} names (its warnings are above). If it "
            f"is {PRELOAD_ENTRY}, run --mode uninstall first. No worker was launched; the run's empty folder in "
            "the camera's RAM stays"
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
    if launched.status != 0 or launched.answer != f"{LAUNCH_TAG}:{nonce}":
        raise StateUnknown(
            f"the launching exec answered status {launched.status} with {launched.answer!r}"
        )


def close_run(session: CameraSession, nonce: str, word: str) -> None:
    """The closing exec, after the read-back: only its own answer makes the run a success.

    The preload is right by now, so a loader warning in the reply means that a library in it does not load.
    """
    deadline = session.clock() + CLOSE_LOCK_WAIT_S
    while True:
        warnings_before = len(session.loader_warnings)
        try:
            closed = session.exec(close_command(nonce, word))
        except TransportError as exc:
            raise StateUnknown(f"the closing exec failed ({exc})") from exc
        answer = closed.answer
        warned = len(session.loader_warnings) > warnings_before
        if warned or answer == NOT_READY_TAG:
            why = (
                f"the camera's loader cannot load a library that {PRELOAD_PATH} names"
                if warned
                else f"this was checked and did not hold: {READY_RULE}"
            )
            raise StateUnknown(
                f"{NOT_READY}. The closing exec answered status {closed.status} with {answer!r}; {why}"
            )
        if closed.status == 0 and answer == f"{CLOSED_TAG}:{nonce}:OK":
            return
        if answer != LOCKED_TAG or session.clock() >= deadline:
            raise StateUnknown(
                f"the closing exec answered status {closed.status} with {answer!r}"
            )
        session.sleep(0.5)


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
    worker_only: bool = False,
) -> dict[str, object]:
    """Install (or ``inert`` install) over the debugger; every result is read back before success.

    ``worker_only`` wants the live preload to be the debugger's line and this installer's, byte for byte.
    """
    camera, run_before, before = read_live_state(session)
    backed_up = cast("dict[str, object]", receipt["camera"])
    if camera["identity"] != backed_up.get("identity"):
        raise Refused(
            "this camera's debugger identity differs from the backup receipt's; take a backup-etc of this camera"
        )
    if camera["firmware"] != backed_up.get("firmware"):
        raise Refused(
            f"/version.txt reads {camera['firmware']!r}, the backup receipt {backed_up.get('firmware')!r}"
        )
    problems = preload_install_problems(before)
    if before is None or problems:
        raise Refused("; ".join(problems))
    expected_preload = preload_with_entry(before)
    if worker_only:
        expected_preload = preload_with_entry(
            DEBUGGER_PRELOAD_ENTRY.encode("ascii") + b"\n"
        )
        if before != expected_preload:
            raise Refused(
                f"{PRELOAD_PATH} reads {before!r}, not {expected_preload!r}; --worker-only never changes it"
            )

    _stage_and_launch(
        session,
        nonce,
        run_before,
        stage_preload(session, nonce, before, expected_preload) + uploads,
        allow_warnings=False,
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
        "status": ("worker_" if worker_only else "")
        + ("installed_inert" if inert else "installed"),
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
    """Uninstall over the debugger: marker first, the debugger's line alone, then companions and marker.

    Refused unless the live preload holds the debugger's line and nothing else but the hook's exact line: a near
    copy of that line would stay and name a library this mode deletes.
    """
    camera, run_before, before = read_live_state(session)
    check_firmware(camera)
    problems = preload_install_problems(before)
    if before is None or problems:
        raise Refused(
            "; ".join(problems)
            + ". Put the saved original back with --mode repair-preload first"
        )
    expected_preload = DEBUGGER_PRELOAD_ENTRY.encode("ascii") + b"\n"

    _stage_and_launch(
        session,
        nonce,
        run_before,
        stage_preload(session, nonce, before, expected_preload) + uploads,
        check_debugger=False,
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
    camera, run_before, before = read_live_state(session)
    check_firmware(camera)
    if before is not None and len(before) >= SMALL_READ_LIMIT:
        raise Refused(
            f"{PRELOAD_PATH} reached the {SMALL_READ_LIMIT}-byte read limit, so it was not read whole"
        )

    _stage_and_launch(
        session,
        nonce,
        run_before,
        stage_preload(session, nonce, before, saved) + uploads,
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
    if args.worker_only and not args.inert:
        return refuse("--worker-only applies only to --mode install --inert")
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
            stage_line = (
                f"  exec (stage): {stage_command(nonce, None, STAGE_SPARE_KIB, check_debugger=mode != 'uninstall')} ; "
                f"count grows by the KiB of this run's files, and if {RUN_PATH} exists the test is for the SHA-1 "
                "this run reads first"
            )
            if mode == "install":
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
                    mode="install",
                    nonce=nonce,
                    companions=companions,
                    inert=args.inert,
                    worker_only=args.worker_only,
                )
                keys = ("sh",) if args.worker_only else ("hook", "sh", "read")
                for key in keys:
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
                preload_change = (
                    f"gains the line {PRELOAD_ENTRY}; every other byte stays, {DEBUGGER_PRELOAD_ENTRY} included; "
                    f"{STOCK_BAK_PATH} is never removed"
                )
                if args.worker_only:
                    state = "required and never written"
                    preload_change = (
                        f"must hold {DEBUGGER_PRELOAD_ENTRY} and {PRELOAD_ENTRY} already, {STOCK_BAK_PATH} must exist, "
                        "and the installed hook and reader must be this build's; none of them is ever written"
                    )
                plan = [
                    f"PLAN {'worker-only ' if args.worker_only else ''}{'inert ' if args.inert else ''}install over the USB debugger, nonce {nonce}",
                    f"  backup receipt: {args.backup_receipt} (sha256 {receipt.get('sha256')})",
                    (
                        "  read first: debugger info and /version.txt must match the receipt; "
                        f"{PRELOAD_PATH} must hold {DEBUGGER_PRELOAD_ENTRY} and nothing else but {PRELOAD_ENTRY}"
                    ),
                    stage_line,
                ]
                for (local, remote, data), key in zip(staged, keys):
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
                    stage_line,
                ]
            else:
                worker = build_worker_script(mode="uninstall", nonce=nonce)
                done_word = "UNINSTALLED"
                state = (
                    "created and synced first; then the preload line goes, then the companions and the "
                    "marker; mlv2_sd_strikes and mlv2_sd_boot.log stay"
                )
                preload_change = f"becomes the line {DEBUGGER_PRELOAD_ENTRY} alone; {STOCK_BAK_PATH} is never removed"
                plan = [
                    f"PLAN uninstall over the USB debugger, nonce {nonce}",
                    (
                        f"  read first: debugger info and /version.txt (must be FW 2.00 {FW200_SYSTEM_VERSION}); "
                        f"{PRELOAD_PATH} must hold {DEBUGGER_PRELOAD_ENTRY} and nothing else but {PRELOAD_ENTRY}"
                    ),
                    stage_line,
                ]
                for remote in COMPANION_DESTS.values():
                    plan.append(f"  remove {remote}")
            staged.append(
                (out_dir / f"sdboot_{nonce}_worker.sh", paths["worker"], worker)
            )
            plan += [
                _file_line("worker", *staged[-1]),
                (
                    f"  push preload: the original {PRELOAD_PATH} just read and the exact new bytes -> "
                    f"{paths['preload_original']} and {paths['preload_expected']}"
                ),
                f"  lock: {LOCK_PATH}, held by the stage exec, by the worker to its end, and by the closing exec",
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
                f"  exec (close): {close_command(nonce, done_word)}",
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
                record["loader_warnings"] = session.loader_warnings
                if mode == "backup-etc":
                    result = run_backup_etc(session, out_dir)
                elif mode == "install":
                    result = run_install(
                        session,
                        nonce=nonce,
                        build_info=build_info,
                        receipt=receipt,
                        uploads=uploads,
                        inert=args.inert,
                        worker_only=args.worker_only,
                    )
                elif mode == "repair-preload":
                    result = run_repair_preload(
                        session, nonce=nonce, saved=saved_preload, uploads=uploads
                    )
                else:
                    result = run_uninstall(session, nonce=nonce, uploads=uploads)
                if mode != "backup-etc":
                    close_run(session, nonce, done_word)
                signals.held = True
            except KeyboardInterrupt as exc:
                if session is None or not session.stage_begun:
                    raise Refused(f"interrupted ({exc}) before the stage exec") from exc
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
            return refuse(f"{exc}; nothing was changed on the camera's flash")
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
            if mode != "backup-etc" and session is not None:
                if session.launch_begun and args.worker_only:
                    print(
                        f"{mode}: --worker-only writes {COMPANION_DESTS['sh']} and nothing else. Leave the camera on "
                        "and run the same command again until it exits 0; do not use --mode uninstall for this, "
                        "because it writes /etc.",
                        file=sys.stderr,
                    )
                elif session.launch_begun:
                    print(
                        f"{mode}: before any restart or battery change, run --mode uninstall until it exits 0, with "
                        "--mode repair-preload before it if it asks for that. Matching files are not enough.",
                        file=sys.stderr,
                    )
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
        "--worker-only",
        action="store_true",
        help="install --inert: replace /setting/mlv2_sd_boot.sh alone. Refused unless the marker, the preload, its "
        "stock backup, the hook and the reader are as an inert install of this build leaves them.",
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
