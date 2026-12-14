#!/usr/bin/env python3
"""End-to-end test of the WiFiSync camera-side server against the reference client.

Builds the x86-64 host server from the same `wifisync_core.c` the camera mod
embeds, then runs the real protocol matrix over TCP:

  * discovery + Smart Single-Best (JPG -> JPG, ARW -> ARW, RAW+JPG -> ARW only)
  * full download with size/CRC-32/SHA-256 agreement
  * interrupted transfer resumed with `Range: bytes=<offset>-`
  * resume with the CRC not known yet (--no-crc-step, as on the camera): one
    pass, `X-CRC32: pending`, CRC in /manifest after it, checked at /ack;
    RFC 7233 edges (end below start, end 2^32-1, start past the end)
  * POST /ack watermark, duplicate ack, 409 on a wrong size
  * per-file acks: a newer photo acked first does not pass older pending
    ones; holes, OFF/ON with holes, ack_mode/acked_ahead/ring_free in /status
  * /events long-poll wake on a new photo (and the head advancing)
  * a .ARW written after its sibling .JPG was queued supersedes the JPG
  * 15-photo mixed burst, no duplicates, every file bit-identical
  * repeated manifest pass adds nothing
  * B17: folder-mode OFF/ON re-queues the photos never acknowledged, and only those
  * GET /preview/<seq> on synthetic ARW-like TIFFs: valid, JPG, truncated,
    offset past EOF, IFD loop, no preview, not a TIFF, fallback under the cap
  * the shipped wifisync.cfg and a hostile one parse and the server starts

Receipts: artifacts/tests/wifisync-host-matrix/receipt.json (+ server.log).
Run from the repository root:

    wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && python3 mods/wifisync/test_wifisync_host.py"
"""

from __future__ import annotations

import calendar
import hashlib
import http.client
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tools.research.wifisync_client import WifiSyncClient, WifiSyncError  # noqa: E402

MOD = ROOT / "mods" / "wifisync"
OUT = ROOT / "artifacts" / "tests" / "wifisync-host-matrix"

CHECKS: list[dict] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    CHECKS.append({"name": name, "pass": bool(cond), "detail": detail})
    print(
        ("PASS " if cond else "FAIL ")
        + name
        + (("  " + detail) if detail and not cond else "")
    )
    if not cond:
        raise AssertionError(name + (" " + detail if detail else ""))


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def build_server() -> Path:
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "wifisync_host"
    cmd = [
        "gcc",
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-O2",
        "-I",
        str(MOD),
        "-o",
        str(exe),
        str(MOD / "wifisync_core.c"),
        str(MOD / "wifisync_host.c"),
    ]
    subprocess.run(cmd, check=True)
    return exe


def crc32_file(path: Path) -> str:
    crc = 0
    with open(path, "rb") as fh:
        while True:
            b = fh.read(256 * 1024)
            if not b:
                break
            crc = zlib.crc32(b, crc)
    return format(crc & 0xFFFFFFFF, "08x")


def make_photo(card: Path, index: int, ext: str, size: int) -> Path:
    path = card / f"DSC0{index:04d}.{ext}"
    data = bytearray(size)
    for i in range(size):
        data[i] = (index * 131 + i * 31 + 7) & 0xFF
    path.write_bytes(data)
    return path


def wait_until(fn, timeout: float = 25.0, interval: float = 0.2):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    return last


def main() -> int:
    server_exe = build_server()
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-host-"))
    card = tmp / "card"
    card.mkdir()
    out = tmp / "out"
    state = tmp / "state.json"
    port = free_port()
    log = open(OUT / "server.log", "w", encoding="utf-8")

    # Initial card: JPG only, ARW only, and RAW+JPG.
    src = {
        1: {"JPG": make_photo(card, 1, "JPG", 6000)},
        2: {"ARW": make_photo(card, 2, "ARW", 150000)},
        3: {
            "JPG": make_photo(card, 3, "JPG", 5000),
            "ARW": make_photo(card, 3, "ARW", 200000),
        },
    }

    proc = subprocess.Popen(
        [
            str(server_exe),
            "--root",
            str(card),
            "--port",
            str(port),
            "--duration",
            "120",
        ],
        stdout=log,
        stderr=subprocess.STDOUT,
    )
    try:
        ready = wait_until(lambda: _probe(port), timeout=10)
        check("server_ready", bool(ready))

        client = WifiSyncClient("127.0.0.1", port, out, state, timeout=10.0)

        # --- discovery + Smart Single-Best -------------------------------
        def manifest_names():
            m = client.manifest_all(0)
            return [f["name"] for f in m["files"]]

        names = wait_until(lambda: manifest_names() or None, timeout=20) or []
        check(
            "discover_three_stems",
            sorted(names) == ["DSC00001.JPG", "DSC00002.ARW", "DSC00003.ARW"],
            repr(names),
        )
        check("smart_jpg_only", "DSC00001.JPG" in names)
        check("smart_arw_only", "DSC00002.ARW" in names)
        check("smart_raw_plus_jpg_skips_jpg", "DSC00003.JPG" not in names)

        # The stem right after the last discovered photo must be found: the
        # discovery sweep's trailing misses must not push the watch window past it.
        make_photo(card, 4, "JPG", 5500)
        check(
            "next_stem_after_discovery",
            bool(wait_until(lambda: "DSC00004.JPG" in manifest_names(), timeout=15)),
        )

        st = client.status()
        for key in (
            "camera_id",
            "fw",
            "queue_len",
            "power_state",
            "ap_chanspec",
            "uptime_ms",
        ):
            check(f"status_has_{key}", key in st, repr(st))
        check("status_power_active", st["power_state"] == 2)
        check(
            "status_ap_recovery_fields",
            st.get("ap_recoveries") == 0 and st.get("last_recover_rc") == 0,
            repr(st),
        )
        check(
            "status_dead_chip_fields",
            all(
                st.get(k) == 0
                for k in (
                    "chip_dead",
                    "restart_needed",
                    "wakes",
                    "suspend_hook",
                    "presuspends",
                    "last_presuspend_rc",
                )
            ),
            repr(st),
        )

        # --- full download with independent hash -------------------------
        info = client.download(1, out / "DSC00001.JPG")
        check("download_size", info["size"] == src[1]["JPG"].stat().st_size)
        check("download_crc", info["crc32"] == crc32_file(src[1]["JPG"]))
        check(
            "download_sha256",
            info["sha256"] == hashlib.sha256(src[1]["JPG"].read_bytes()).hexdigest(),
        )

        # --- interrupted transfer resumed with Range ---------------------
        seq = next(
            f["seq_id"]
            for f in client.manifest_all(0)["files"]
            if f["name"] == "DSC00003.ARW"
        )
        total = src[3]["ARW"].stat().st_size
        part = out / "DSC00003.ARW.part"
        part.parent.mkdir(parents=True, exist_ok=True)
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        conn.request("GET", f"/file/{seq}")
        r = conn.getresponse()
        first = r.read(64 * 1024)
        conn.close()
        part.write_bytes(first)
        check("resume_partial_written", part.stat().st_size == 64 * 1024)
        info = client.download(seq, out / "DSC00003.ARW")
        check(
            "resume_used_range",
            info["resumed_from"] == 64 * 1024,
            str(info["resumed_from"]),
        )
        check("resume_size", info["size"] == total)
        check(
            "resume_sha256",
            info["sha256"] == hashlib.sha256(src[3]["ARW"].read_bytes()).hexdigest(),
        )
        check("part_removed", not part.exists())

        # --- ack / duplicate ack / 409 ----------------------------------
        acks = {
            1: client.ack(
                1,
                info["size"] if False else src[1]["JPG"].stat().st_size,
                crc32_file(src[1]["JPG"]),
            )
        }
        check("ack_1", acks[1]["acked"] is True)
        dup = client.ack(1, src[1]["JPG"].stat().st_size, crc32_file(src[1]["JPG"]))
        check("ack_idempotent", dup.get("duplicate") is True and dup["ack"] == 1)
        bad = _post_ack(port, seq + 1000, {"size": 1})
        check("ack_unknown_404", bad[0] == 404, str(bad[0]))
        bad = _post_ack(port, seq, {"size": 1})
        check("ack_size_mismatch_409", bad[0] == 409, str(bad[0]))

        # --- /events long-poll wake -------------------------------------
        st = client.status()
        base = int(st["next_index"]) + 1
        woke: dict = {}

        def poll():
            try:
                woke["r"] = client.wait_event(st["queue_head"], timeout=20)
            except Exception as exc:  # noqa: BLE001
                woke["err"] = repr(exc)

        t = threading.Thread(target=poll)
        t.start()
        time.sleep(0.5)
        make_photo(card, base, "ARW", 160000)
        t.join(timeout=25)
        check("events_woke", bool(woke.get("r", {}).get("woke")), repr(woke))
        # The wake can come from the capture notice (events++ in
        # ws_note_capture) before the scan has queued the photo, so a wake alone
        # does not prove a new entry: require the head to advance, and let the
        # scan catch up so the next stems do not collide with this one.
        check(
            "events_photo_queued",
            bool(
                wait_until(
                    lambda: (
                        int(client.status()["next_index"]) > base
                        and int(client.status()["queue_head"]) > int(st["queue_head"])
                    ),
                    timeout=15,
                )
            ),
        )

        # --- late ARW sibling of an already queued JPG --------------------
        # The JPG is seen by a scan first; the ARW of the same stem lands later
        # and must still supersede it. The camera gets the resync from its
        # capture hook; the host harness approximates it with the directory mtime.
        st = client.status()
        late = int(st["next_index"]) + 1
        make_photo(card, late, "JPG", 6500)
        late_jpg = f"DSC0{late:04d}.JPG"
        late_arw = f"DSC0{late:04d}.ARW"
        check(
            "late_jpg_queued_first",
            bool(
                wait_until(
                    lambda: (
                        late_jpg in {f["name"] for f in client.manifest_all(0)["files"]}
                    ),
                    timeout=15,
                )
            ),
        )
        # Margin beyond one 300 ms scan tick plus the 300 ms burst quiet window, so
        # the ARW below is a distinct later write and not part of the same scan.
        time.sleep(1.0)
        make_photo(card, late, "ARW", 180000)
        check(
            "late_arw_queued",
            bool(
                wait_until(
                    lambda: (
                        late_arw in {f["name"] for f in client.manifest_all(0)["files"]}
                    ),
                    timeout=15,
                )
            ),
        )
        # Re-read: manifest_all() spans several requests, so the snapshot that
        # first showed the ARW can still carry the JPG fetched one page earlier.
        names_now = {f["name"] for f in client.manifest_all(0)["files"]}
        check(
            "late_arw_supersedes_jpg",
            late_jpg not in names_now,
            repr(sorted(names_now)),
        )
        # The superseded .JPG still counts in queue_len; the progress fields
        # match what the manifest lists.
        files_now = client.manifest_all(0)["files"]
        st = client.status()
        check(
            "status_queue_ready_matches_manifest",
            st["queue_ready"] == len(files_now) and st["queue_len"] > st["queue_ready"],
            repr(st),
        )
        check(
            "status_bytes_pending_matches_manifest",
            st["bytes_pending"] == sum(f["size"] for f in files_now),
            repr(st),
        )

        # --- 15-photo mixed burst ---------------------------------------
        st = client.status()
        base = int(st["next_index"]) + 1
        burst = {}
        for i in range(15):
            idx = base + i
            mode = i % 3
            if mode == 0:
                burst[idx] = {"JPG": make_photo(card, idx, "JPG", 7000 + i)}
            elif mode == 1:
                burst[idx] = {"ARW": make_photo(card, idx, "ARW", 150000 + i * 1000)}
            else:
                burst[idx] = {
                    "JPG": make_photo(card, idx, "JPG", 6000 + i),
                    "ARW": make_photo(card, idx, "ARW", 170000 + i * 1000),
                }
        expected = {
            f"DSC0{idx:04d}.{'ARW' if 'ARW' in f else 'JPG'}"
            for idx, f in burst.items()
        }

        def burst_ready():
            got = {f["name"] for f in client.manifest_all(0)["files"]}
            return got if expected <= got else None

        got = wait_until(burst_ready, timeout=40) or set()
        if not (expected <= got):
            st2 = client.status()
            m2 = client.manifest_all(0)
            print("DEBUG status", st2)
            print("DEBUG manifest", [f["name"] for f in m2["files"]])
        check("burst_all_discovered", expected <= got, repr(sorted(expected - got)))
        check(
            "burst_no_jpg_duplicates",
            not any(
                f["name"].endswith(".JPG")
                for f in client.manifest_all(0)["files"]
                if f["name"].startswith("DSC0")
                and int(f["name"][4:8]) in burst
                and "ARW" in burst[int(f["name"][4:8])]
            ),
        )

        pending_before = [f["name"] for f in client.manifest_all(0)["files"]]
        synced = client.sync_once(ack=True, verbose=False)
        check("burst_sync_count", len(synced) == len(pending_before), str(len(synced)))
        ok_hashes = 0
        for idx, fmts in burst.items():
            ext = "ARW" if "ARW" in fmts else "JPG"
            name = f"DSC0{idx:04d}.{ext}"
            local = out / name
            check(f"burst_present_{name}", local.is_file())
            if local.is_file():
                check(
                    f"burst_sha_{name}",
                    hashlib.sha256(local.read_bytes()).hexdigest()
                    == hashlib.sha256(fmts[ext].read_bytes()).hexdigest(),
                )
                ok_hashes += 1
        check("burst_all_hashes", ok_hashes == len(expected))

        m = client.manifest_all(0)
        check("manifest_empty_after_ack", m["files"] == [], repr(m["files"]))
        st = client.status()
        check(
            "status_queue_drained",
            st["queue_len"] == 0 and st["ack"] == st["queue_head"],
        )
        # Worker scheduling fields (the host server is never real-time) and the stop counter.
        check(
            "status_worker_sched",
            all(
                isinstance(st.get(k), int)
                for k in (
                    "worker_policy",
                    "worker_policy_was",
                    "worker_prio_was",
                    "client_gone",
                )
            ),
            repr(st),
        )
        # Transfer timing: the streams above are counted, the socket buffer is read back.
        check(
            "status_transfer_timing",
            st["xfer_kib"] > 0
            and st["xfer_reads"] > 0
            and st["tcp_sndbuf"] > 0
            and all(
                isinstance(st[k], int)
                for k in (
                    "xfer_read_ms",
                    "xfer_crc_ms",
                    "xfer_send_ms",
                    "xfer_read_max_ms",
                    "xfer_skip_ms",
                    "xfer_precrc_ms",
                )
            ),
            repr(st),
        )

        # --- repeated scan adds nothing ---------------------------------
        time.sleep(2.0)
        m = client.manifest_all(0)
        check("repeat_scan_no_duplicates", m["files"] == [], repr(m["files"]))

        log.flush()
        run_range(server_exe)
        run_backfill(server_exe)
        run_per_file(server_exe)
        run_all_delivered(server_exe)
        run_legacy_state(server_exe)
        run_preview(server_exe)
        run_growing(server_exe)
        run_seq_continuity(server_exe)
        run_big_folder(server_exe, (), "full")
        run_big_folder(server_exe, ("--list-max", "1024"), "sorted")
        run_big_folder(
            server_exe, ("--list-max", "1024", "--list-shuffle", "7"), "shuffled"
        )
        run_cfg(server_exe)
        run_cfg_values(server_exe)
        run_clock(server_exe)
        run_catalog(server_exe)
        run_catalog_guards(server_exe)
        run_watcher(server_exe)
        run_adapter_shim()
        _write_receipt(tmp, port, proc, state)
        failures = [c for c in CHECKS if not c["pass"]]
        print(f"checks={len(CHECKS)} failures={len(failures)}")
        return 1 if failures else 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()


