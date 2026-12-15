"""Guard tests for the WiFiSync camera-side AP script and configuration.

These are static contract checks: the script must keep the physically verified
module order, AP-mode wpa_supplicant settings and the no-internet DHCP shape,
must only write under /tmp_bt/wifisync, and must stay POSIX-shell clean.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
MOD = ROOT / "mods" / "wifisync"
SCRIPT = MOD / "wifisync_ap.sh"
CFG = MOD / "wifisync.cfg"
SYSTEM_BIN_PATH = "/usr/bin:/bin"
# Start of the sandbox's `rm`: it refuses, and records, any path outside the test's own tree.
RM_ONLY_IN_SANDBOX = """for arg in "$@"; do
  case "$arg" in
    -*) ;;
    *..*) echo "rm_refused $arg" >> "$T/calls"; exit 1 ;;
    "$T"/*) ;;
    *) echo "rm_refused $arg" >> "$T/calls"; exit 1 ;;
  esac
done
"""


class WifiSyncScriptTest(unittest.TestCase):
    def test_script_exists_and_is_posix(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertTrue(text.startswith("#!/bin/sh\n"))
        shell = shutil.which("sh")
        if shell:
            subprocess.run([shell, "-n", str(SCRIPT)], check=True, timeout=30)

    def test_module_order_matches_verified_sequence(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("\nKMOD=/usr/kmod\n", text)
        self.assertIn("\nNVRAM=/usr/share/network/nvram\n", text)
        order = [
            'ins_if wlanIrq "$KMOD/wlanIrq.ko"',
            'ins_opt compat "$KMOD/compat.ko"',
            'ins_opt cfg80211 "$KMOD/cfg80211.ko"',
            'ins_if mmc_core "$KMOD/mmc_core.ko"',
            'ins_if mmcioWrapper "$KMOD/mmcioWrapper.ko"',
            'ins_if bcmdhd "$KMOD/bcmdhd.ko"',
        ]
        positions = [text.index(item) for item in order]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("want_op=2", text)
        self.assertIn("firmware_path=/usr/wlan/bcm/bcm4339.bin nvram_path=$NVRAM/$nvram op_mode=$want_op", text)
        self.assertNotIn("dhd_irq=144", text)

    def test_radio_file_names_and_busybox_1_13_shape(self) -> None:
        # The two names Sony ships with the same 91 settings, in this order;
        # only constructs the ILCE-6400's BusyBox 1.13.4 ash has.
        from tools.research.wifisync_embed import strip_script
        code = strip_script(SCRIPT.read_text(encoding="utf-8"))     # commands only, no comments
        self.assertIn("for f in high/bcm4339_H_14.txt 2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt; do", code)
        for absent in ("[[", "local ", "printf", "tee ", "${nvram:", "${nvram//", "source ", "$(seq"):
            self.assertFalse(absent in code, absent)

    def test_ap_mode_wpa_settings(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        for needle in (
            "mode=2",
            "max_num_sta=1",
            "key_mgmt=WPA-PSK",
            "proto=RSN",
            "pairwise=CCMP",
            "group=CCMP",
            "beacon_int=100",
            "ctrl_interface=$DIR/ctrl",
        ):
            self.assertIn(needle, text)

    def test_non_dfs_channels_and_width_fallback(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("36|40|44|48", text)
        self.assertIn("for w in 40 20", text)
        self.assertIn('spec="$chan/$width"', text)

    def test_no_internet_dhcp_shape(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("192.168.122.1", text)
        self.assertIn("range 192.168.122.10 192.168.122.20;", text)
        self.assertNotIn("option routers", text)
        self.assertNotIn("option domain-name-servers", text)

    def test_standby_and_active_use_wl_pm(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('standby) (wl -i "$IFACE" PM 2 || wl -i "$IFACE" pm 2', text)
        self.assertIn('active) (wl -i "$IFACE" PM 0 || wl -i "$IFACE" pm 0', text)

    def test_writes_stay_in_tmp_bt(self) -> None:
        import re

        text = SCRIPT.read_text(encoding="utf-8")
        for target in re.findall(r'>>?\s*("[^"]+"|[^\s;&|)]+)', text):
            clean = target.strip('"')
            self.assertTrue(
                clean.startswith("$DIR/") or clean in ("$LOG", "$STATE", "/dev/null")
                or clean == "$PROC/sys/net/$1",                # tune(), below
                f"unexpected redirect target: {target}",
            )
        self.assertNotIn("tee ", text)

    def test_only_the_four_buffer_sizes_are_tuned(self) -> None:
        import re

        text = SCRIPT.read_text(encoding="utf-8")
        self.assertEqual(text.count('> "$PROC/sys/net/$1"'), 1)
        self.assertEqual(set(re.findall(r"^\s*tune (\S+) (.+)$", text, re.M)), {
            ("core/wmem_max", "1048576"),
            ("core/rmem_max", "1048576"),
            ("ipv4/tcp_wmem", "'4096 131072 1048576'"),
            ("ipv4/tcp_rmem", "'4096 131072 1048576'"),
        })

    def test_config_example_covers_every_key(self) -> None:
        text = CFG.read_text(encoding="utf-8")
        for key in (
            "ssid=", "psk=", "channel=", "width=", "idle_sec=", "standby=",
            "folder=", "nvram=", "country=", "allow_2g=", "min_jpg=", "min_arw=",
        ):
            self.assertIn(key, text)
        values = dict(
            line.split("=", 1) for line in text.splitlines()
            if "=" in line and not line.strip().startswith("#")
        )
        self.assertTrue(8 <= len(values["psk"]) <= 63)
        self.assertIn(values["channel"], ("36", "40", "44", "48"))
        self.assertIn(values["width"], ("20", "40", "80"))
        self.assertEqual(values["standby"], "low")

    def test_every_documented_key_is_within_what_the_mod_reads(self) -> None:
        """The mod reads WS_CFG_MAX - 1 bytes of the card's wifisync.cfg: a key
        documented past them (set or commented out) could never take effect.
        Before, ble_prov sat at byte 2,083 of a 2,095-byte file."""
        import re

        header = (MOD / "wifisync_core.h").read_text(encoding="utf-8")
        cfg_max = int(re.search(r"#define WS_CFG_MAX\s+(\d+)u", header).group(1))
        readable = cfg_max - 1
        data = CFG.read_bytes()
        core = (MOD / "wifisync_core.c").read_text(encoding="utf-8")
        pin = (MOD / "wifisync_pin.c").read_text(encoding="utf-8")
        keys = {}
        pos = 0
        for line in data.splitlines(keepends=True):
            pos += len(line)
            m = re.match(rb"^#?([a-z_0-9]+)=", line)
            if m:
                keys[m.group(1).decode()] = pos
        for key in ("mode", "sta_ssid", "sta_psk", "ble_prov", "ssid", "psk", "pin_read", "wl_reg_on"):
            self.assertIn(key, keys)
        for key, end in keys.items():
            with self.subTest(key=key):
                self.assertLessEqual(end, readable, f"{key}= ends at byte {end}, the mod reads {readable}")
                # And the mod knows the key (wl_reg_on= is read by the pin scan).
                self.assertTrue(f'"{key}"' in core or f'"{key}"' in pin or f'"{key}="' in pin, key)
        # BLE provisioning is off unless the owner turns it on. A Windows
        # checkout may turn the file's line ends into CRLF.
        self.assertRegex(data, re.compile(rb"^#ble_prov=0\r?$", re.M))


class WifiSyncAdapterLifecycleTest(unittest.TestCase):
    """No suite executes wifisync_mod.c (raw ARM syscalls), so the ON gate is
    guarded on the source: ws_on() must refuse while the previous worker
    thread is still alive, before it touches the shared state."""

    def _on_path(self) -> str:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        body = text[text.index("void ws_on(int on)"):]
        body = body[:body.index("void ws_cfg(int reason)")]
        return body[body.index('platform_log("mod_on", 0);'):]

    def test_on_refuses_while_the_old_worker_is_alive(self) -> None:
        on = self._on_path()
        self.assertIn("ws_on_gate(WS_STATE->ready, WS_STATE->worker_running)", on)
        self.assertIn('platform_log("on_refused_worker"', on)
        gate = on.index("ws_on_gate(")
        # ws_init() zeroes ws_server (fs and platform callbacks included) and
        # bind_listener()/ml_clone() replace the listener and reuse the stack:
        # none of them may run before the gate.
        # on_prepare() reads the body, the profile (fsys_resolve) and the resolver's findings.
        for later in ("on_prepare(&cfg", "ws_init(&WS_STATE->srv", "bind_listener(8765)",
                      "WS_STATE->stop_flag = 0", "ml_clone(ws_worker"):
            self.assertLess(gate, on.index(later), later)
        # The flag is raised before the clone, so an OFF/ON pressed before the
        # new thread has run still sees it.
        self.assertLess(on.index("WS_STATE->worker_running = 1;"), on.index("ml_clone(ws_worker"))

    def test_ble_is_gated_and_torn_down_on_abort(self) -> None:
        # BLE provisioning starts only through ws_ble_prov_allowed() (ble_prov=1
        # and a pair validated on a real camera), and every ON that gives up
        # after starting it (on_abort) unregisters it and gives Sony's GATT
        # callback back, as OFF does.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        start = text[text.index("static void ble_prov_start(const ws_config *cfg)"):]
        start = start[:start.index("resolve_so_sym(")]
        self.assertIn("ws_ble_prov_allowed(cfg->ble_prov, WS_STATE->trust.trust)", start)
        abort = text[text.index("static void on_abort(void)"):]
        abort = abort[:abort.index("\n}\n")]
        self.assertIn("ble_prov_stop();", abort)
        on = text[text.index("void ws_on(int on)"):]
        off = on[on.index("if (!on) {"):on.index('platform_log("mod_off", 0);')]
        self.assertIn("ble_prov_stop();", off)

    def test_worker_closes_the_listener_it_was_started_with(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        worker = text[text.index("static void ws_worker(void)"):]
        worker = worker[:worker.index("/* -------------------------------------------------------------- config */")]
        self.assertIn("int lfd = WS_STATE->listen_fd;", worker)
        self.assertIn("ml_close(lfd);", worker)
        self.assertNotIn("ml_close(WS_STATE->listen_fd)", worker)

    def test_sender_thread_waits_are_bounded(self) -> None:
        # The sender (tx_thread_entry) runs on the worker stack mapping, not
        # in the state Mod Loader v2 zeroes at every ON; every wait on it is
        # bounded by the clock; a sender still holding the socket keeps it
        # open; and the worker leaves a sender still running named in its file.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        tx = text[text.index("static void tx_thread_entry(void)"):]
        tx = tx[:tx.index("#else\n#define WS_TX_STUCK")]
        self.assertNotIn("tx.stack", text)
        self.assertIn("WS_STATE->worker_stack + WS_TX_STACK_TOP", tx)
        self.assertIn("WS_STATE->session == session", tx)
        # No unbounded wait loop on the busy flag is left.
        self.assertNotIn("while (WS_STATE->tx.busy) {\n        ws_futex_wait", tx)
        self.assertEqual(tx.count("while (WS_STATE->tx.busy)"), 1)          # tx_wait_idle only
        self.assertIn("(uint32_t)(now - t0) >= cap_ms", tx)
        self.assertIn("(uint32_t)(platform_now() - t0) < WS_TX_STOP_MS", tx)
        # The 15 s is a no-progress cap: bytes moving restart it.
        self.assertIn("if (WS_STATE->tx.moved != seen) {", tx)
        self.assertIn("WS_STATE->tx.moved += (uint32_t)n;", text)
        # STUCK only while the sender is alive: a dead one holds no socket.
        flush = tx[tx.index("static int tx_flush_fd(int fd)"):]
        flush = flush[:flush.index("\n}\n")]
        self.assertIn("return WS_TX_STUCK;", flush)
        self.assertIn("if (WS_STATE->tx.busy && !WS_STATE->tx.running) {", flush)
        # Only the socket the stuck sender holds stays open, and no shutdown()
        # (it would wait on the socket lock a sender blocked in sendto() holds).
        self.assertIn("if (fd >= 0 && fd != WS_STATE->tx.fd) return -1;", flush)
        self.assertNotIn("SYS_shutdown", tx)
        # OFF bounds the wait on a busy sender (tx_wait_idle looks at the stop).
        idle = tx[tx.index("static int tx_wait_idle(uint32_t cap_ms)"):]
        idle = idle[:idle.index("\n}\n")]
        self.assertIn("platform_should_stop(0)", idle)
        self.assertIn(">= WS_TX_OFF_MS) return -1;", idle)
        worker = text[text.index("static void ws_worker(void)"):]
        worker = worker[:worker.index("/* -------------------------------------------------------------- config */")]
        self.assertIn("if (tx_flush_fd(fd) != WS_TX_STUCK) ml_close(fd);", worker)
        self.assertIn("worker_mark(tx_left);", worker)
        self.assertLess(worker.index("tx_stop();"), worker.index("tx_left = "))

    def test_state_region_is_word_aligned(self) -> None:
        # Declared as bytes, every WS_STATE field was read and written byte
        # by byte (ldrb/strb), so a word another thread writes could be seen
        # half written.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertIn('extern uint32_t __smod_bss[] __attribute__((visibility("hidden")));', text)
        self.assertNotIn("extern uint8_t __smod_bss[]", text)

    def test_sta_failure_brings_the_ap_up_and_kills_udhcpc(self) -> None:
        # A failed STA `up` (ws_sta_fallback) is followed by `up_ap`, which
        # brings the AP up whatever the effective config says: the worker
        # never rewrites that file for a fallback. STA settings are saved only
        # after a successful STA `up` (ws_sta_joined).
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        cold = text[text.index("static int ap_cold_start(void) {"):]
        cold = cold[:cold.index("\n}\n")]
        # The STA attempt gets WS_STA_UP_CAP_MS, the AP after it what is left
        # of WS_UP_CAP_MS: both together never exceed the one cap of before.
        fb = cold.index("ws_sta_fallback(&WS_STATE->srv, (uint32_t)rc)")
        self.assertLess(cold.index('rc = run_ap_cap("up", WS_STA_UP_CAP_MS);'), fb)
        self.assertLess(fb, cold.index('rc = run_ap_cap("up_ap", left);'))
        self.assertNotIn("write_effective_cfg", cold)
        # Later AP `up`s of a session that fell back keep the AP.
        self.assertIn('rc = run_ap(WS_STATE->srv.sta_fallback ? "up_ap" : "up");', cold)
        # A submenu change (ws_cfg) does not put the card's mode=sta back.
        cfg = text[text.index("void ws_cfg(int reason) {"):]
        cfg = cfg[:cfg.index("\n}\n")]
        self.assertLess(cfg.index("if (WS_STATE->srv.sta_fallback && WS_STATE->srv.cfg.mode != WS_MODE_STA) cfg.mode = WS_MODE_AP;"),
                        cfg.index("write_effective_cfg(&cfg);"))
        self.assertIn("left = used < WS_UP_CAP_MS ? WS_UP_CAP_MS - used : 0u;", cold)
        self.assertLess(cold.index("if (rc == 0) {"), cold.index("ws_sta_joined(&WS_STATE->srv)"))
        # The suspend and dead-chip kills (SIGKILL by pidfile) include STA's DHCP client.
        kill = text[text.index("static void kill_daemons_cb(void *ctx)"):]
        kill = kill[:kill.index("\n}\n")]
        self.assertIn('"/tmp_bt/wifisync/udhcpc.pid", "udhcpc", "busybox"', kill)