class HostServer:
    """One host server process; stop() is the mod's OFF, start() again is ON."""

    def __init__(self, exe: Path, card: Path, log_path: Path, *args: str) -> None:
        self.exe, self.card, self.args = exe, card, args
        self.log = open(log_path, "a", encoding="utf-8")
        self.proc: subprocess.Popen | None = None
        self.port = 0

    def start(self) -> None:
        self.port = free_port()
        self.proc = subprocess.Popen(
            [
                str(self.exe),
                "--root",
                str(self.card),
                "--port",
                str(self.port),
                "--duration",
                "120",
                *self.args,
            ],
            stdout=self.log,
            stderr=subprocess.STDOUT,
        )
        if not wait_until(lambda: _probe(self.port), timeout=10):
            raise AssertionError("host server did not start")

    def stop(self) -> None:
        if self.proc is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
            self.proc = None
        self.log.flush()

    def close(self) -> None:
        self.stop()
        self.log.close()

    def json(self, path: str) -> dict:
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request("GET", path)
        r = c.getresponse()
        body = r.read()
        c.close()
        return json.loads(body)

    def names(self) -> list[str]:
        return [f["name"] for f in self.json("/manifest?since=0")["files"]]

    def settled_manifest(self, timeout: float = 25.0) -> dict[str, int]:
        """Name -> seq once the first discovery sweep is over."""
        wait_until(
            lambda: int(self.json("/status")["discovering"]) == 0, timeout=timeout
        )
        return {f["name"]: f["seq_id"] for f in self.json("/manifest?since=0")["files"]}


def _ack_file(srv: HostServer, seq: int, path: Path) -> dict:
    status, body = _post_ack(
        srv.port, seq, {"size": path.stat().st_size, "crc32": crc32_file(path)}
    )
    if status != 200:
        raise AssertionError(f"ack {seq} -> HTTP {status} {body[:80]!r}")
    return json.loads(body)


def run_seq_continuity(server_exe: Path) -> None:
    """Seqs are not reused across OFF/ON: photos 1-4 are listed as seq 1-4,
    only seq 1 is acked, and after OFF/ON the photos still to send get seqs
    above 4. Reused, seq 2 could name another photo than the one a client
    saw under it before OFF."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-seq-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 5)}
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-seq.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
    )
    try:
        srv.start()
        run1 = srv.settled_manifest()
        _ack_file(srv, run1["DSC00001.JPG"], photos[1])
        srv.stop()  # OFF, seq 2-4 listed, not acked
        srv.start()  # ON
        run2 = srv.settled_manifest()
        check(
            "seq_off_on_same_photos",
            sorted(run2) == ["DSC00002.JPG", "DSC00003.JPG", "DSC00004.JPG"],
            repr(sorted(run2)),
        )
        check(
            "seq_off_on_not_reused",
            min(run2.values()) > max(run1.values()),
            f"{sorted(run1.values())} then {sorted(run2.values())}",
        )
    finally:
        srv.close()


def _sync_until(
    srv: HostServer, client: WifiSyncClient, want: int, timeout: float
) -> int:
    """Download and ack in order, pass after pass, until `want` photos are
    synced or `timeout` passes; returns how many were synced."""
    end = time.time() + timeout
    n = 0
    while time.time() < end:
        client.port = srv.port
        try:
            client.sync_once(verbose=False)
        except (OSError, WifiSyncError):
            time.sleep(0.2)
        n = sum(len(cam["files"]) for cam in client.state.get("cameras", {}).values())
        if n >= want:
            break
        time.sleep(0.2)
    return n


def run_watcher(server_exe: Path) -> None:
    """The card watcher scenarios (capture_hook=off), defined further down."""
    run_watcher_burst(server_exe)
    run_watcher_growing(server_exe)
    run_watcher_new_folder(server_exe)
    run_watcher_off_on(server_exe)
    run_watcher_suspend(server_exe)
    run_watcher_big_folder(server_exe)


def run_big_folder(server_exe: Path, list_args: tuple[str, ...], tag: str) -> None:
    """folder= mode, 3,000 photos in one folder, a client that downloads and
    acks in order. Every photo must be offered in the end, none skipped for
    the session, also across OFF/ON: with the whole folder listed, and with
    a listing that stops after 1,024 names (as the emulator's FindFirst/
    FindNext did: folder_files 1022), sorted or scrambled."""
    tmp = Path(tempfile.mkdtemp(prefix=f"wifisync-big-{tag}-"))
    card, state, out = tmp / "card", tmp / "state", tmp / "out"
    card.mkdir()
    state.mkdir()
    for i in range(1, 3001):
        (card / f"DSC0{i:04d}.JPG").write_bytes(
            bytes([i & 0xFF]) * 1200 + i.to_bytes(4, "little")
        )
    srv = HostServer(
        server_exe,
        card,
        OUT / f"server-big-{tag}.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
        *list_args,
    )
    try:
        srv.start()
        client = WifiSyncClient(
            "127.0.0.1", srv.port, out, tmp / "client.json", timeout=10.0
        )
        got = _sync_until(srv, client, 1500, 120.0)
        check(f"big_{tag}_first_half", got >= 1500, str(got))
        srv.stop()  # OFF
        srv.start()  # ON
        got = _sync_until(srv, client, 3000, 180.0)
        check(f"big_{tag}_every_photo_offered", got == 3000, f"{got} of 3000")
    finally:
        srv.close()


def run_backfill(server_exe: Path) -> None:
    """B17: in folder mode, an OFF/ON in the same camera session must queue the
    older photos the phone never acknowledged, and only those.

    Camera folder-mode values (--camera-cfg) and the mod's OFF/ON state file
    (--state-dir). The phone acknowledges seq 1-3 in order, then seq 8 while
    seq 4-7 are still pending: this is what the Android app does when its
    stored watermark is ahead of the camera's (camera_id is constant and seq
    restarts at 1 in every camera session), and what a newest-first client
    would do. Acks are per file: the watermark stays at 3. The phone then
    acknowledges seq 5 too (a normal ack). The OFF/ON must bring back 4, 6
    and 7, and not 1-3, 5 or 8."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-b17-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-backfill.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
    )
    try:
        srv.start()
        run1 = srv.settled_manifest()
        check(
            "b17_run1_queues_card",
            sorted(run1) == [f"DSC0{i:04d}.JPG" for i in range(1, 13)],
            repr(sorted(run1)),
        )
        for i in (1, 2, 3, 8):
            res = _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        check(
            "b17_late_ack_keeps_watermark",
            res["ack"] == run1["DSC00003.JPG"],
            repr(res),
        )
        # seq 5 is still pending (per-file acks do not pass it): a normal ack.
        res = _ack_file(srv, run1["DSC00005.JPG"], photos[5])
        check(
            "b17_older_seq_ack_recorded",
            res.get("duplicate") is None and res["ack"] == run1["DSC00003.JPG"],
            repr(res),
        )
        srv.stop()  # OFF
        photos[13] = make_photo(card, 13, "JPG", 3013)  # shot while OFF
        srv.start()  # ON
        run2 = srv.settled_manifest()
        names = {int(n[4:8]) for n in run2}
        check(
            "b17_unacked_requeued_after_off_on", {4, 6, 7} <= names, repr(sorted(names))
        )
        check("b17_acked_not_resent", not names & {1, 2, 3, 5, 8}, repr(sorted(names)))
        check("b17_rest_requeued", {9, 10, 11, 12, 13} <= names, repr(sorted(names)))
        check(
            "b17_seq_continues_after_watermark",
            min(run2.values()) > run1["DSC00008.JPG"],
            repr(sorted(run2.values())),
        )
        photos[14] = make_photo(card, 14, "JPG", 3014)  # shot after ON
        check(
            "b17_new_shot_after_on",
            bool(wait_until(lambda: "DSC00014.JPG" in srv.names(), timeout=15)),
        )
    finally:
        srv.close()


def _fetch_file(port: int, seq: int) -> tuple[int, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", f"/file/{seq}")
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body


def run_per_file(server_exe: Path) -> None:
    """Per-file acks over TCP with real files, as a priority-lane client
    would use them: the newest photo first, then holes filled, then an
    OFF/ON with holes still open."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-perfile-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-perfile.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
    )
    try:
        srv.start()
        run1 = srv.settled_manifest()
        seq = {int(n[4:8]): s for n, s in run1.items()}
        st = srv.json("/status")
        check(
            "pf_status_ack_mode",
            st.get("ack_mode") == "per_file"
            and st.get("acked_ahead") == 0
            and st.get("ring_free") == 1024 - 12,
            repr(st),
        )
        # The newest photo first: fetched, verified, acked; the watermark stays.
        code, body = _fetch_file(srv.port, seq[12])
        check(
            "pf_newest_file_bytes",
            code == 200 and body == photos[12].read_bytes(),
            str(code),
        )
        res = _ack_file(srv, seq[12], photos[12])
        check(
            "pf_newest_ack_keeps_watermark",
            res["ack"] == 0 and res.get("duplicate") is None,
            repr(res),
        )
        names = set(srv.names())
        check(
            "pf_acked_ahead_not_listed",
            "DSC00012.JPG" not in names
            and "DSC00001.JPG" in names
            and len(names) == 11,
            repr(sorted(names)),
        )
        check("pf_acked_ahead_file_404", _fetch_file(srv.port, seq[12])[0] == 404)
        res = _ack_file(srv, seq[12], photos[12])
        check(
            "pf_repeat_ack_duplicate",
            res.get("duplicate") is True and res["ack"] == 0,
            repr(res),
        )
        st = srv.json("/status")
        check(
            "pf_status_acked_ahead",
            st["acked_ahead"] == 1 and st["queue_len"] == 12 and st["ack"] == 0,
            repr(st),
        )
        # Holes: 10 and 5 acked; filling 1 moves the watermark to 1 only.
        for i in (10, 5, 1):
            res = _ack_file(srv, seq[i], photos[i])
        check("pf_fill_bottom_moves_to_next_hole", res["ack"] == seq[1], repr(res))
        srv.stop()  # OFF with holes 2-4, 6-9, 11
        srv.start()  # ON
        run2 = srv.settled_manifest()
        got = sorted(int(n[4:8]) for n in run2)
        check("pf_off_on_holes_requeued", got == [2, 3, 4, 6, 7, 8, 9, 11], repr(got))
        check(
            "pf_off_on_seq_after_acked",
            min(run2.values()) > seq[12],
            repr(sorted(run2.values())),
        )
        # An old client from here: in order, every ack moves the watermark.
        acks = []
        for name, s2 in sorted(run2.items(), key=lambda kv: kv[1]):
            acks.append(_ack_file(srv, s2, photos[int(name[4:8])])["ack"])
        check("pf_in_order_after_on", acks == sorted(run2.values()), repr(acks))
        st = srv.json("/status")
        check(
            "pf_drained",
            st["queue_len"] == 0 and st["acked_ahead"] == 0 and st["ring_free"] == 1024,
            repr(st),
        )
    finally:
        srv.close()


def _get_range(port: int, path: str, rng: str) -> tuple[int, dict, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", path, headers={"Range": rng})
    r = c.getresponse()
    body = r.read()
    headers = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, headers, body


def run_range(server_exe: Path) -> None:
    """Resume of a file whose CRC is not known yet, as on the camera (the mod
    runs no background CRC): the 206 says `X-CRC32: pending`, the CRC is in
    /manifest once the stream ends, and /ack checks it. Then the Range edges."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-range-"))
    card = tmp / "card"
    card.mkdir()
    arw = make_photo(card, 1, "ARW", 3 * 1024 * 1024 + 123)
    jpg = make_photo(card, 2, "JPG", 200_000)
    data = arw.read_bytes()
    srv = HostServer(server_exe, card, OUT / "server-range.log", "--no-crc-step")
    try:
        srv.start()
        files = srv.settled_manifest()
        seq = files["DSC00001.ARW"]
        check(
            "range_crc_unknown_at_start",
            [
                f["crc32"]
                for f in srv.json("/manifest?since=0")["files"]
                if f["seq_id"] == seq
            ]
            == [None],
        )
        status, headers, body = _get_range(srv.port, f"/file/{seq}", "bytes=65536-")
        check(
            "range_resume_206_pending",
            status == 206
            and headers.get("x-crc32") == "pending"
            and headers.get("content-range")
            == f"bytes 65536-{len(data) - 1}/{len(data)}",
            repr(headers),
        )
        check("range_resume_body", body == data[65536:])
        crc = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"
        listed = [
            f["crc32"]
            for f in srv.json("/manifest?since=0")["files"]
            if f["seq_id"] == seq
        ]
        check("range_resume_crc_in_manifest", listed == [crc], repr(listed))
        bad = _post_ack(
            srv.port, seq, {"size": len(data), "crc32": f"{int(crc, 16) ^ 1:08x}"}
        )
        check("range_resume_ack_checks_crc", bad[0] == 409, str(bad[0]))
        ok = _post_ack(srv.port, seq, {"size": len(data), "crc32": crc})
        check("range_resume_ack_ok", ok[0] == 200, str(ok[0]))
        # RFC 7233 edges, on the .JPG
        seq2 = files["DSC00002.JPG"]
        jdata = jpg.read_bytes()
        status, headers, body = _get_range(srv.port, f"/file/{seq2}", "bytes=100-50")
        check(
            "range_end_below_start_ignored",
            status == 200 and body == jdata and "content-range" not in headers,
            str(status),
        )
        status, headers, body = _get_range(
            srv.port, f"/file/{seq2}", "bytes=10-4294967295"
        )
        check(
            "range_end_max_is_rest",
            status == 206
            and body == jdata[10:]
            and headers.get("content-range")
            == f"bytes 10-{len(jdata) - 1}/{len(jdata)}",
            repr(headers),
        )
        status, headers, _ = _get_range(srv.port, f"/file/{seq2}", "bytes=4294967295-")
        check(
            "range_start_max_416",
            status == 416 and headers.get("content-range") == f"bytes */{len(jdata)}",
            str(status),
        )
    finally:
        srv.close()


def run_all_delivered(server_exe: Path) -> None:
    """Folder mode, every photo acknowledged in order, OFF/ON, then one new
    shot: the watch cursor must land after the last photo on the card, not back
    on first_index where the forward window only meets delivered photos."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-delivered-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-backfill.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
    )
    try:
        srv.start()
        run1 = srv.settled_manifest()
        for i in range(1, 13):
            _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        srv.stop()  # OFF
        srv.start()  # ON
        check(
            "all_delivered_nothing_queued",
            srv.settled_manifest(timeout=40) == {},
            repr(srv.names()),
        )
        make_photo(card, 13, "JPG", 3013)
        got = wait_until(lambda: srv.names() or None, timeout=15)
        check("all_delivered_new_shot_found", got == ["DSC00013.JPG"], repr(got))
    finally:
        srv.close()


def run_legacy_state(server_exe: Path) -> None:
    """ON with the state an older build leaves in /tmp_bt (state.txt, no
    delivered.bin), then with a torn delivered.bin: the old acked_index floor
    applies, nothing acknowledged is sent twice, and new shots are found."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-legacy-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-backfill.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
    )
    try:
        srv.start()
        run1 = srv.settled_manifest()
        for i in (1, 2, 3, 8):
            _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        srv.stop()
        record = (state / "delivered.bin").read_bytes()
        (state / "delivered.bin").unlink()  # as left by the upstream build
        srv.start()
        names = sorted(int(n[4:8]) for n in srv.settled_manifest())
        check("legacy_state_old_floor", names == [9, 10, 11, 12], repr(names))
        make_photo(card, 13, "JPG", 3013)
        check(
            "legacy_state_new_shot",
            bool(wait_until(lambda: "DSC00013.JPG" in srv.names(), timeout=15)),
        )
        srv.stop()
        (state / "delivered.bin").write_bytes(record[:100])  # torn write
        srv.start()
        names = sorted(int(n[4:8]) for n in srv.settled_manifest())
        check(
            "torn_record_old_floor",
            names and min(names) > 8 and not set(names) & {1, 2, 3, 8},
            repr(names),
        )
    finally:
        srv.close()


def fake_jpeg(length: int) -> bytes:
    return (
        b"\xff\xd8" + bytes((i * 7 + 1) & 0xFF for i in range(length - 4)) + b"\xff\xd9"
    )


def _write_ifd(
    data: bytearray, off: int, pair: tuple[int, int] | None, nxt: int
) -> None:
    entries = [(0x0100, 3, 1, 1616)]
    if pair:
        entries += [(0x0201, 4, 1, pair[0]), (0x0202, 4, 1, pair[1])]
    struct.pack_into("<H", data, off, len(entries))
    for i, (tag, typ, cnt, val) in enumerate(entries):
        struct.pack_into("<HHII", data, off + 2 + 12 * i, tag, typ, cnt, val)
    struct.pack_into("<I", data, off + 2 + 12 * len(entries), nxt)


def make_arw(
    card: Path,
    index: int,
    size: int,
    ifds: list[tuple[int, tuple[int, int] | None, int]],
    jpegs: list[tuple[int, int]],
    truncate: int | None = None,
    header: bytes = b"II*\x00",
) -> Path:
    """Synthetic ARW-like TIFF: `ifds` is [(offset, (jpeg_off, jpeg_len) | None, next)],
    IFD0 first; `jpegs` are fake JPEG bodies [(offset, length)] written into the file."""
    data = bytearray((i * 13 + 5) & 0xFF for i in range(size))
    data[0:8] = header + struct.pack("<I", ifds[0][0])
    for off, pair, nxt in ifds:
        _write_ifd(data, off, pair, nxt)
    for off, length in jpegs:
        data[off : off + length] = fake_jpeg(length)
    path = card / f"DSC0{index:04d}.ARW"
    path.write_bytes(bytes(data[:truncate] if truncate else data))
    return path


def _start_with_cfg(server_exe: Path, card: Path, cfg: Path, log) -> subprocess.Popen:
    port = free_port()
    proc = subprocess.Popen(
        [
            str(server_exe),
            "--root",
            str(card),
            "--port",
            str(port),
            "--duration",
            "30",
            "--cfg",
            str(cfg),
        ],
        stdout=log,
        stderr=subprocess.STDOUT,
    )
    proc.port = port  # type: ignore[attr-defined]
    return proc