class WifiSyncApBehaviourTest(unittest.TestCase):
    """Runs ap.sh's own functions in a sandbox: /proc, /sys, the module list
    and every command that would touch the system (kill, ifconfig, rmmod,
    sleep, usleep) are replaced, and each call is recorded."""

    def setUp(self) -> None:
        self.shell = shutil.which("sh")
        if not self.shell:
            self.skipTest("no POSIX sh")
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "dir").mkdir()
        (self.root / "proc").mkdir()
        text = self.script_text()
        cut = text.index('case "${1:-status}" in')
        (self.root / "lib.sh").write_text(text[:cut], encoding="utf-8", newline="\n")

    def script_text(self) -> str:
        return SCRIPT.read_text(encoding="utf-8")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def proc(self, pid: int, comm: str) -> None:
        d = self.root / "proc" / str(pid)
        d.mkdir()
        (d / "comm").write_text(comm + "\n", encoding="utf-8", newline="\n")

    def run_ap(self, body: str, modules: str = "", usleep: bool = True) -> list[str]:
        (self.root / "modules").write_text(modules, encoding="utf-8", newline="\n")
        nap = 'usleep() { echo "usleep $*" >> "$T/calls"; }' if usleep else "usleep() { return 127; }"
        script = f"""
. "$T/lib.sh"
DIR="$T/dir"; LOG="$DIR/ap.log"; STATE="$DIR/ap.state"; PROC="$T/proc"; SYS="$T/sys"
loaded() {{ grep -q "^$1 " "$T/modules" 2>/dev/null; }}
kill() {{ echo "kill $*" >> "$T/calls"; }}
sleep() {{ echo "sleep $*" >> "$T/calls"; }}
{nap}
ifconfig() {{ echo "ifconfig $*" >> "$T/calls"; }}
rmmod() {{ echo "rmmod $*" >> "$T/calls"; }}
: > "$T/calls"
{body}
"""
        env = dict(os.environ, T=str(self.root))
        subprocess.run([self.shell, "-c", script], check=True, timeout=30, env=env)
        return (self.root / "calls").read_text(encoding="utf-8").splitlines()

    def test_down_leaves_sony_wifi_alone(self) -> None:
        # Sony's Wi-Fi is on: bcmdhd loaded, no `owned`, its daemons running.
        self.proc(100, "wpa_supplicant")
        self.proc(101, "dhcpd")
        calls = self.run_ap("down", modules="bcmdhd 1 0 - Live 0x0\n")
        self.assertEqual([c for c in calls if c.split()[0] in ("kill", "ifconfig", "rmmod")], [])

    def test_stop_user_kills_only_our_pidfiles(self) -> None:
        self.proc(100, "wpa_supplicant")          # Sony's: no pidfile of ours
        self.proc(200, "wpa_supplicant")
        self.proc(300, "im.elf")                  # a stale dhcpd.pid, pid reused
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8", newline="\n")
        (d / "wpa.pid").write_text("200\n", encoding="utf-8", newline="\n")
        (d / "dhcpd.pid").write_text("300\n", encoding="utf-8", newline="\n")
        calls = self.run_ap("down", modules="bcmdhd 1 0 - Live 0x0\n")
        kills = [c for c in calls if c.startswith("kill")]
        self.assertEqual(kills, ["kill 200", "kill -9 200"])
        self.assertIn("ifconfig wlan0 down", calls)
        self.assertIn("rmmod bcmdhd", calls)
        self.assertFalse((d / "wpa.pid").exists())
        self.assertFalse((d / "dhcpd.pid").exists())

    def test_stop_user_pauses_once_for_both(self) -> None:
        # At OFF this runs on the camera's menu thread: one pause, not one
        # per daemon.
        self.proc(200, "wpa_supplicant")
        self.proc(201, "dhcpd")
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8", newline="\n")
        (d / "wpa.pid").write_text("200\n", encoding="utf-8", newline="\n")
        (d / "dhcpd.pid").write_text("201\n", encoding="utf-8", newline="\n")
        calls = self.run_ap("down", modules="")
        self.assertEqual([c for c in calls if c.startswith("sleep")], ["sleep 1"])
        self.assertEqual(sorted(c for c in calls if c.startswith("kill")),
                         ["kill -9 200", "kill -9 201", "kill 200", "kill 201"])

    def test_owned_kept_when_rmmod_fails(self) -> None:
        # rmmod failed: the driver still loaded is ours. Dropping `owned` would
        # make it look like Sony's Wi-Fi, and `up` would refuse until a restart.
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8", newline="\n")
        self.run_ap("down", modules="bcmdhd 1 0 - Live 0x0\n")
        self.assertTrue((d / "owned").exists())
        self.assertIn("rmmod_failed", (d / "ap.log").read_text(encoding="utf-8"))

    def test_owned_removed_when_modules_go(self) -> None:
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8", newline="\n")
        self.run_ap("""
rmmod() { echo "rmmod $*" >> "$T/calls"; grep -v "^$1 " "$T/modules" > "$T/m2"; mv "$T/m2" "$T/modules"; }
down""", modules="bcmdhd 1 0 - Live 0x0\nmmcioWrapper 1 0 - Live 0x0\n")
        self.assertFalse((d / "owned").exists())

    def test_waits_stay_bounded_without_usleep(self) -> None:
        # `up` waits 3 s for wlan0 and 5 s for the AP: 30 + 25 pauses with
        # usleep, and whole seconds (3 + 5) without it, never 30 + 25 s.
        calls = self.run_ap("retry_ms 3000 100 false; retry_ms 5000 200 false; true", usleep=False)
        self.assertEqual(calls, ["sleep 1"] * 8)
        calls = self.run_ap("retry_ms 3000 100 false; retry_ms 5000 200 false; true")
        self.assertEqual(calls, ["usleep 100000"] * 30 + ["usleep 200000"] * 25)
        calls = self.run_ap("retry_ms 3000 100 true")
        self.assertEqual(calls, [])

    def test_up_uses_the_bounded_waits(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("retry_ms 3000 100 wlan_present", text)
        self.assertIn("retry_ms 5000 200 ap_completed", text)
        self.assertIn("retry_ms 5000 200 ap_seen", text)
        self.assertNotIn("|| sleep 1; i=$((i+1))", text)

    TUNED = {
        "core/wmem_max": "1048576",
        "core/rmem_max": "1048576",
        "ipv4/tcp_wmem": "4096 131072 1048576",
        "ipv4/tcp_rmem": "4096 131072 1048576",
    }

    FAKE_WL = 'wl() { case "$*" in *bands*) echo "b a" ;; *chanspec) echo "36/80" ;; esac; }'

    def run_up(self, wpa_starts: bool, wpa_cli: str | None = None, wpa_log: str = "",
               operstate: str | None = None, wpa_pid: int = 400,
               net_dirs: tuple[str, ...] = ("core", "ipv4"), width: int = 80,
               wl: str | None = None, cfg_text: str | None = None,
               udhcpc_ip: str | None = None, busybox: str | None = None,
               action: str = "up") -> tuple[int, list[str]]:
        """`up`, its PATH holding only the host tools it needs: no `tee` (as
        on both cameras) and no `wpa_cli` unless `wpa_cli` names the state a
        fake one reports. The fake wpa_supplicant writes `wpa_log` to wpa.log;
        `operstate` is wlan0's; `net_dirs` are the /proc/sys/net folders;
        `width` goes to the config and `wl` replaces the fake `wl` function.
        `cfg_text` replaces the config; `udhcpc_ip` set adds a fake udhcpc
        (pid 500) that leases that address, "" one that never gets one.
        `busybox` set adds a fake BusyBox whose applet list is that text (no
        BusyBox otherwise). `action` "up_ap" runs `up` as that action does."""
        cfg = self.root / "dir" / "wifisync.cfg"
        cfg.write_text(cfg_text if cfg_text is not None else
                       f"ssid=T\npsk=testtest1\nchannel=36\nwidth={width}\n", encoding="utf-8", newline="\n")
        self.proc(400, "wpa_supplicant")
        bindir = self.root / "bin"
        bindir.mkdir()
        for tool in ("cat", "chmod", "grep", "mv", "rm"):
            # The system binary itself: a shell's PATH may start with a wrapper (an rm guard) that
            # re-execs the next `rm` on PATH, which here would be this wrapper again.
            found = shutil.which(tool, path=SYSTEM_BIN_PATH) or shutil.which(tool)
            assert found is not None, tool
            src = Path(found).as_posix()
            wrapper = bindir / tool
            check = RM_ONLY_IN_SANDBOX if tool == "rm" else ""
            wrapper.write_text(f'#!/bin/sh\n{check}exec "{src}" "$@"\n', encoding="utf-8", newline="\n")
            wrapper.chmod(0o755)
        if udhcpc_ip is not None:
            self.proc(500, "udhcpc")
            lease = f'echo {udhcpc_ip} > "$T/dir/sta.ip"' if udhcpc_ip else ":"
            fake = bindir / "udhcpc"
            fake.write_text(f'#!/bin/sh\necho "udhcpc" >> "$T/calls"\necho 500 > "$T/dir/udhcpc.pid"\n{lease}\n',
                            encoding="utf-8", newline="\n")
            fake.chmod(0o755)
        if busybox is not None:
            fake = bindir / "busybox"
            fake.write_text(f'#!/bin/sh\nif [ $# -eq 0 ]; then echo "Currently defined functions:"; echo "\t{busybox}"; exit 1; fi\n'
                            f'echo "busybox $1" >> "$T/calls"\n', encoding="utf-8", newline="\n")
            fake.chmod(0o755)
        if wpa_cli is not None:
            fake = bindir / "wpa_cli"
            fake.write_text(f'#!/bin/sh\necho "wpa_cli $*" >> "$T/calls"\necho "wpa_state={wpa_cli}"\n',
                            encoding="utf-8", newline="\n")
            fake.chmod(0o755)
        net = self.root / "sys" / "class" / "net" / "wlan0"
        net.mkdir(parents=True)
        if operstate is not None:
            (net / "operstate").write_text(operstate + "\n", encoding="utf-8", newline="\n")
        for d in net_dirs:
            (self.root / "proc" / "sys" / "net" / d).mkdir(parents=True)
        for key in self.TUNED:
            if key.split("/")[0] in net_dirs:
                (self.root / "proc" / "sys" / "net" / key).write_text("0\n", encoding="utf-8", newline="\n")
        (self.root / "wpa.log.in").write_text(wpa_log, encoding="utf-8", newline="\n")
        start = (f'echo {wpa_pid} > "$DIR/wpa.pid"; cat "$T/wpa.log.in" > "$DIR/wpa.log"'
                 if wpa_starts else "return 1")
        calls = self.run_ap(f"""
PATH="$(cd "$T/bin" && pwd)"
CFG="$DIR/wifisync.cfg"
BUSYBOX="$T/bin/busybox"
insmod() {{ echo "insmod $1" >> "$T/calls"; }}
route() {{ echo "route $*" >> "$T/calls"; }}
wlan_present() {{ true; }}
{wl or self.FAKE_WL}
wpa_supplicant() {{ echo "wpa_supplicant" >> "$T/calls"; {start}; }}
{"force_ap=1; " if action == "up_ap" else ""}up; echo "rc=$?" >> "$T/calls"
""")
        self.assertEqual([c for c in calls if c.startswith("rm_refused")], [])
        return int([c for c in calls if c.startswith("rc=")][-1][3:]), calls

    def test_sandbox_rm_refuses_paths_outside_the_test_tree(self) -> None:
        self.run_up(wpa_starts=True)
        inside = self.root / "dir" / "inside"
        inside.write_text("", encoding="utf-8")
        with tempfile.TemporaryDirectory() as other:
            outside = Path(other) / "outside"
            outside.write_text("", encoding="utf-8")
            for target in (str(outside), f"{self.root}/../{Path(other).name}/outside"):
                self.run_ap(f'"$T/bin/rm" -f "{target}" "$T/dir/inside" || true')
                self.assertTrue(outside.exists(), target)
                self.assertTrue(inside.exists(), target)
        self.run_ap('"$T/bin/rm" -f "$T/dir/inside"')
        self.assertFalse(inside.exists())

    def ap_log(self) -> str:
        return (self.root / "dir" / "ap.log").read_text(encoding="utf-8")

    def tuned(self) -> dict[str, str]:
        out = {}
        for key in self.TUNED:
            f = self.root / "proc" / "sys" / "net" / key
            if f.exists():
                out[key] = f.read_text(encoding="utf-8").strip()
        return out

    CONNECTED = ("wlan0: CTRL-EVENT-CONNECTED - Connection to 02:00:00:00:00:01 "
                 "completed (auth) [id=0 id_str=]\n")

    def test_up_with_wpa_cli_asks_it_as_before(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", operstate="dormant")
        self.assertEqual(rc, 0)
        self.assertEqual([c for c in calls if c.startswith("wpa_cli")],
                         [f"wpa_cli -p {self.root}/dir/ctrl -i wlan0 status"])
        self.assertNotIn("usleep 200000", calls)
        log = self.ap_log()
        self.assertNotIn("ap_not_completed", log)
        self.assertNotIn("no_wpa_cli", log)
        # The buffer sizes are written without `tee`, which neither camera has.
        self.assertEqual(self.tuned(), self.TUNED)

    def test_up_with_wpa_cli_still_logs_a_wait_that_ran_out(self) -> None:
        # Unchanged behaviour (a guard: it passes on the old script too).
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="SCANNING", operstate="up",
                                wpa_log=self.CONNECTED)
        self.assertEqual(rc, 0)
        self.assertEqual(calls.count("usleep 200000"), 25)
        self.assertEqual(len([c for c in calls if c.startswith("wpa_cli")]), 26)
        log = self.ap_log()
        self.assertIn("ap_not_completed", log)
        self.assertNotIn("no_wpa_cli", log)

    def test_up_without_wpa_cli_reads_the_supplicant_log(self) -> None:
        # ILCE-6400A: no wpa_cli. The AP's COMPLETED shows in wpa.log at once,
        # with no 5 s wait and no false ap_not_completed.
        rc, calls = self.run_up(wpa_starts=True, operstate="dormant", wpa_log=self.CONNECTED)
        self.assertEqual(rc, 0)
        self.assertNotIn("usleep 200000", calls)
        log = self.ap_log()
        self.assertNotIn("ap_not_completed", log)
        self.assertIn("no_wpa_cli: ap_completed (wpa_log)", log)

    def test_up_without_wpa_cli_reads_operstate(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, operstate="up")
        self.assertEqual(rc, 0)
        self.assertNotIn("usleep 200000", calls)
        log = self.ap_log()
        self.assertNotIn("ap_not_completed", log)
        self.assertIn("no_wpa_cli: ap_completed (operstate)", log)

    def test_up_without_wpa_cli_unconfirmed_is_not_a_failure(self) -> None:
        # Neither sign within the same 5 s as today: said as unconfirmed, the
        # AP still counts as up while our wpa_supplicant runs.
        rc, calls = self.run_up(wpa_starts=True, operstate="dormant")
        self.assertEqual(rc, 0)
        self.assertEqual(calls.count("usleep 200000"), 25)
        log = self.ap_log()
        self.assertNotIn("ap_not_completed", log)
        self.assertIn("no_wpa_cli: ap_unconfirmed (operstate dormant)", log)
        self.assertIn("up ok 36/80", log)

    def test_up_without_wpa_cli_needs_the_daemon_alive(self) -> None:
        # The log line alone is not enough: the wpa_supplicant that wrote it
        # died (its pid is gone), so nothing is confirmed and `up` fails.
        rc, calls = self.run_up(wpa_starts=True, operstate="up", wpa_log=self.CONNECTED,
                                wpa_pid=401)
        self.assertEqual(rc, 5)
        self.assertEqual(calls.count("usleep 200000"), 25)
        log = self.ap_log()
        self.assertNotIn("ap_not_completed", log)
        self.assertIn("no_wpa_cli: ap_unconfirmed (operstate up)", log)
        self.assertIn("wpa_not_running", log)

    def test_up_tunes_buffers_and_says_so(self) -> None:
        self.run_up(wpa_starts=True, operstate="up")
        self.assertEqual(self.tuned(), self.TUNED)
        self.assertIn("net_buffers core/wmem_max=applied core/rmem_max=applied "
                      "ipv4/tcp_wmem=applied ipv4/tcp_rmem=applied", self.ap_log())

    def test_up_says_which_tuning_was_not_applied(self) -> None:
        rc, _ = self.run_up(wpa_starts=True, operstate="up", net_dirs=("core",))
        self.assertEqual(rc, 0)
        self.assertEqual(self.tuned(), {k: v for k, v in self.TUNED.items() if k.startswith("core/")})
        self.assertIn("net_buffers core/wmem_max=applied core/rmem_max=applied "
                      "ipv4/tcp_wmem=not_applied ipv4/tcp_rmem=not_applied", self.ap_log())

    def test_up_starts_new_logs(self) -> None:
        # /tmp_bt is a 1 MiB tmpfs: each `up` keeps one previous ap.log and
        # wpa.log, never more.
        d = self.root / "dir"
        (d / "ap.log").write_text("old ap\n", encoding="utf-8", newline="\n")
        (d / "ap.log.1").write_text("older ap\n", encoding="utf-8", newline="\n")
        (d / "wpa.log").write_text("old wpa\n", encoding="utf-8", newline="\n")
        self.run_up(wpa_starts=True)
        self.assertEqual((d / "ap.log.1").read_text(encoding="utf-8"), "old ap\n")
        self.assertEqual((d / "wpa.log.1").read_text(encoding="utf-8"), "old wpa\n")
        self.assertNotIn("old ap", (d / "ap.log").read_text(encoding="utf-8"))

    def test_up_fails_without_wpa_supplicant(self) -> None:
        rc, _ = self.run_up(wpa_starts=False)
        self.assertEqual(rc, 5)
        self.assertIn("wpa_not_running", (self.root / "dir" / "ap.log").read_text(encoding="utf-8"))

    def test_up_succeeds_with_wpa_supplicant(self) -> None:
        rc, _ = self.run_up(wpa_starts=True)
        self.assertEqual(rc, 0)

    STA_CFG = "mode=sta\nsta_ssid=Home\nsta_psk=testtest1\nchannel=36\nwidth=80\n"

    def test_sta_association_that_never_completes_fails_fast(self) -> None:
        # Before: logged sta_not_completed after 15 s and went on, `up ok sta
        # ip=none` (rc 0). Now: 8 s, our daemons stopped, code 7 so the mod
        # brings the normal AP up instead.
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="SCANNING", cfg_text=self.STA_CFG, udhcpc_ip="")
        self.assertEqual(rc, 7)
        self.assertEqual(calls.count("usleep 300000"), 27)          # 8 s in 300 ms steps
        self.assertIn("kill 400", calls)                             # our wpa_supplicant stopped
        self.assertNotIn("udhcpc", calls)
        log = self.ap_log()
        self.assertIn("sta_failed association", log)
        self.assertNotIn("up ok", log)

    def test_sta_without_wpa_cli_unconfirmed_fails(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, operstate="dormant", cfg_text=self.STA_CFG, udhcpc_ip="")
        self.assertEqual(rc, 7)
        self.assertEqual(calls.count("usleep 300000"), 27)
        self.assertIn("sta_failed association (no_wpa_cli, operstate dormant)", self.ap_log())

    def test_sta_without_an_address_fails_and_stops_udhcpc(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", cfg_text=self.STA_CFG, udhcpc_ip="")
        self.assertEqual(rc, 8)
        self.assertIn("udhcpc", calls)
        # Joined at the first check: the 8 s the association did not use go
        # to the DHCP wait, 2 + 8 s in 200 ms steps.
        self.assertEqual(calls.count("usleep 300000"), 0)
        self.assertEqual(calls.count("usleep 200000"), 50)
        self.assertIn("kill 500", calls)                             # the DHCP client stopped too
        self.assertIn("kill 400", calls)
        self.assertIn("sta_failed no_ip", self.ap_log())
        self.assertFalse((self.root / "dir" / "udhcpc.pid").exists())

    def test_sta_dhcp_wait_gets_only_what_the_association_left(self) -> None:
        # wpa_cli says COMPLETED at its 20th question (19 pauses of 300 ms,
        # 5.7 s): the DHCP wait is 2 s + the 2.3 s left, 22 pauses of 200 ms.
        count = self.root / "wpa_cli.n"
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="SCANNING", cfg_text=self.STA_CFG, udhcpc_ip="")
        self.assertEqual(rc, 7)                                       # the plain fake never joins
        fake = self.root / "bin" / "wpa_cli"
        fake.write_text('#!/bin/sh\nn=$(cat "$T/wpa_cli.n" 2>/dev/null || echo 0); n=$((n + 1)); echo $n > "$T/wpa_cli.n"\n'
                        'if [ $n -ge 20 ]; then echo "wpa_state=COMPLETED"; else echo "wpa_state=SCANNING"; fi\n',
                        encoding="utf-8", newline="\n")
        (self.root / "calls").write_text("", encoding="utf-8")
        calls = self.run_ap("""
PATH="$(cd "$T/bin" && pwd)"
CFG="$DIR/wifisync.cfg"
BUSYBOX="$T/bin/busybox"
insmod() { :; }
route() { :; }
wlan_present() { true; }
""" + self.FAKE_WL + """
wpa_supplicant() { echo "wpa_supplicant" >> "$T/calls"; echo 400 > "$DIR/wpa.pid"; : > "$DIR/wpa.log"; }
up; echo "rc=$?" >> "$T/calls"
""")
        self.assertEqual(calls[-1], "rc=8")
        self.assertEqual(int(count.read_text().strip()), 20)
        self.assertEqual(calls.count("usleep 300000"), 19)
        self.assertEqual(calls.count("usleep 200000"), 22)

    def test_sta_without_a_dhcp_client_is_refused_before_anything_loads(self) -> None:
        # The ILCE-6400 2.00 (8.2.5.7): no udhcpc, BusyBox without the applet.
        # Code 9 at once (the mod brings the AP up), nothing loaded or started.
        for busybox in (None, "[, ash, cat, dhcpd, udhcpd, pump"):
            with self.subTest(busybox=busybox):
                self.tearDown()
                self.setUp()
                rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", cfg_text=self.STA_CFG,
                                        busybox=busybox)
                self.assertEqual(rc, 9)
                self.assertNotIn("wpa_supplicant", calls)
                self.assertFalse([c for c in calls if c.startswith(("usleep", "sleep", "kill"))], calls)
                self.assertIn("sta_failed no_dhcp_client (set static_ip)", self.ap_log())
                self.assertFalse((self.root / "dir" / "op_mode").exists())

    def test_sta_uses_busyboxs_udhcpc_applet(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", cfg_text=self.STA_CFG,
                                busybox="[, ash, udhcpc, udhcpd")
        self.assertEqual(rc, 8)                                      # the fake applet leases nothing
        self.assertIn("busybox udhcpc", calls)

    def test_sta_with_static_ip_needs_no_dhcp_client(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED",
                                cfg_text=self.STA_CFG + "static_ip=10.0.0.9\n")
        self.assertEqual(rc, 0)
        self.assertIn("up ok sta ip=10.0.0.9", self.ap_log())

    def test_sta_without_a_network_name_is_code_9(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED",
                                cfg_text="mode=sta\nchannel=36\nwidth=80\n", udhcpc_ip="10.0.0.5")
        self.assertEqual(rc, 9)
        self.assertNotIn("wpa_supplicant", calls)
        self.assertIn("sta_failed sta_ssid_missing", self.ap_log())

    def test_up_ap_brings_the_ap_up_whatever_the_config_says(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", cfg_text=self.STA_CFG,
                                udhcpc_ip="10.0.0.5", action="up_ap")
        self.assertEqual(rc, 0)
        self.assertNotIn("udhcpc", calls)
        self.assertIn("mode=ap", (self.root / "dir" / "ap.state").read_text(encoding="utf-8"))
        self.assertEqual((self.root / "dir" / "op_mode").read_text(encoding="utf-8").strip(), "ap")

    def test_sta_joined_with_an_address_is_up(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, wpa_cli="COMPLETED", cfg_text=self.STA_CFG,
                                udhcpc_ip="10.0.0.5")
        self.assertEqual(rc, 0)
        self.assertNotIn("kill 400", calls)
        self.assertIn("up ok sta ip=10.0.0.5", self.ap_log())
        self.assertIn("mode=sta", (self.root / "dir" / "ap.state").read_text(encoding="utf-8"))

    def test_sta_waits_fit_the_mods_cap(self) -> None:
        # The worst case of a STA `up` that fails, summed from the values in
        # the script: wlan0, association, udhcpc in the foreground (-t tries
        # of -T s before -b sends it to the background), the wait for its
        # address and the one 1 s stop pause. It must leave room for the
        # commands themselves (each wl, wpa_cli, insmod) inside the STA cap
        # the mod uses, and the AP `up` that follows a fallback must fit in
        # what is left of the 30 s.
        import re

        text = SCRIPT.read_text(encoding="utf-8")
        sta = text[text.index('  if [ "$mode" = sta ]; then\n    ifconfig'):text.index('say "up ok sta')]
        ap = text[text.index('say "up ok sta'):text.index('say "up ok $spec"')]
        wlan = int(re.search(r"retry_ms (\d+) \d+ wlan_present", text).group(1))
        assoc = [int(v) for v in re.findall(r"retry_ms (\d+) \d+ ap_(?:completed|seen)", sta)]
        self.assertEqual(len(set(assoc)), 1, assoc)
        tries = {(int(t), int(w)) for t, w in re.findall(r"udhcpc .*?-t (\d+) -T (\d+) .*?-b", sta)}
        self.assertEqual(len(tries), 1, tries)
        (t, w), = tries
        # The DHCP wait is its base plus what the association left unused:
        # in the worst case (association to the end) the base alone.
        dhcp_wait = int(re.search(r"dhcp_ms=\$\(\((\d+) \+ left\)\)", sta).group(1))
        self.assertIn('retry_ms "$dhcp_ms" 200 test -s "$DIR/sta.ip"', sta)
        self.assertIn('[ "$left" -gt 0 ] || left=0', sta)
        sta_worst = wlan + assoc[0] + t * w * 1000 + dhcp_wait + 1000
        mod = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        up_cap = int(re.search(r"#define WS_UP_CAP_MS\s+(\d+)u", mod).group(1))
        sta_cap = int(re.search(r"#define WS_STA_UP_CAP_MS\s+(\d+)u", mod).group(1))
        min_left = int(re.search(r"#define WS_FALLBACK_MIN_MS\s+(\d+)u", mod).group(1))
        self.assertEqual(up_cap, 30000)
        self.assertLessEqual(sta_worst, sta_cap - 4000, f"STA sleeps {sta_worst} ms, cap {sta_cap} ms")
        # The AP `up` after a fallback: wlan0 again (the driver is reloaded in
        # AP mode) and the AP wait, in what the STA attempt can leave.
        ap_wait = max(int(v) for v in re.findall(r"retry_ms (\d+) \d+ ap_(?:completed|seen)", ap))
        self.assertLessEqual(wlan + ap_wait, up_cap - sta_cap)
        self.assertLessEqual(min_left, up_cap - sta_cap)

    def bw_wl(self, cap: str = "0x7", set_while_up: bool = True, set_while_down: bool = True) -> str:
        """A `wl` like the chip's: every call recorded; `bw_cap 5g` answers
        the current cap (`cap` at first); a set is accepted while up only if
        `set_while_up`, after `down` only if `set_while_down`; `chanspec`
        reads back the width the driver would pick from that cap."""
        up_ok = "true" if set_while_up else "return 1"
        down_ok = "true" if set_while_down else "return 1"
        (self.root / "cap").write_text(cap + "\n", encoding="utf-8", newline="\n")
        return f"""wl() {{
  echo "wl $*" >> "$T/calls"
  case "$*" in
    *bands*) echo "b a" ;;
    *" bw_cap 5g") cat "$T/cap" ;;
    *" bw_cap 5g "*)
      if [ -f "$T/down" ]; then {down_ok}; else {up_ok}; fi
      echo "$5" > "$T/cap" ;;
    *" down") : > "$T/down" ;;
    *" up") rm -f "$T/down" ;;
    *" chanspec")
      case "$(cat "$T/cap")" in 0x1|0x01) echo "36" ;; 0x3|0x03) echo "36/40" ;; *) echo "36/80" ;; esac ;;
  esac
}}"""

    def wl_calls(self, calls: list[str]) -> list[str]:
        return [c for c in calls if c.startswith("wl ") and ("bw_cap" in c or c.endswith((" down", " up")))]

    def test_width_80_leaves_the_chips_bw_cap_alone(self) -> None:
        for cap in ("0x7", "0x07", "0xff"):
            with self.subTest(cap=cap):
                self.tearDown()
                self.setUp()
                rc, calls = self.run_up(wpa_starts=True, operstate="up", wl=self.bw_wl(cap))
                self.assertEqual(rc, 0)
                self.assertEqual(self.wl_calls(calls), ["wl -i wlan0 bw_cap 5g"])
                self.assertIn("bw_cap 5g " + ("0x7" if cap != "0xff" else "0xff"), self.ap_log())
                self.assertIn("chanspec now 36/80", self.ap_log())

    def test_width_80_without_a_bw_cap_answer_changes_nothing(self) -> None:
        rc, _ = self.run_up(wpa_starts=True, operstate="up")
        self.assertEqual(rc, 0)
        self.assertIn("bw_cap 5g unknown", self.ap_log())
        self.assertIn("chanspec now 36/80", self.ap_log())
        self.assertIn("up ok 36/80", self.ap_log())

    def test_width_40_narrows_bw_cap_before_the_ap_starts(self) -> None:
        # The driver picks the AP's width from bw_cap when wpa_supplicant
        # starts the AP: bw_cap must be narrowed before that, and before the
        # chanspec of the requested width.
        rc, calls = self.run_up(wpa_starts=True, operstate="up", width=40, wl=self.bw_wl())
        self.assertEqual(rc, 0)
        self.assertEqual(self.wl_calls(calls), ["wl -i wlan0 bw_cap 5g", "wl -i wlan0 bw_cap 5g 0x3"])
        i = calls.index("wl -i wlan0 bw_cap 5g 0x3")
        self.assertLess(i, calls.index("wl -i wlan0 chanspec 36/40"))
        self.assertLess(i, calls.index("wpa_supplicant"))
        # The read back is the last `chanspec`, after the AP started.
        last = len(calls) - 1 - calls[::-1].index("wl -i wlan0 chanspec")
        self.assertGreater(last, calls.index("wpa_supplicant"))
        log = self.ap_log()
        self.assertIn("bw_cap 5g 0x7 to 0x3", log)
        self.assertIn("chanspec now 36/40", log)
        self.assertIn("up ok 36/40", log)

    def test_width_20_narrows_bw_cap_to_20(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, operstate="up", width=20, wl=self.bw_wl())
        self.assertEqual(rc, 0)
        self.assertIn("wl -i wlan0 bw_cap 5g 0x1", calls)
        self.assertIn("bw_cap 5g 0x7 to 0x1", self.ap_log())
        self.assertIn("chanspec now 36\n", self.ap_log())

    def test_bw_cap_refused_while_up_is_set_down_then_up(self) -> None:
        rc, calls = self.run_up(wpa_starts=True, operstate="up", width=40,
                                wl=self.bw_wl(set_while_up=False))
        self.assertEqual(rc, 0)
        self.assertEqual(self.wl_calls(calls), [
            "wl -i wlan0 bw_cap 5g", "wl -i wlan0 bw_cap 5g 0x3", "wl -i wlan0 down",
            "wl -i wlan0 bw_cap 5g 0x3", "wl -i wlan0 up"])
        self.assertLess(calls.index("wl -i wlan0 up"), calls.index("wpa_supplicant"))
        self.assertIn("bw_cap 5g 0x7 to 0x3", self.ap_log())
        self.assertIn("chanspec now 36/40", self.ap_log())

    def test_bw_cap_refused_even_down_brings_the_chip_back_up(self) -> None:
        # The AP still starts, at the width the driver picks, and says so.
        rc, calls = self.run_up(wpa_starts=True, operstate="up", width=40,
                                wl=self.bw_wl(set_while_up=False, set_while_down=False))
        self.assertEqual(rc, 0)
        self.assertEqual(self.wl_calls(calls)[-2:], ["wl -i wlan0 bw_cap 5g 0x3", "wl -i wlan0 up"])
        log = self.ap_log()
        self.assertIn("bw_cap_failed 0x7 0x3", log)
        self.assertIn("chanspec now 36/80", log)

    def test_width_80_undoes_a_narrowing_left_by_an_earlier_up(self) -> None:
        # The modules stayed loaded (an rmmod that failed): the chip still
        # holds our 40 MHz cap.
        rc, calls = self.run_up(wpa_starts=True, operstate="up", wl=self.bw_wl("0x3"))
        self.assertEqual(rc, 0)
        self.assertIn("wl -i wlan0 bw_cap 5g 0x7", calls)
        self.assertIn("bw_cap 5g 0x3 to 0x7", self.ap_log())
        self.assertIn("chanspec now 36/80", self.ap_log())
    def run_up_load(self, kmods: tuple[str, ...] = ("wlanIrq", "compat", "cfg80211", "mmc_core", "mmcioWrapper",
                                                   "bcmdhd"),
                    radio: tuple[str, ...] = ("high/bcm4339_H_14.txt",), nvram: str | None = None,
                    wlan_up: bool = False, modules: str = "") -> tuple[int, list[str]]:
        """`up` from a camera whose driver is not loaded: $KMOD holds `kmods`, $NVRAM the
        `radio` files; insmod is recorded and bcmdhd's brings wlan0 up."""
        cfg = self.root / "dir" / "wifisync.cfg"
        cfg.write_text("ssid=T\npsk=testtest1\nchannel=36\nwidth=80\n" +
                       (f"nvram={nvram}\n" if nvram is not None else ""), encoding="utf-8")
        self.proc(400, "wpa_supplicant")
        kdir = self.root / "kmod"
        kdir.mkdir()
        for m in kmods:
            (kdir / f"{m}.ko").write_text("", encoding="utf-8")
        for r in radio:
            f = self.root / "nvram" / r
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text("", encoding="utf-8")
        if wlan_up:
            (self.root / "wlan0_up").write_text("", encoding="utf-8")
        calls = self.run_ap("""
CFG="$DIR/wifisync.cfg"; KMOD="$T/kmod"; NVRAM="$T/nvram"
insmod() { echo "insmod $*" >> "$T/calls"; case "$1" in *bcmdhd.ko) : > "$T/wlan0_up" ;; esac; }
wlan_present() { [ -f "$T/wlan0_up" ]; }
wl() { case "$*" in *bands*) echo "b a" ;; *chanspec) echo "36/80" ;; esac; }
wpa_supplicant() { echo 400 > "$DIR/wpa.pid"; echo CTRL-EVENT-CONNECTED > "$DIR/wpa.log"; }
type() { return 1; }
up; echo "rc=$?" >> "$T/calls"
""", modules=modules)
        return int([c for c in calls if c.startswith("rc=")][-1][3:]), calls

    def insmods(self, calls: list[str]) -> list[str]:
        return [c.split()[1].rsplit("/", 1)[-1] for c in calls if c.startswith("insmod")]

    def test_up_takes_the_first_radio_file_of_the_6400_layout(self) -> None:
        rc, calls = self.run_up_load(radio=("high/bcm4339_H_14.txt", "2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt"))
        self.assertEqual(rc, 0)
        self.assertEqual(self.insmods(calls), ["wlanIrq.ko", "compat.ko", "cfg80211.ko", "mmc_core.ko",
                                               "mmcioWrapper.ko", "bcmdhd.ko"])
        bcm = [c for c in calls if "bcmdhd.ko" in c][0]
        self.assertIn(f"nvram_path={self.root}/nvram/high/bcm4339_H_14.txt op_mode=2", bcm)
        self.assertIn("nvram high/bcm4339_H_14.txt", self.ap_log())

    def test_up_takes_the_7c_radio_file_name(self) -> None:
        # ILCE-7C, ZV-E10, ILCE-6700: no high/ folder, the same settings under another name.
        rc, calls = self.run_up_load(radio=("2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt",
                                            "2_4GHz_low_5GHz_low/bcm4339_L_L_14.txt"))
        self.assertEqual(rc, 0)
        bcm = [c for c in calls if "bcmdhd.ko" in c][0]
        self.assertIn("nvram_path=" + str(self.root) + "/nvram/2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt", bcm)
        self.assertIn("nvram 2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt", self.ap_log())

    def test_up_without_a_radio_file_loads_nothing(self) -> None:
        rc, calls = self.run_up_load(radio=("2_4GHz_low_5GHz_low/bcm4339_L_L_14.txt",))
        self.assertEqual(rc, 6)
        self.assertEqual(self.insmods(calls), [])
        self.assertIn("nvram_none", self.ap_log())
        self.assertFalse((self.root / "dir" / "owned").exists())

    def test_up_with_nvram_given_uses_it_or_refuses(self) -> None:
        rc, calls = self.run_up_load(radio=("high/bcm4339_H_14.txt", "custom/mine.txt"), nvram="custom/mine.txt")
        self.assertEqual(rc, 0)
        self.assertIn("/nvram/custom/mine.txt op_mode=2", [c for c in calls if "bcmdhd.ko" in c][0])

    def test_up_with_a_missing_nvram_given_refuses(self) -> None:
        # Named by the owner (or the profile): never replaced by a default.
        rc, calls = self.run_up_load(radio=("high/bcm4339_H_14.txt",), nvram="high/bcm4339_H_99.txt")
        self.assertEqual(rc, 6)
        self.assertEqual(self.insmods(calls), [])
        self.assertIn("nvram_missing high/bcm4339_H_99.txt", self.ap_log())
        self.assertFalse((self.root / "dir" / "owned").exists())

    def test_up_skips_optional_modules_without_a_file(self) -> None:
        # ILCE-6700: no compat.ko, no cfg80211.ko.
        rc, calls = self.run_up_load(kmods=("wlanIrq", "mmc_core", "mmcioWrapper", "bcmdhd"))
        self.assertEqual(rc, 0)
        self.assertEqual(self.insmods(calls), ["wlanIrq.ko", "mmc_core.ko", "mmcioWrapper.ko", "bcmdhd.ko"])
        log = self.ap_log()
        self.assertIn("module_absent compat", log)
        self.assertIn("module_absent cfg80211", log)

    def test_up_refuses_a_missing_required_module(self) -> None:
        rc, calls = self.run_up_load(kmods=("wlanIrq", "compat", "cfg80211", "mmcioWrapper", "bcmdhd"))
        self.assertEqual(rc, 1)
        self.assertEqual(self.insmods(calls), ["wlanIrq.ko", "compat.ko", "cfg80211.ko"])
        self.assertIn("module_missing mmc_core", self.ap_log())

    def test_up_keeps_a_loaded_module_without_its_file(self) -> None:
        rc, calls = self.run_up_load(kmods=("wlanIrq", "mmc_core", "mmcioWrapper", "bcmdhd"),
                                     modules="compat 1 0 - Live 0x0\ncfg80211 1 0 - Live 0x0\n")
        self.assertEqual(rc, 0)
        self.assertNotIn("module_absent", self.ap_log())
        self.assertNotIn("compat.ko", " ".join(calls))

    def test_up_with_wlan0_present_needs_no_radio_file(self) -> None:
        rc, calls = self.run_up_load(radio=(), wlan_up=True)
        self.assertEqual(rc, 0)
        self.assertEqual(self.insmods(calls), [])
        self.assertNotIn("nvram", self.ap_log())

    def test_standby_and_active_report_wl_failure(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('standby) (wl -i "$IFACE" PM 2 || wl -i "$IFACE" pm 2 || true) >/dev/null 2>&1; set_state STANDBY ;;', text)
        self.assertIn('active) (wl -i "$IFACE" PM 0 || wl -i "$IFACE" pm 0 || true) >/dev/null 2>&1; wl -i "$IFACE" ampdu_rts 0 >/dev/null 2>&1 || true; wl -i "$IFACE" mpc 0 >/dev/null 2>&1 || true; set_state ACTIVE ;;', text)


class WifiSyncApEmbeddedBehaviourTest(WifiSyncApBehaviourTest):
    """The same behaviour, run on the copy the build embeds in the mod
    (tools/research/wifisync_embed.py leaves out comments and indentation)."""

    def script_text(self) -> str:
        from tools.research.wifisync_embed import strip_script
        return strip_script(SCRIPT.read_text(encoding="utf-8"))


class WifiSyncEmbedTest(unittest.TestCase):
    def test_embedded_copy_keeps_every_command_line(self) -> None:
        from tools.research.wifisync_embed import strip_script
        text = SCRIPT.read_text(encoding="utf-8")
        stripped = strip_script(text)
        kept = [l.strip() for l in text.splitlines()[1:] if l.strip() and not l.strip().startswith("#")]
        self.assertEqual(stripped.splitlines(), ["#!/bin/sh"] + kept)
        self.assertLess(len(stripped), len(text))
        shell = shutil.which("sh")
        if shell:
            subprocess.run([shell, "-n"], input=stripped.encode(), check=True, timeout=30)

    def test_strip_refuses_a_multiline_string(self) -> None:
        from tools.research.wifisync_embed import strip_script
        with self.assertRaises(ValueError):
            strip_script("#!/bin/sh\necho 'a\n  b'\n")
        self.assertEqual(strip_script("#!/bin/sh\n  # c\n\n  echo '#x' # y\n"), "#!/bin/sh\necho '#x' # y\n")


if __name__ == "__main__":
    unittest.main()