CFG_CASES = {
    # name: (file bytes, expected folder flag, expected "key=value" pieces of --print-cfg)
    "starts_with_comment": (b"# WiFiSync\nchannel=40\n", 0, ["channel=40"]),
    "indented_comment": (b"   # indented\n\t# tab\nwidth=40\n", 0, ["width=40"]),
    "blank_line": (b"ssid=Cam-5G\n\nidle_sec=90\n", 0, ["ssid=Cam-5G", "idle_sec=90"]),
    "line_without_equals": (b"not a key\nchannel=44\n", 0, ["channel=44"]),
    "crlf": (
        b"# c\r\n\r\nfolder=100MSDCF\r\nwidth=20\r\n",
        1,
        ["dcim_dir=A:/DCIM/100MSDCF", "width=20"],
    ),
    "last_line_unterminated": (b"# c\nchannel=48", 0, ["channel=48"]),
    "only_comments": (b"# a\n# b\n", 0, ["ssid=A6400-5G-SYNC", "channel=36"]),
    "empty": (b"", 0, ["ssid=A6400-5G-SYNC"]),
    "capture_hook_off": (b"# watcher\r\ncapture_hook=off\r\n", 0, ["capture_hook=off"]),
    "capture_hook_bad": (b"capture_hook=maybe\n", 0, ["capture_hook=on"]),
    # allow_untested: only "1" or "0" alone on its line; a comment or garbage
    # leaves the default (0: a dry run on a body and build not listed).
    "allow_untested_on": (
        b"# untested body\r\n\r\nallow_untested=1\r\n",
        0,
        ["allow_untested=1"],
    ),
    "allow_untested_commented": (
        b"# allow_untested=1\n#allow_untested=1\nchannel=40\n",
        0,
        ["allow_untested=0", "channel=40"],
    ),
    # resolver: shadow (default) or decide; anything else leaves shadow.
    "resolver_decide": (b"# universal\r\nresolver=decide\r\n", 0, ["resolver=decide"]),
    "pin_read_off": (b"pin_read=off\r\n", 0, ["pin_read=off"]),
    "pin_read_garbage": (b"pin_read=never\n", 0, ["pin_read=on"]),
    # clock_set: on/off/1/0 (default off); clock_mode: 1 or 2 (default 1).
    "clock_set_on": (
        b"clock_set=on\r\nclock_mode=2\r\n",
        0,
        ["clock_set=on", "clock_mode=2"],
    ),
    "clock_garbage": (
        b"clock_set=yes\nclock_mode=3\n",
        0,
        ["clock_set=off", "clock_mode=1"],
    ),
    "resolver_garbage": (
        b"resolver=yes\nresolver= decide\nresolver=decide # on\n",
        0,
        ["resolver=shadow"],
    ),
    "allow_untested_garbage": (
        b"allow_untested=yes\nallow_untested= 1\nallow_untested=1 # on\n"
        b"allow_untested=2\nALLOW_UNTESTED=1\nallow_untested =1\n",
        0,
        ["allow_untested=0"],
    ),
}


def _print_cfg(server_exe: Path, cfg: Path) -> str:
    """Parse `cfg` with the server's --print-cfg; '' when it does not return in 5 s."""
    try:
        r = subprocess.run(
            [
                str(server_exe),
                "--root",
                str(cfg.parent),
                "--cfg",
                str(cfg),
                "--print-cfg",
            ],
            capture_output=True,
            text=True,
            timeout=5,
        )
    except subprocess.TimeoutExpired:
        return ""
    return r.stdout.strip()


def run_cfg_values(server_exe: Path) -> None:
    """Every line shape a wifisync.cfg can hold parses and returns, and the
    shipped example yields its values, folder= included (it sits past byte
    767, where the mod used to stop reading)."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-cfgv-"))
    for name, (data, folder, pieces) in CFG_CASES.items():
        f = tmp / f"{name}.cfg"
        f.write_bytes(data)
        out = _print_cfg(server_exe, f)
        check(
            f"cfg_case_{name}",
            out.startswith(f"folder={folder} ")
            and all(piece in out + " " for piece in pieces),
            repr(out),
        )
    # The mod reads WS_CFG_MAX - 1 bytes of the card's file: the shipped one must fit whole,
    # with room for an owner's own lines.
    shipped = (MOD / "wifisync.cfg").stat().st_size
    check(
        "cfg_shipped_fits_what_the_mod_reads", shipped <= 2047 - 256, f"{shipped} bytes"
    )
    out = _print_cfg(server_exe, MOD / "wifisync.cfg")
    for piece in (
        "folder=1 ",
        "dcim_dir=A:/DCIM/100MSDCF ",
        "ssid=A6400-5G-SYNC ",
        "psk=change-this-passphrase ",
        "channel=36 ",
        "width=80 ",
        "idle_sec=45 ",
        "standby=0 ",
        "min_jpg=1024 ",
        "min_arw=100000 ",
        "capture_hook=on ",
        "allow_untested=0 ",
        "resolver=shadow ",
        "pin_read=on ",
        "ble_prov=0 ",
    ):
        check(
            f"cfg_shipped_{piece.strip().split('=')[0]}", piece in out + " ", repr(out)
        )


def run_cfg(server_exe: Path) -> None:
    """The shipped wifisync.cfg (comments, blank lines) and a hostile one are
    parsed and the server starts. Before the fix, parse_cfg() never returned
    on the first comment or blank line: on the camera that loop ran inside
    ws_on() on the menu thread and froze the whole system."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-cfg-"))
    card = tmp / "card"
    card.mkdir()
    hostile = tmp / "hostile.cfg"
    hostile.write_bytes(
        b"# comment\r\n\r\n   \nnot a key\n\t\ncamera_id=a6400abc\r\n"
        b"folder=100MSDCF\n" + b"#" * 900
    )
    own = tmp / "own.cfg"
    own.write_bytes(b"psk=a-passphrase-of-our-own\n")
    short = tmp / "short.cfg"
    short.write_bytes(b"psk=short\n")
    # The sample passphrase, and a psk under 8 characters (it becomes the
    # built-in default), are public: flagged. The hostile file sets no psk, so
    # the host keeps its own test passphrase.
    weak = {"shipped": 1, "hostile": 0, "own_psk": 0, "short_psk": 1}
    with open(OUT / "server-cfg.log", "w", encoding="utf-8") as log:
        for name, cfg in (
            ("shipped", MOD / "wifisync.cfg"),
            ("hostile", hostile),
            ("own_psk", own),
            ("short_psk", short),
        ):
            proc = _start_with_cfg(server_exe, card, cfg, log)
            try:
                ok = wait_until(lambda: _probe(proc.port), timeout=10)
                check(f"cfg_{name}_parsed_server_up", bool(ok))
                st = json.loads(_get(proc.port, "/status")[2])
                if name == "hostile":
                    check(
                        "cfg_hostile_key_after_junk_applied",
                        st["camera_id"] == "a6400abc",
                        repr(st),
                    )
                check(
                    f"cfg_{name}_weak_passphrase",
                    st.get("weak_passphrase") == weak[name],
                    repr(st.get("weak_passphrase")),
                )
            finally:
                proc.terminate()
                proc.wait(timeout=5)


def _post_raw(port: int, path: str, raw: bytes) -> tuple[int, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request(
        "POST",
        path,
        body=raw,
        headers={"Content-Type": "application/json", "Content-Length": str(len(raw))},
    )
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body


def run_clock(server_exe: Path) -> None:
    """/status camera clock keys and POST /clock, over the host's fake clock
    (--fake-clock) or none: 200, 400 (clock_body, clock_refused), 403, 405,
    501, 502. The real clock unit is covered by test_camclk_host.c and the
    adapter shim."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-clock-"))
    card = tmp / "card"
    card.mkdir()
    on = tmp / "on.cfg"
    on.write_bytes(b"clock_set=on\n")
    off = tmp / "off.cfg"
    off.write_bytes(b"# clock_set left at its default\n")
    good = json.dumps(
        {"time": "2027-01-02T03:04:05", "tz_min": 60, "dst_min": 0}
    ).encode()

    def start(cfg: Path, fake: str | None, log) -> subprocess.Popen:
        port = free_port()
        args = [
            str(server_exe),
            "--root",
            str(card),
            "--port",
            str(port),
            "--duration",
            "30",
            "--cfg",
            str(cfg),
        ]
        if fake:
            args += ["--fake-clock", fake]
        proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        proc.port = port  # type: ignore[attr-defined]
        if not wait_until(lambda: _probe(port), timeout=10):
            proc.terminate()
            proc.wait(timeout=5)
            raise AssertionError(f"clock server ({cfg.name}, {fake}) did not start")
        return proc

    def stop(proc: subprocess.Popen) -> None:
        proc.terminate()
        proc.wait(timeout=5)

    with open(OUT / "server-clock.log", "w", encoding="utf-8") as log:
        # No clock on the platform: null keys, 403 with the flag off, 501 with it on.
        proc = start(off, None, log)
        try:
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_status_without_clock",
                st.get("camera_time", 0) is None
                and st.get("camera_tz_min", 0) is None
                and st.get("camera_dst_min", 0) is None
                and st.get("clock_set") is False,
                repr(st),
            )
            code, body = _post_raw(proc.port, "/clock", good)
            check(
                "clock_post_flag_off_403",
                code == 403 and json.loads(body) == {"error": "clock_set_off"},
                f"{code} {body!r}",
            )
            code, _, body = _get(proc.port, "/clock")
            check(
                "clock_get_method_405",
                code == 405 and json.loads(body) == {"error": "method"},
                f"{code} {body!r}",
            )
        finally:
            stop(proc)
        proc = start(on, None, log)
        try:
            code, body = _post_raw(proc.port, "/clock", good)
            check(
                "clock_post_unsupported_501",
                code == 501 and json.loads(body) == {"error": "clock_unsupported"},
                f"{code} {body!r}",
            )
        finally:
            stop(proc)

        # The fake clock with the flag off: /status reads it, a set is still 403.
        proc = start(off, "ok", log)
        try:
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_status_with_clock",
                st.get("camera_time") == "2026-12-14T15:29:00"
                and st.get("camera_tz_min") == -420
                and st.get("camera_dst_min") == 0
                and st.get("clock_set") is False,
                repr(st),
            )
            code, body = _post_raw(proc.port, "/clock", good)
            check("clock_post_flag_off_with_clock_403", code == 403, f"{code} {body!r}")
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_403_left_clock_alone",
                st.get("camera_time") == "2026-12-14T15:29:00",
                repr(st),
            )
        finally:
            stop(proc)

        # Flag on, the fake clock: 200 with the read-back, then bad bodies.
        proc = start(on, "ok", log)
        try:
            code, body = _post_raw(proc.port, "/clock", good)
            check(
                "clock_post_200_read_back",
                code == 200
                and json.loads(body)
                == {
                    "camera_time": "2027-01-02T03:04:05",
                    "camera_tz_min": 60,
                    "camera_dst_min": 0,
                },
                f"{code} {body!r}",
            )
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_status_after_set",
                st.get("camera_time") == "2027-01-02T03:04:05"
                and st.get("camera_tz_min") == 60
                and st.get("clock_set") is True,
                repr(st),
            )
            bad = {
                "not_json": b"time=now",
                "no_time": json.dumps({"tz_min": 0, "dst_min": 0}).encode(),
                "no_tz": json.dumps(
                    {"time": "2027-01-02T03:04:05", "dst_min": 0}
                ).encode(),
                "feb_30": json.dumps(
                    {"time": "2027-02-30T03:04:05", "tz_min": 0, "dst_min": 0}
                ).encode(),
                "year_1999": json.dumps(
                    {"time": "1999-12-31T23:59:59", "tz_min": 0, "dst_min": 0}
                ).encode(),
                # udate resets a local year above 2037 to its default date.
                "year_2038": json.dumps(
                    {"time": "2038-01-01T00:00:00", "tz_min": 0, "dst_min": 0}
                ).encode(),
                "hour_24": json.dumps(
                    {"time": "2027-01-02T24:00:00", "tz_min": 0, "dst_min": 0}
                ).encode(),
                "tz_out": json.dumps(
                    {"time": "2027-01-02T03:04:05", "tz_min": 1441, "dst_min": 0}
                ).encode(),
                "short_time": json.dumps(
                    {"time": "2027-01-02T03:04", "tz_min": 0, "dst_min": 0}
                ).encode(),
            }
            for name, raw in bad.items():
                code, body = _post_raw(proc.port, "/clock", raw)
                check(
                    f"clock_body_{name}_400",
                    code == 400 and json.loads(body) == {"error": "clock_body"},
                    f"{code} {body!r}",
                )
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_400_left_clock_alone",
                st.get("camera_time") == "2027-01-02T03:04:05",
                repr(st),
            )
        finally:
            stop(proc)

        # The clock unit refuses: 400 clock_refused. The camera fails: 502 with its result word.
        proc = start(on, "refuse", log)
        try:
            code, body = _post_raw(proc.port, "/clock", good)
            check(
                "clock_refused_400",
                code == 400 and json.loads(body) == {"error": "clock_refused"},
                f"{code} {body!r}",
            )
        finally:
            stop(proc)
        proc = start(on, "fail", log)
        try:
            code, body = _post_raw(proc.port, "/clock", good)
            check(
                "clock_set_failed_502",
                code == 502
                and json.loads(body) == {"error": "set_failed", "result": -3},
                f"{code} {body!r}",
            )
            st = json.loads(_get(proc.port, "/status")[2])
            check(
                "clock_502_left_clock_alone",
                st.get("camera_time") == "2026-12-14T15:29:00",
                repr(st),
            )
        finally:
            stop(proc)

    # The log: /status logs the clock read once per ON, a failed read every
    # time, POST /clock's read-back on every call. Each server writes its own
    # file (host_log: "wifisync: <msg> <value>"), so the counts are exact.
    def log_lines(path: Path, msg: str, value: int | None = None) -> int:
        lines = path.read_text(encoding="utf-8").splitlines()
        if value is not None:
            return lines.count(f"wifisync: {msg} {value}")
        return sum(1 for line in lines if line.startswith(f"wifisync: {msg} "))

    quiet_log = OUT / "server-clock-log-ok.log"
    with open(quiet_log, "w", encoding="utf-8") as log:
        proc = start(on, "ok", log)
        try:
            for _ in range(5):
                _get(proc.port, "/status")
            posts = [_post_raw(proc.port, "/clock", good)[0] for _ in range(2)]
        finally:
            stop(proc)
    polls = log_lines(quiet_log, "req status")
    starts = log_lines(quiet_log, "clock_get_start")
    check(
        "clock_log_status_polls_add_no_lines",
        polls >= 6
        and starts == 1 + posts.count(200)
        and posts == [200, 200]
        and log_lines(quiet_log, "clock_get_fail") == 0,
        f"req status {polls}, clock_get_start {starts}, posts {posts}",
    )
    fail_log = OUT / "server-clock-log-readfail.log"
    with open(fail_log, "w", encoding="utf-8") as log:
        proc = start(off, "readfail", log)
        try:
            sts = [json.loads(_get(proc.port, "/status")[2]) for _ in range(3)]
        finally:
            stop(proc)
    polls = log_lines(fail_log, "req status")
    fails = log_lines(fail_log, "clock_get_fail", 6)
    check(
        "clock_log_failed_read_logs_every_time",
        polls >= 4
        and fails == polls
        and all(st.get("camera_time", 0) is None for st in sts),
        f"req status {polls}, clock_get_fail 6 {fails}, {sts[-1]!r}",
    )


def run_growing(server_exe: Path) -> None:
    """A photo fetched while the camera is still writing it: the copy the
    client checked is complete for the size it was served, so its size and
    CRC agree, but the file has grown since. The ack must be refused and the
    next /file must send the whole photo."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-grow-"))
    card = tmp / "card"
    card.mkdir()
    photo = make_photo(card, 1, "JPG", 6000)
    port = free_port()
    with open(OUT / "server-grow.log", "w", encoding="utf-8") as log:
        proc = subprocess.Popen(
            [
                str(server_exe),
                "--root",
                str(card),
                "--port",
                str(port),
                "--duration",
                "30",
            ],
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        try:
            check("grow_server_up", bool(wait_until(lambda: _probe(port), timeout=10)))
            check(
                "grow_queued",
                bool(
                    wait_until(
                        lambda: json.loads(_get(port, "/manifest?since=0")[2]).get(
                            "files"
                        ),
                        timeout=10,
                    )
                ),
            )
            status, _, first = _get(port, "/file/1")
            check(
                "grow_first_copy",
                status == 200 and first == photo.read_bytes(),
                str(status),
            )
            with open(photo, "ab") as fh:  # the camera is still writing
                fh.write(bytes((i * 7) & 0xFF for i in range(4000)))
            code, body = _post_ack(
                port,
                1,
                {
                    "size": len(first),
                    "crc32": format(zlib.crc32(first) & 0xFFFFFFFF, "08x"),
                },
            )
            check("grow_ack_of_short_copy_409", code == 409, f"{code} {body!r}")
            status, _, full = _get(port, "/file/1")
            check(
                "grow_refetch_whole_photo",
                status == 200 and full == photo.read_bytes(),
                f"{status} {len(full)}",
            )
            code, body = _post_ack(
                port,
                1,
                {
                    "size": len(full),
                    "crc32": format(zlib.crc32(full) & 0xFFFFFFFF, "08x"),
                },
            )
            check("grow_ack_of_whole_photo", code == 200, f"{code} {body!r}")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


# --- card watcher (capture_hook=off) ------------------------------------------
#
# Without the capture hook the scan alone finds new photos, and a file is
# offered only once its size has settled. The host server runs the camera's
# cadence here (--scan-ms 1000: one scan a second). The writer below writes
# each file in chunks with pauses, as the camera does, and the poller lists
# /manifest every 0.1 s: a size it ever saw that is not the file's final size
# is a file offered while it was still being written.


def _photo_bytes(index: int, ext: str, size: int, salt: int = 0) -> bytes:
    return bytes(((index * 131 + i * 31 + 7 + salt) & 0xFF) for i in range(size))


def _write_slowly(path: Path, data: bytes, chunks: int, pause: float) -> None:
    """Write `data` in `chunks` pieces with `pause` s between them (a file being written)."""
    step = (len(data) + chunks - 1) // chunks
    with open(path, "wb") as fh:
        for k in range(chunks):
            fh.write(data[k * step : (k + 1) * step])
            fh.flush()
            if k + 1 < chunks:
                time.sleep(pause)


class _Poller(threading.Thread):
    """Lists /manifest every 0.1 s and keeps every (name, size) it saw."""

    def __init__(self, port: int) -> None:
        super().__init__(daemon=True)
        self.port, self.seen, self.stop_flag = port, {}, threading.Event()

    def run(self) -> None:
        while not self.stop_flag.is_set():
            try:
                for f in json.loads(_get(self.port, "/manifest?since=0")[2]).get(
                    "files", []
                ):
                    self.seen.setdefault(f["name"], set()).add(f["size"])
            except (OSError, ValueError):
                pass
            time.sleep(0.1)

    def stop(self) -> dict[str, set]:
        self.stop_flag.set()
        self.join(timeout=5)
        return self.seen


def _phone(
    srv: HostServer,
    client: WifiSyncClient,
    acked: dict[str, int],
    offered_again: list[str],
) -> None:
    """One pass of a phone: fetch and acknowledge every file listed, in order.
    A name listed again after its own ack (and its photo unchanged) is a photo
    sent twice."""
    client.port = srv.port
    for f in client.manifest_all(0)["files"]:
        if f["name"] in acked:
            offered_again.append(f["name"])
            continue
        info = client.download(f["seq_id"], client.out_dir / f["name"])
        client.ack(f["seq_id"], info["size"], info["crc32"])
        acked[f["name"]] = info["size"]


def _watch_cfg(tmp: Path) -> Path:
    cfg = tmp / "watcher.cfg"
    cfg.write_bytes(b"# the card watcher\ncapture_hook=off\n")
    return cfg


def run_watcher_burst(server_exe: Path) -> None:
    """20 shots while the phone is connected: JPG only, ARW only, and RAW+JPG
    with the .JPG first and the .ARW written after it (at once, or 1.2 s
    later). Each file is written in four chunks over about 0.3 s. No file is
    ever listed at a size other than its final one, no .JPG of a RAW+JPG
    shot is ever listed, and the phone ends with each shot once, bit-identical."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-burst-"))
    card, out = tmp / "card", tmp / "out"
    card.mkdir()
    for i in (1, 2):
        make_photo(card, i, "JPG", 4000 + i)
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-watch-burst.log",
        "--camera-cfg",
        "--scan-ms",
        "1000",
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    try:
        srv.start()
        st = srv.json("/status")
        check(
            "watch_status_mode",
            st.get("capture_mode") == "watcher"
            and st.get("capture_reason") == "capture_hook=off",
            repr({k: st.get(k) for k in ("capture_mode", "capture_reason")}),
        )
        log = _get(srv.port, "/log")[2].decode()
        check("watch_log_line_at_on", " card_watcher 1\n" in log, log[-400:])
        srv.settled_manifest()
        poller = _Poller(srv.port)
        poller.start()
        final: dict[str, bytes] = {}
        raw_stems = set()
        for k in range(20):
            idx = 3 + k
            mode = k % 4  # 0 JPG, 1 ARW, 2 RAW+JPG, 3 RAW+JPG late ARW
            if mode in (0, 2, 3):
                data = _photo_bytes(idx, "JPG", 6000 + k)
                _write_slowly(card / f"DSC0{idx:04d}.JPG", data, 4, 0.1)
                if mode == 0:
                    final[f"DSC0{idx:04d}.JPG"] = data
            if mode == 3:
                time.sleep(1.2)  # more than a scan between the two files
            if mode in (1, 2, 3):
                data = _photo_bytes(idx, "ARW", 150000 + k * 1000)
                _write_slowly(card / f"DSC0{idx:04d}.ARW", data, 4, 0.1)
                final[f"DSC0{idx:04d}.ARW"] = data
                if mode != 1:
                    raw_stems.add(idx)
        got = wait_until(lambda: set(final) <= set(srv.names()) or None, timeout=20)
        time.sleep(0.5)
        seen = poller.stop()
        check(
            "watch_burst_all_offered",
            bool(got),
            repr(sorted(set(final) - set(srv.names()))),
        )
        partial = {
            n: sorted(s) for n, s in seen.items() if n in final and s != {len(final[n])}
        }
        check("watch_burst_never_listed_partial", not partial, repr(partial))
        jpgs = sorted(
            n for n in seen if n.endswith(".JPG") and int(n[4:8]) in raw_stems
        )
        check("watch_burst_no_jpg_of_raw_jpg", not jpgs, repr(jpgs))
        client = WifiSyncClient(
            "127.0.0.1", srv.port, out, tmp / "client.json", timeout=10.0
        )
        acked: dict[str, int] = {}
        again: list[str] = []
        _phone(srv, client, acked, again)
        same = all((out / n).read_bytes() == d for n, d in final.items())
        check(
            "watch_burst_each_once_identical",
            same and not again and set(final) <= set(acked),
            repr((again, sorted(set(final) - set(acked)))),
        )
    finally:
        srv.close()


def run_watcher_growing(server_exe: Path) -> None:
    """A .JPG written over 3 s (ten chunks): not listed until whole, then
    listed once with its final size, about 2 to 3.5 s after its last byte."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-grow-"))
    card = tmp / "card"
    card.mkdir()
    make_photo(card, 1, "JPG", 5000)
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-watch-grow.log",
        "--camera-cfg",
        "--scan-ms",
        "1000",
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    try:
        srv.start()
        srv.settled_manifest()
        poller = _Poller(srv.port)
        poller.start()
        data = _photo_bytes(2, "JPG", 50000)
        _write_slowly(card / "DSC00002.JPG", data, 10, 0.33)
        done = time.time()
        listed = wait_until(lambda: "DSC00002.JPG" in srv.names() or None, timeout=10)
        took = time.time() - done
        time.sleep(0.5)  # the poller lists it too
        seen = poller.stop()
        check(
            "watch_growing_listed_whole",
            bool(listed) and seen.get("DSC00002.JPG") == {len(data)},
            repr(seen.get("DSC00002.JPG")),
        )
        check("watch_growing_latency", 1.5 <= took <= 4.0, f"{took:.2f} s")
    finally:
        srv.close()


def run_watcher_new_folder(server_exe: Path) -> None:
    """No folder= (the default mode), a DCIM tree: 100MSDCF holds 5 photos at
    ON (not sent: only newer photos are). Two shots there are sent; the phone
    fetches them. The camera then opens 101MSDCF and goes on numbering there:
    the card watcher follows it at its next folder check and sends those."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-folder-"))
    dcim, out, state = tmp / "DCIM", tmp / "out", tmp / "state"
    (dcim / "100MSDCF").mkdir(parents=True)
    state.mkdir()
    for i in range(1, 6):
        make_photo(dcim / "100MSDCF", i, "JPG", 3000 + i)
    srv = HostServer(
        server_exe,
        dcim,
        OUT / "server-watch-folder.log",
        "--dcim",
        str(dcim),
        "--scan-ms",
        "1000",
        "--watch-every",
        "3000",
        "--state-dir",
        str(state),
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    try:
        srv.start()
        client = WifiSyncClient(
            "127.0.0.1", srv.port, out, tmp / "client.json", timeout=10.0
        )
        acked: dict[str, int] = {}
        again: list[str] = []
        old = {i: _photo_bytes(i, "JPG", 7000 + i) for i in (6, 7)}
        for i, d in old.items():
            _write_slowly(dcim / "100MSDCF" / f"DSC0{i:04d}.JPG", d, 3, 0.1)
        check(
            "watch_folder_old_folder_sent",
            bool(
                wait_until(
                    lambda: (
                        {"DSC00006.JPG", "DSC00007.JPG"} <= set(srv.names()) or None
                    ),
                    timeout=15,
                )
            ),
            repr(srv.names()),
        )
        _phone(srv, client, acked, again)
        (dcim / "101MSDCF").mkdir()
        new = {i: _photo_bytes(i, "JPG", 8000 + i, salt=1) for i in (8, 9)}
        for i, d in new.items():
            _write_slowly(dcim / "101MSDCF" / f"DSC0{i:04d}.JPG", d, 3, 0.1)
        check(
            "watch_folder_new_folder_followed",
            bool(
                wait_until(
                    lambda: (
                        {"DSC00008.JPG", "DSC00009.JPG"} <= set(srv.names()) or None
                    ),
                    timeout=20,
                )
            ),
            repr(srv.names()),
        )
        st = srv.json("/status")
        check(
            "watch_folder_status",
            st.get("dcim_dir") == "A:/DCIM/101MSDCF" and st.get("folder_switches") == 1,
            repr({k: st.get(k) for k in ("dcim_dir", "folder_switches")}),
        )
        _phone(srv, client, acked, again)
        check(
            "watch_folder_files_from_their_folder",
            all(
                (out / f"DSC0{i:04d}.JPG").read_bytes() == d
                for i, d in {**old, **new}.items()
            )
            and not again
            and not {f"DSC0{i:04d}.JPG" for i in range(1, 6)} & set(acked),
            repr((again, sorted(acked))),
        )
    finally:
        srv.close()


def run_watcher_off_on(server_exe: Path) -> None:
    """folder= mode: a 10-shot burst (each file written over 0.3 s) with OFF
    and ON in the middle of it. Every shot reaches the phone once; none is
    listed again after its own ack."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-offon-"))
    card, out, state = tmp / "card", tmp / "out", tmp / "state"
    card.mkdir()
    state.mkdir()
    for i in (1, 2, 3):
        make_photo(card, i, "JPG", 3000 + i)
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-watch-offon.log",
        "--camera-cfg",
        "--scan-ms",
        "1000",
        "--state-dir",
        str(state),
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    client = WifiSyncClient("127.0.0.1", 0, out, tmp / "client.json", timeout=10.0)
    acked: dict[str, int] = {}
    again: list[str] = []
    final = {
        f"DSC0{i:04d}.JPG": (card / f"DSC0{i:04d}.JPG").read_bytes() for i in (1, 2, 3)
    }

    def shoot() -> None:
        for i in range(4, 14):
            data = _photo_bytes(i, "JPG", 6000 + i)
            _write_slowly(card / f"DSC0{i:04d}.JPG", data, 3, 0.1)
            final[f"DSC0{i:04d}.JPG"] = data
            time.sleep(0.3)

    try:
        srv.start()
        srv.settled_manifest()
        _phone(srv, client, acked, again)
        writer = threading.Thread(target=shoot)
        writer.start()
        time.sleep(2.0)
        _phone(srv, client, acked, again)
        srv.stop()  # OFF, shots still being written
        time.sleep(1.0)
        srv.start()  # ON
        writer.join(timeout=30)
        end = time.time() + 30
        while time.time() < end and set(final) - set(acked):
            try:
                _phone(srv, client, acked, again)
            except (OSError, WifiSyncError):
                pass
            time.sleep(0.5)
        time.sleep(3.0)
        _phone(srv, client, acked, again)  # nothing more may come
        check(
            "watch_off_on_every_shot_once",
            set(final) == set(acked)
            and not again
            and all((out / n).read_bytes() == d for n, d in final.items()),
            repr((sorted(set(final) - set(acked)), again)),
        )
    finally:
        srv.close()


def run_watcher_suspend(server_exe: Path) -> None:
    """A camera suspend (SIGUSR1 .. SIGUSR2 to the host server, whose
    maintenance then does nothing and whose requests stop, as the mod's do
    while should_stop) right after a shot was first seen: not queued while
    the camera sleeps, queued once after the wake."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-susp-"))
    card = tmp / "card"
    card.mkdir()
    make_photo(card, 1, "JPG", 5000)
    log_path = OUT / "server-watch-susp.log"
    log_path.unlink(missing_ok=True)
    srv = HostServer(
        server_exe,
        card,
        log_path,
        "--camera-cfg",
        "--scan-ms",
        "1000",
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    try:
        srv.start()
        srv.settled_manifest()
        make_photo(card, 2, "ARW", 200000)
        seen = wait_until(
            lambda: srv.json("/status").get("settling") == 1, timeout=3, interval=0.05
        )
        srv.proc.send_signal(signal.SIGUSR1)  # within the second before the next scan
        time.sleep(4.0)
        srv.proc.send_signal(signal.SIGUSR2)
        woke = wait_until(lambda: "DSC00002.ARW" in srv.names() or None, timeout=10)
        srv.stop()
        lines = [ln.strip() for ln in log_path.read_text().splitlines()]
        asleep, after = (
            lines.index("wifisync: host_suspend 1"),
            lines.index("wifisync: host_suspend 0"),
        )
        queued = [i for i, ln in enumerate(lines) if ln == "wifisync: queued 2"]
        check("watch_suspend_seen_before_sleep", bool(seen))
        check(
            "watch_suspend_not_queued_asleep",
            queued and all(i > after for i in queued) and asleep < after,
            repr((asleep, after, queued)),
        )
        check(
            "watch_suspend_queued_once_after_wake",
            bool(woke) and len(queued) == 1,
            repr(queued),
        )
    finally:
        srv.close()


def run_watcher_big_folder(server_exe: Path) -> None:
    """The big-folder case with the card watcher: 3,000 photos listed through a
    1,024-entry listing, a phone fetching in order, five new shots during the
    session, OFF/ON in the middle: every photo offered, the new shots too."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-watch-big-"))
    card, state, out = tmp / "card", tmp / "state", tmp / "out"
    card.mkdir()
    state.mkdir()
    for i in range(1, 3001):
        (card / f"DSC0{i:04d}.JPG").write_bytes(
            bytes([i & 0xFF]) * 1200 + i.to_bytes(4, "little")
        )
    srv = HostServer(
        server_exe,
        card,
        OUT / "server-watch-big.log",
        "--camera-cfg",
        "--state-dir",
        str(state),
        "--list-max",
        "1024",
        "--cfg",
        str(_watch_cfg(tmp)),
    )
    try:
        srv.start()
        client = WifiSyncClient(
            "127.0.0.1", srv.port, out, tmp / "client.json", timeout=10.0
        )
        for i in range(3001, 3006):
            _write_slowly(
                card / f"DSC0{i:04d}.JPG", _photo_bytes(i, "JPG", 3000), 3, 0.1
            )
        got = _sync_until(srv, client, 1500, 120.0)
        check("watch_big_first_half", got >= 1500, str(got))
        srv.stop()  # OFF
        srv.start()  # ON
        got = _sync_until(srv, client, 3005, 180.0)
        check("watch_big_every_photo_and_new_shots", got == 3005, f"{got} of 3005")
    finally:
        srv.close()


def run_adapter_shim() -> None:
    """The adapter itself (wifisync_mod.c) under the host shim: its checks are
    added to this matrix as shim_<name>. Linux only; skipped elsewhere."""
    if not sys.platform.startswith("linux"):
        print("SKIP adapter shim (Linux only: tests/test_wifisync_adapter_shim.py)")
        return
    from tests.test_wifisync_adapter_shim import build_and_run

    with tempfile.TemporaryDirectory(prefix="wifisync-shim-") as out:
        r = build_and_run(Path(out))
    lines = r.stdout.splitlines()
    seen = 0
    for line in lines:
        verdict, _, name = line.partition(" ")
        if verdict in ("PASS", "FAIL"):
            seen += 1
            check("shim_" + name, verdict == "PASS")
    # A shim that died without its summary line, or lost lines, fails too.
    last = lines[-1] if lines else ""
    check(
        "shim_output_complete",
        r.returncode == 0 and last.startswith(f"checks={seen} failures=0"),
        f"exit {r.returncode}, last line {last!r}, {seen} PASS/FAIL lines",
    )


def _get(port: int, path: str, method: str = "GET") -> tuple[int, dict, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request(method, path)
    r = c.getresponse()
    body = r.read()
    headers = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, headers, body


def run_preview(server_exe: Path) -> None:
    """GET /preview/<seq> on synthetic ARW-like files (no camera image is committed)."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-preview-"))
    card = tmp / "card"
    card.mkdir()
    # 1: IFD0 preview (as on the A6400) and an IFD1 thumbnail.
    valid = make_arw(
        card,
        1,
        200000,
        [(8, (70000, 30000), 400), (400, (2000, 1500), 0)],
        [(70000, 30000), (2000, 1500)],
    )
    make_photo(card, 2, "JPG", 6000)
    # 3: the file ends inside the preview (cut short).
    make_arw(
        card, 3, 240000, [(8, (150000, 80000), 0)], [(150000, 80000)], truncate=180000
    )
    # 4: the preview offset is past the end of the file.
    make_arw(card, 4, 150000, [(8, (5_000_000, 30000), 0)], [])
    # 5: IFD0 -> IFD1 -> IFD0, no preview anywhere.
    make_arw(card, 5, 150000, [(8, None, 400), (400, None, 8)], [])
    # 6: well-formed TIFF without a preview pair.
    make_arw(card, 6, 150000, [(8, None, 0)], [])
    # 7: not a TIFF at all.
    make_arw(card, 7, 150000, [(8, None, 0)], [], header=b"XX*\x00")
    # 8: no IFD0 pair; IFD1 thumbnail, IFD2 larger preview, IFD3 over the 2 MiB cap.
    make_arw(
        card,
        8,
        3_000_000,
        [
            (8, None, 400),
            (400, (2000, 1500), 600),
            (600, (90000, 40000), 800),
            (800, (200000, 2_200_000), 0),
        ],
        [(2000, 1500), (90000, 40000), (200000, 2_200_000)],
    )
    # 9: IFD0 without a pair whose next-IFD pointer is past the end of the file.
    make_arw(card, 9, 150000, [(8, None, 10_000_000)], [])
    # 10: IFD0 claims 300 entries (cap 256).
    p10 = make_arw(card, 10, 150000, [(8, None, 0)], [])
    raw = bytearray(p10.read_bytes())
    struct.pack_into("<H", raw, 8, 300)
    p10.write_bytes(bytes(raw))
    # 11: the only pair is over the 2 MiB cap.
    make_arw(card, 11, 2_400_000, [(8, (100000, 2_200_000), 0)], [(100000, 2_200_000)])

    srv = HostServer(server_exe, card, OUT / "server-preview.log")
    try:
        srv.start()
        seqs = srv.settled_manifest()
        check("preview_fixtures_queued", len(seqs) == 11, repr(sorted(seqs)))

        def seq(i: int, ext: str = "ARW") -> int:
            return seqs[f"DSC0{i:04d}.{ext}"]

        status, hdr, body = _get(srv.port, f"/preview/{seq(1)}")
        expected = valid.read_bytes()[70000:100000]
        check(
            "preview_valid_200",
            status == 200 and hdr.get("content-type") == "image/jpeg",
            str(status),
        )
        check(
            "preview_valid_length",
            int(hdr.get("content-length", -1)) == 30000 and len(body) == 30000,
        )
        check("preview_valid_bytes", body == expected)
        check("preview_valid_offset_header", hdr.get("x-preview-offset") == "70000")
        status, _, body = _get(srv.port, f"/preview/{seq(2, 'JPG')}")
        check(
            "preview_jpg_404",
            status == 404 and b"not_arw" in body,
            f"{status} {body!r}",
        )
        for i, code, err in (
            (3, 422, b"preview_out_of_range"),
            (4, 422, b"preview_out_of_range"),
            (5, 422, b"ifd_loop"),
            (6, 404, b"no_preview"),
            (7, 422, b"not_tiff"),
            (9, 422, b"bad_ifd"),
            (10, 422, b"ifd_too_many_entries"),
            (11, 422, b"preview_too_large"),
        ):
            status, _, body = _get(srv.port, f"/preview/{seq(i)}")
            check(
                f"preview_{i}_{err.decode()}",
                status == code and err in body,
                f"{status} {body!r}",
            )
        status, hdr, body = _get(srv.port, f"/preview/{seq(8)}")
        check(
            "preview_fallback_largest_under_cap",
            status == 200
            and hdr.get("x-preview-offset") == "90000"
            and len(body) == 40000,
            f"{status} {hdr.get('x-preview-offset')} {len(body)}",
        )
        status, _, _ = _get(srv.port, f"/preview/{seq(1)}", method="POST")
        check("preview_post_405", status == 405, str(status))
        status, _, body = _get(srv.port, "/preview/9999")
        check(
            "preview_unknown_seq_404",
            status == 404 and b"unknown_seq" in body,
            f"{status} {body!r}",
        )
        # The new route reads only: the queue and the full file are unchanged.
        st = srv.json("/status")
        check(
            "preview_queue_untouched",
            st["ack"] == 0 and st["queue_len"] == 11,
            repr(st),
        )
        check("preview_counted_in_status", st.get("previews_served") == 2, repr(st))
        status, hdr, body = _get(srv.port, f"/file/{seq(1)}")
        check("preview_file_route_intact", status == 200 and body == valid.read_bytes())
    finally:
        srv.close()


def exif_jpeg(thumb_len: int, body_len: int) -> tuple[bytes, int, bytes]:
    """A JPEG with an EXIF APP1 segment whose IFD1 holds a thumbnail, like a
    camera JPEG (DCF puts a 160x120 thumbnail there). Returns the file, the
    thumbnail's file offset and the thumbnail."""
    thumb = fake_jpeg(thumb_len)
    tiff = bytearray(b"II*\x00" + struct.pack("<I", 8))
    tiff += (
        struct.pack("<H", 1)
        + struct.pack("<HHII", 0x0110, 2, 4, 0)
        + struct.pack("<I", 26)
    )  # IFD0 -> IFD1
    tiff += (
        struct.pack("<H", 2)
        + struct.pack("<HHII", 0x0201, 4, 1, 64)
        + struct.pack("<HHII", 0x0202, 4, 1, thumb_len)
    )
    tiff += struct.pack("<I", 0)
    tiff += bytes(64 - len(tiff)) + thumb
    app1 = b"Exif\x00\x00" + bytes(tiff)
    head = b"\xff\xd8" + b"\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00"
    head += b"\xff\xe1" + struct.pack(">H", len(app1) + 2) + app1
    thumb_off = len(head) - len(thumb)
    data = (
        head
        + b"\xff\xda\x00\x02"
        + bytes((i * 11 + 3) & 0xFF for i in range(body_len))
        + b"\xff\xd9"
    )
    return data, thumb_off, thumb


def _catalog_all(
    port: int, limit: int, after: str = ""
) -> tuple[list[tuple[str, str]], int, list[dict], str]:
    """Every page from `after` to the end: the keys in order, the pages, the entries, the last next."""
    keys: list[tuple[str, str]] = []
    entries: list[dict] = []
    pages = 0
    for _ in range(400):
        status, _, body = _get(port, f"/catalog?after={after}&limit={limit}")
        if status != 200:
            raise AssertionError(f"/catalog after={after} -> {status} {body[:120]!r}")
        page = json.loads(body)
        pages += 1
        for f in page["files"]:
            keys.append((f["folder"], f["name"]))
            entries.append(f)
        after = page["next"]
        if page["done"]:
            break
    return keys, pages, entries, after


def run_catalog(server_exe: Path) -> None:
    """The card catalog over TCP on a directory tree: pages of a 3,000-photo
    folder in a stable order, a folder appearing, names refused, /cfile with
    Range and CRC, previews by name, the queue routes untouched."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-catalog-"))
    card = tmp / "card"
    big = card / "DCIM" / "100MSDCF"
    big.mkdir(parents=True)
    (card / "DCIM" / "101MSDCF").mkdir()
    (card / "MODS").mkdir()
    (card / "MODS" / "WIFISYNC.CFG").write_text("psk=secret-of-the-owner\n")
    expected: set[tuple[str, str]] = set()
    for i in range(1, 2001):  # 2,000 .JPG
        (big / f"DSC0{i:04d}.JPG").write_bytes(
            bytes((i * 7 + k) & 0xFF for k in range(1100))
        )
        expected.add(("100MSDCF", f"DSC0{i:04d}.JPG"))
    for i in range(2, 2002, 2):  # 1,000 .ARW, sparse
        with open(big / f"DSC0{i:04d}.ARW", "wb") as fh:
            fh.write(b"II*\x00\x08\x00\x00\x00")
            fh.truncate(100_001 + i)
        expected.add(("100MSDCF", f"DSC0{i:04d}.ARW"))
    # Entries no catalog lists: a short name, a long one, a .MP4, a folder, a
    # file still being written, a non-DCF folder with a photo in it.
    for name in ("DSC0001.JPG", "DSC000001.JPG", "DSC09990.MP4", "NOTES.TXT"):
        (big / name).write_bytes(b"x" * 5000)
    (big / "DSC09991.JPG").write_bytes(b"x" * 100)
    (big / "SUB").mkdir()
    (card / "DCIM" / "MISC").mkdir()
    (card / "DCIM" / "MISC" / "DSC00001.JPG").write_bytes(b"x" * 5000)
    small = card / "DCIM" / "101MSDCF"
    jpg, thumb_off, thumb = exif_jpeg(600, 40_000)
    (small / "DSC00001.JPG").write_bytes(jpg)
    arw = make_arw(small, 2, 300_000, [(8, (5000, 3000), 0)], [(5000, 3000)])
    (small / "DSC00003.JPG").write_bytes(fake_jpeg(5000))  # no EXIF
    ro = small / "DSC00004.JPG"
    ro.write_bytes(bytes(range(256)) * 20)
    os.chmod(ro, 0o444)
    stamp = calendar.timegm((2026, 11, 30, 10, 34, 56, 0, 0, 0))
    os.utime(ro, (stamp, stamp))
    expected |= {
        ("101MSDCF", "DSC00001.JPG"),
        ("101MSDCF", "DSC00002.ARW"),
        ("101MSDCF", "DSC00003.JPG"),
        ("101MSDCF", "DSC00004.JPG"),
    }
    log = open(tmp / "server.log", "a", encoding="utf-8")
    port = free_port()
    proc = subprocess.Popen(
        [
            str(server_exe),
            "--card",
            str(card),
            "--port",
            str(port),
            "--duration",
            "180",
        ],
        stdout=log,
        stderr=subprocess.STDOUT,
    )
    try:
        check("catalog_server_up", bool(wait_until(lambda: _probe(port), timeout=10)))
        st0 = json.loads(_get(port, "/status")[2])
        check(
            "catalog_status_flag",
            st0.get("catalog") == 1,
            repr({k: st0.get(k) for k in ("catalog",)}),
        )

        keys, pages, entries, last = _catalog_all(port, 500)
        check(
            "catalog_every_photo_once",
            set(keys) == expected and len(keys) == len(expected),
            f"{len(keys)} listed, {len(expected)} expected, extra {sorted(set(keys) - expected)[:3]}, "
            f"missing {sorted(expected - set(keys))[:3]}",
        )
        check("catalog_folder_then_name_order", keys == sorted(keys))
        check("catalog_pages_of_500", pages == (len(expected) + 499) // 500, str(pages))
        again, _, _, _ = _catalog_all(port, 137)
        check("catalog_stable_across_page_sizes", again == keys)
        by_key = {(e["folder"], e["name"]): e for e in entries}
        e_ro = by_key[("101MSDCF", "DSC00004.JPG")]
        check(
            "catalog_entry_fields",
            e_ro
            == {
                "folder": "101MSDCF",
                "name": "DSC00004.JPG",
                "ext": "JPG",
                "size": 5120,
                "date": "2026-11-30T10:34:56",
                "protected": True,
            },
            repr(e_ro),
        )
        e_arw = by_key[("100MSDCF", "DSC02000.ARW")]
        check(
            "catalog_arw_entry",
            e_arw["ext"] == "ARW"
            and e_arw["size"] == 102_001
            and e_arw["protected"] is False
            and isinstance(e_arw["date"], str),
            repr(e_arw),
        )
        status, _, body = _get(port, "/catalog?limit=500")
        page = json.loads(body)
        check(
            "catalog_page_time_3000_entries",
            status == 200 and page["ms"] < 6000 and page["seen"] >= 3000,
            f"{page['ms']} ms, seen {page['seen']}",
        )
        status, _, body = _get(port, f"/catalog?after={last}")
        page = json.loads(body)
        check(
            "catalog_after_past_end",
            status == 200
            and page["files"] == []
            and page["done"] is True
            and page["next"] == last,
            repr(page),
        )
        status, _, body = _get(port, "/catalog?after=100MSDCF&limit=10")
        check(
            "catalog_after_whole_folder",
            json.loads(body)["files"][0]["folder"] == "101MSDCF",
        )

        # A folder appears behind the cursor's folder: the rest of the sweep lists it.
        status, _, body = _get(port, "/catalog?limit=500")
        cursor = json.loads(body)["next"]
        newf = card / "DCIM" / "102MSDCF"
        newf.mkdir()
        for i in range(1, 6):
            (newf / f"DSC0{i:04d}.JPG").write_bytes(b"\xff\xd8" + b"y" * 3000)
        rest, _, _, _ = _catalog_all(port, 500, cursor)
        check(
            "catalog_new_folder_listed",
            rest[-5:] == [("102MSDCF", f"DSC0{i:04d}.JPG") for i in range(1, 6)]
            and keys[:500] + rest
            == sorted(
                set(keys) | {("102MSDCF", f"DSC0{i:04d}.JPG") for i in range(1, 6)}
            ),
            repr(rest[-6:]),
        )

        # Names: only A:/DCIM/<DCF folder>/<DCF name>; nothing else is reached.
        bad = [
            "/cfile/../MODS/WIFISYNC.CFG",
            "/cfile/100MSDCF/../../MODS/WIFISYNC.CFG",
            "/cfile/..%2F..%2FMODS%2FWIFISYNC.CFG",
            "/cfile/%2e%2e/%2e%2e/MODS/WIFISYNC.CFG",
            "/cfile/MODS/WIFISYNC.CFG",
            "/cfile/100MSDCF/DSC00001LONGNAME.JPG",
            "/cfile/100MSDCF/DSC00001.JPG.",
            "/cfile/100MSDCF/DSC00001.JPG/../x",
            "/cfile/A:/MODS/WIFISYNC.CFG",
            "/cfile//etc/passwd",
            "/cfile/100MSDCF/NOTES.TXT",
            "/cfile/MISC0000/DSC00001.JPG",
            "/cpreview/../MODS/WIFISYNC.CFG",
            "/cinfo/100MSDCF/DSC0001.JPG",
            "/cfile/100MSDCF/DSC%200001.JPG",
            "/cfile/100MSDCF\\DSC00001.JPG",
        ]
        answers = []
        for path in bad:
            st, _, b = _get(port, path)
            answers.append((path, st, b))
        refused = all(st == 400 and b"bad_path" in b for _, st, b in answers)
        check(
            "catalog_names_refused",
            refused,
            repr([(p, s) for p, s, _ in answers if s != 400]),
        )
        check(
            "catalog_secret_never_served",
            all(b"secret-of-the-owner" not in b for _, _, b in answers),
        )
        st, _, b = _get(port, "/cfile/MISC0000/DSC00001.JPG")
        check("catalog_non_dcf_folder_refused", st == 400)

        # /cfile: whole file, CRC pending then /cinfo; Range resume and bounds.
        src = (big / "DSC00010.JPG").read_bytes()
        st, hdr, body = _get(port, "/cfile/100MSDCF/DSC00010.JPG")
        check(
            "cfile_whole",
            st == 200
            and body == src
            and hdr.get("x-file-size") == str(len(src))
            and hdr.get("x-crc32") == "pending"
            and hdr.get("accept-ranges") == "bytes",
            repr(hdr),
        )
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00010.JPG")[2])
        crc = format(zlib.crc32(src) & 0xFFFFFFFF, "08x")
        check(
            "cinfo_crc_of_stream",
            info
            == {
                "folder": "100MSDCF",
                "name": "DSC00010.JPG",
                "ext": "JPG",
                "size": len(src),
                "crc32": crc,
            },
            repr(info),
        )
        st, hdr, body = _get_range(port, "/cfile/100MSDCF/DSC00010.JPG", "bytes=600-")
        check(
            "cfile_range_resume",
            st == 206
            and body == src[600:]
            and hdr.get("x-crc32") == crc
            and hdr.get("content-range") == f"bytes 600-{len(src) - 1}/{len(src)}",
            repr(hdr),
        )
        st, hdr, body = _get_range(port, "/cfile/101MSDCF/DSC00002.ARW", "bytes=1000-")
        whole = arw.read_bytes()
        info = json.loads(_get(port, "/cinfo/101MSDCF/DSC00002.ARW")[2])
        check(
            "cfile_resume_one_pass_crc",
            st == 206
            and body == whole[1000:]
            and hdr.get("x-crc32") == "pending"
            and info["crc32"] == format(zlib.crc32(whole) & 0xFFFFFFFF, "08x"),
            repr(info),
        )
        st, hdr, body = _get_range(port, "/cfile/100MSDCF/DSC00011.JPG", "bytes=10-19")
        check(
            "cfile_bounded_range",
            st == 206 and body == (big / "DSC00011.JPG").read_bytes()[10:20],
        )
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00011.JPG")[2])
        check("cinfo_null_until_read", info["crc32"] is None, repr(info))
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00011.JPG?crc=1")[2])
        check(
            "cinfo_crc_on_demand",
            info["crc32"] == crc32_file(big / "DSC00011.JPG"),
            repr(info),
        )
        st, hdr, _ = _get_range(port, "/cfile/100MSDCF/DSC00011.JPG", "bytes=1100-")
        check(
            "cfile_range_416",
            st == 416 and hdr.get("content-range") == "bytes */1100",
            str(st),
        )
        st, _, b = _get(port, "/cfile/100MSDCF/DSC09999.JPG")
        check("cfile_absent_404", st == 404 and b"not_found" in b)
        st, _, body = _get(port, "/cfile/101msdcf/dsc00004.jpg")
        check("cfile_case_folded", st == 200 and body == ro.read_bytes())

        # Previews by name.
        st, hdr, body = _get(port, "/cpreview/101MSDCF/DSC00002.ARW")
        check(
            "cpreview_arw",
            st == 200
            and body == whole[5000:8000]
            and hdr.get("x-preview-offset") == "5000",
            f"{st} {hdr.get('x-preview-offset')}",
        )
        st, hdr, body = _get(port, "/cpreview/101MSDCF/DSC00001.JPG")
        check(
            "cpreview_jpg_exif_thumbnail",
            st == 200
            and body == thumb
            and hdr.get("x-preview-offset") == str(thumb_off)
            and hdr.get("content-type") == "image/jpeg",
            f"{st} {hdr.get('x-preview-offset')} {len(body)}",
        )
        st, _, body = _get(port, "/cpreview/101MSDCF/DSC00003.JPG")
        check(
            "cpreview_jpg_without_exif_404",
            st == 404 and b"no_preview" in body,
            f"{st} {body!r}",
        )

        # The queue routes are as they were.
        st1 = json.loads(_get(port, "/status")[2])
        m = json.loads(_get(port, "/manifest?since=0")[2])
        check(
            "catalog_leaves_queue",
            st1["ack"] == 0
            and m["files"]
            and "seq_id" in m["files"][0]
            and st1["catalog_pages"] > 0
            and st1["cfiles_served"] >= 4
            and st1["cpreviews_served"] == 2,
            repr(
                {
                    k: st1[k]
                    for k in (
                        "ack",
                        "catalog_pages",
                        "cfiles_served",
                        "cpreviews_served",
                    )
                }
            ),
        )
        # Each /manifest entry names its DCF folder (additive, last): with
        # its name it reaches the same photo through /cfile.
        e0 = m["files"][0]
        st_f, _, by_seq = _get(port, f"/file/{e0['seq_id']}")
        st_c, _, by_name = _get(port, f"/cfile/{e0.get('folder')}/{e0['name']}")
        check(
            "manifest_folder_names_the_photo",
            all(f.get("folder") == "100MSDCF" for f in m["files"])
            and list(e0)[-1] == "folder"
            and st_f == 200
            and st_c == 200
            and by_seq == by_name,
            f"{e0} {st_f} {st_c}",
        )
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()


def _get_range(port: int, path: str, rng: str) -> tuple[int, dict, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", path, headers={"Range": rng})
    r = c.getresponse()
    body = r.read()
    headers = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, headers, body


def run_catalog_guards(server_exe: Path) -> None:
    """The catalog's guards over TCP: a folder that cannot be read is a 503,
    never an empty card or the end of the catalog; a file written again with
    the same name and size does not keep its old CRC."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-catguard-"))
    card = tmp / "card"
    f100 = card / "DCIM" / "100MSDCF"
    f101 = card / "DCIM" / "101MSDCF"
    f100.mkdir(parents=True)
    f101.mkdir()
    for i in range(1, 4):
        (f100 / f"DSC0{i:04d}.JPG").write_bytes(
            bytes((i * 5 + k) & 0xFF for k in range(2000))
        )
        (f101 / f"DSC0{i:04d}.JPG").write_bytes(
            bytes((i * 9 + k) & 0xFF for k in range(2000))
        )
    log = open(tmp / "server.log", "a", encoding="utf-8")
    own = tmp / "own.cfg"
    own.write_bytes(b"psk=a-passphrase-of-our-own\n")
    procs: list[subprocess.Popen] = []

    def start(cfg: Path) -> int:
        port = free_port()
        procs.append(
            subprocess.Popen(
                [
                    str(server_exe),
                    "--card",
                    str(card),
                    "--port",
                    str(port),
                    "--duration",
                    "60",
                    "--cfg",
                    str(cfg),
                ],
                stdout=log,
                stderr=subprocess.STDOUT,
            )
        )
        if not wait_until(lambda: _probe(port), timeout=10):
            raise AssertionError("host server did not start")
        return port

    try:
        # The owner's choice: the sample (published) passphrase does not lock the catalog.
        weak = tmp / "weak.cfg"
        weak.write_bytes((MOD / "wifisync.cfg").read_bytes())
        port = start(weak)
        st = json.loads(_get(port, "/status")[2])
        status, _, body = _get(port, "/catalog")
        check(
            "catalog_served_with_published_passphrase",
            st.get("weak_passphrase") == 1
            and status == 200
            and json.loads(body)["count"] == 6,
            f"{status} {body[:120]!r}",
        )
        port = start(own)

        # A folder the card cannot read: a cut, never an empty folder or card.
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            print(
                "SKIP catalog_unreadable_folder_503 (root reads a folder without permission)"
            )
        else:
            os.chmod(f101, 0)
            try:
                status, _, body = _get(port, "/catalog")
                page = json.loads(body)
                cut = _get(port, "/catalog?after=100MSDCF")
                check(
                    "catalog_unreadable_folder_503",
                    status == 200
                    and page["count"] == 3
                    and page["done"] is False
                    and page["next"] == "100MSDCF/DSC00003.JPG"
                    and cut[0] == 503
                    and cut[2] == b'{"error":"busy"}',
                    f"{page} {cut[0]} {cut[2]!r}",
                )
                os.chmod(card / "DCIM", 0)
                try:
                    cut = _get(port, "/catalog")
                finally:
                    os.chmod(card / "DCIM", 0o755)
                check(
                    "catalog_unreadable_dcim_503",
                    cut[0] == 503 and cut[2] == b'{"error":"busy"}',
                    repr(cut[:1]),
                )
            finally:
                os.chmod(f101, 0o755)
            status, _, body = _get(port, "/catalog?after=100MSDCF")
            check(
                "catalog_readable_again",
                status == 200 and json.loads(body)["done"] is True,
                f"{status}",
            )

        # A file written again under the same name and size: no stale CRC.
        target = f100 / "DSC00002.JPG"
        old = target.read_bytes()
        _get(port, "/cfile/100MSDCF/DSC00002.JPG")
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00002.JPG")[2])
        check(
            "ccrc_kept_after_stream",
            info["crc32"] == format(zlib.crc32(old), "08x"),
            repr(info),
        )
        new = bytes((b ^ 0x5A) for b in old)
        target.write_bytes(new)
        st_, hdr, body = _get(port, "/cfile/100MSDCF/DSC00002.JPG")
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00002.JPG")[2])
        check(
            "ccrc_rewritten_same_size_not_stale",
            st_ == 200
            and body == new
            and hdr.get("x-crc32") == "pending"
            and info["crc32"] == format(zlib.crc32(new), "08x"),
            f"{hdr.get('x-crc32')} {info}",
        )
        target.write_bytes(old)
        info = json.loads(_get(port, "/cinfo/100MSDCF/DSC00002.JPG?crc=1")[2])
        check(
            "cinfo_crc1_reads_again",
            info["crc32"] == format(zlib.crc32(old), "08x"),
            repr(info),
        )
    finally:
        for proc in procs:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        log.close()


def _probe(port: int) -> bool:
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
        c.request("GET", "/status")
        r = c.getresponse()
        r.read()
        c.close()
        return r.status == 200
    except OSError:
        return False


def _post_ack(port: int, seq: int, payload: dict) -> tuple[int, bytes]:
    raw = json.dumps(payload).encode()
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    c.request(
        "POST",
        f"/ack/{seq}",
        body=raw,
        headers={"Content-Type": "application/json", "Content-Length": str(len(raw))},
    )
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body


def _write_receipt(tmp: Path, port: int, proc: subprocess.Popen, state: Path) -> None:
    receipt = {
        "status": "wifisync_host_matrix",
        "port": port,
        "checks": CHECKS,
        "failures": [c for c in CHECKS if not c["pass"]],
        "state_json": json.loads(state.read_text()) if state.is_file() else None,
        "modcore_sha256": hashlib.sha256(
            (MOD / "wifisync_core.c").read_bytes()
        ).hexdigest(),
        "client_sha256": hashlib.sha256(
            (ROOT / "tools" / "research" / "wifisync_client.py").read_bytes()
        ).hexdigest(),
        "temp_root": str(tmp),
    }
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "receipt.json").write_text(json.dumps(receipt, indent=2), encoding="utf-8")


if __name__ == "__main__":
    raise SystemExit(main())
