# WiFiSync: camera-side design and verified contracts

Status: camera-side implementation complete for Phases 0–2 **offline**. On
hardware there are owner's observations only, on one ILCE-6400 `8.2.5.7`: test
builds brought the AP up on 36/80, and the package `3d9e46b3` synced photos (a
RAW+JPG burst in full) and resumed after a power-save sleep, without `/status`
or log lines; later builds (`09e59195`, `291add7a`) ran there too. This
revision's committed package has not run on a camera; a `build_wsl.sh` build
of this revision (`4b582710`) ran on one ILCE-6400 2.00 `8.2.6.0` on
2026-12-10, with the AP on channel 36 at 20 MHz and photos synced
([mod README](../mods/wifisync/README.md)). The measured Phase 1/2
gates below remain open and are the next supervised session. The Android
application is a separate workstream.

Related: [mod README](../mods/wifisync/README.md),
[evidence E0698](evidence/0698-wifisync-camera-side-mod.md),
[BCM4339 baseline](evidence/0406-bcm4339-wifi-bt-tuning-surface-readonly.md),
[CLM parse](evidence/0408-clm-blob-and-wlan-baseline.md),
[native Fsys contracts](evidence/0220-native-filesystem-contracts-and-live-volume-table.md).

## 1. What was built

```text
im.elf (ILCE-6400 2.00)
├── WiFiSync.mod (SMOD v2, 200,152 B, 589,824 B bss, no hook record, 10 camera profiles)
│   ├── ConPutWriteStill hook ──► capture counter + timestamp (O(1))
│   ├── HTTP :8765 ◄── worker thread (SYS_clone, 64 KiB mmap stack)
│   │     ├── /status /events /manifest /file /ack /preview
│   │     ├── card catalog: /catalog /cpreview /cfile /cinfo (by DCF folder and name)
│   │     └── Fsys_Open/Read/Close/Stat/FindFirst/FindNext (read-only, identity-checked)
│   ├── discovery: DSC0<index>.ARW/JPG probe, Smart Single-Best
│   └── AP control: WL_REG_ON GPIO ioctl + /tmp_bt/wifisync/ap.sh
└── bcmdhd + wpa_supplicant (AP mode) + dhcpd  → 192.168.122.1/24
```

All writable state lives in the loader-allocated bss (`struct ws_mod_state`,
311,560 bytes: `ws_server` with its 1,250-byte delivered bitmap + 256 KiB
streaming buffer + Fsys table + flags; page-aligned for the loader).
Nothing is allocated from `im.elf`'s heap. The worker stack is a separate
64 KiB `mmap2`.

## 2. Phase 0 contracts (offline, `tools/research/wifisync_contracts.py`)

22 assertions pass; the manifest is `artifacts/analysis/wifisync-contracts/manifest.json`.

| Contract                       | Value                                                                                                                     | How it was verified  |
| ------------------------------ | ------------------------------------------------------------------------------------------------------------------------- | -------------------- |
| `libmpr.so` identity           | size 12,740,352; FNV-1a(first 4 KiB) `0x7a4ed0d1`                                                                         | file read + hash     |
| `libInfraFsys.so` identity     | size 411,548; FNV-1a(first 4 KiB) `0x61e41f02`                                                                            | file read + hash     |
| `MprMonCtrl::ConPutWriteStill` | `libmpr.so + 0x008791a4` (Thumb `0x008791a5`); reference VA `0x079bd1a4`; 12-byte prologue `2de9f041 0d46 00af 0446 4049` | symbol table + bytes |
| Hook replay                    | first 8 bytes are `mov`-only and PC-independent; resume at `+8` keeps the PC-relative `ldr r1,[pc,#0x100]` valid          | instruction decode   |
| `Fsys_Open` read flag          | bit 0; `tst r6,#3` + `orreq r6,#1`; handle attribute 3 for read                                                           | instruction decode   |
| `Fsys_Open` create flag        | bit 2 (`and r2,lr,#4` branch)                                                                                             | instruction decode   |
| `Fsys_Read`                    | bytes from `PrFILE_fread`; handle must carry attr bits 1+2                                                                | instruction decode   |
| `Fsys_Stat`                    | calls `PrFILE_fstat`; `PFFILE_GetStat` stores the 64-bit size at `[r1]`, attribute at `+0x1d`                             | instruction decode   |
| AP tool surface                | `wpa_supplicant`, `dhcpd`, `wl`, `iperf`, `iw` present                                                                    | file inventory       |
| 5 GHz front end                | NVRAM `aa5g=1`; CLM DATA present                                                                                          | NVRAM/CLM parse      |
| BLE surface                    | `bin/bsa_server` present (identity recorded, no GATT contract claimed)                                                    | file inventory       |

The mod re-checks all identities at ON: file sizes, first-4-KiB FNV and the exact
function prologues. Any mismatch logs `*_refused` and leaves the mod OFF.

## 3. Capture hook

`ConPutWriteStill` is a monitor callback the camera calls when a still write
completes. The package has no SMOD hook record: at ON the mod itself replaces
its first 12 bytes, at the offset of the camera profile in use, with a Thumb
jump into that profile's trampoline (`ws_capture_hook_<n>` in
`wifisync_hook.S`), and OFF puts the original bytes back
([README, Camera profiles](../mods/wifisync/README.md#camera-profiles)). The
trampoline:

1. saves `r0-r3,r12,lr`,
2. calls `ws_hook_note()` (`capture_count++`, `last_capture_ms = now`, `events++`),
3. replays `push.w {r4-r8,lr}` / `mov r5,r1` / `add r7,sp,#0` / `mov r4,r0`, and
   loads into `r1` the word that the PC-relative `ldr r1,[pc,#0x100]` reads, from
   the running `libmpr.so` (through the word's address, at `+0x10C`),
4. resumes at `+0x0C`.

The hook carries no file name; discovery is driven by the counter plus the
bounded `Fsys_Stat` probe. `Cb_WriteStill` is a monitor record of entry IDs and
still-file types, not a path, so the mod does not interpret its layout.

### 3.1 Without the hook: card watcher

`capture_hook=off` in `wifisync.cfg`, or a camera profile whose capture site
the trampolines cannot replay, runs the card watcher instead
([README, Card watcher](../mods/wifisync/README.md#card-watcher-no-capture-hook)).
The hook gave three things; each has a replacement in the core:

| The hook gave                                                                     | Card watcher                                                                                                                                                                 |
| --------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| a 300 ms quiet window after the camera's write, then a probe                      | a new stem is offered once the sizes of its two names have not changed for 0.8 s (2 s for a `.JPG` alone, whose `.ARW` may still come); until then only `Fsys_Stat`, no open |
| the resync behind the mark after a capture                                        | the same `probe_back` stems every 30 s                                                                                                                                       |
| a rediscovery of the DCF folder after a capture with no file found (no `folder=`) | a walk of `A:/DCIM` every 30 s; a new folder is followed once nothing of the old one is left to fetch                                                                        |

Its waits share the scan's 150 ms slice and its probe budget. On one ILCE-6400
`8.2.5.7` (the universal test build `291add7a`, 2026-12-04) photos arrived about
10 s after the shot (owner's observation); cost and battery not measured.

### 3.2 Universal mode: the mod finds its addresses itself

The same package also resolves its addresses at ON from the running camera
([README, Universal mode](../mods/wifisync/README.md#universal-mode)).
`on_prepare()` reads first and writes nothing until it has decided:

- **Resolver** (`wifisync_resolver.c`): `ConPutWriteStill` and the six Fsys
  entries by name in the mapped libraries, each checked against a masked
  signature (Fsys family A or B, never a mix). Bounds-checked reads of
  `/proc/self/maps` mappings only. `tools/fw_profiles` is the referee: on every
  cached firmware set the resolver gives its values
  (`tools/research/wifisync_resolver_check.py`).
- **Suspend writer**: the `/sys/power/state` writer of `im.elf` by its unique
  string, the load of it and the GOT words of `open` and `close` (lazy stub, libc
  or libpthread; any other word, another mod's hook for one, is a refusal).
- **`resolver=shadow`** (default): the camera profile decides as before; any
  difference refuses ON with nothing written. **`resolver=decide`**: the
  resolver's addresses are used, the capture hook through one generic
  trampoline (`wifisync_trampoline.c`, no library address in the package), the
  profile is only compared.
- **Wi-Fi power pin** (`wifisync_pin.c`): read the way Sony reads it, two
  `Backup_read_4Byte` calls on the menu thread, once per ON, last of the reads,
  and compared with the profile's.
- **Trust** (`wifisync_trust.c`): `(body code, build)` against a short validated
  list. Unknown: a dry run (everything read and logged, nothing written, ON
  refused), or with `allow_untested=1` the card watcher only (no code patch, no
  GOT word).

## 4. Transfer thread and I/O

- One `SYS_clone` thread (`CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM`) with a
  64 KiB `mmap2` stack. It is the only long-running thread. `ap.sh` is forked
  as a brief `/bin/sh` helper from the UI thread at ON (`up`) and OFF (`down`),
  and from this worker for STANDBY and ACTIVE (`standby`, `active`, or `down`
  with deep standby); every call is capped (see the mod README).
- The HTTP accept loop uses `poll(200 ms)`. Between requests, and between
  `/events` long-poll slices, the same thread runs `ws_scan` (1 s cadence),
  `ws_crc_step` and `ws_power_tick`. This keeps a single Fsys user on the hot
  path and makes `/events` wake on a real queue change without a second thread.
- Fsys calls are read-only, one file at a time: `open → read chunks → close`.
  Range resume is implemented by reading and discarding the prefix (no
  `Fsys_Seek`; its argument layout is not qualified). When the CRC is not
  known yet, that same read feeds the CRC, and the streamed bytes complete it:
  a resume reads the file once, and answers `X-CRC32: pending`.
- The worker logs the inherited class and priority (`worker_sched`, `worker_sched_prio`),
  requests `SCHED_OTHER` and nice 0, then logs the observed policy (`worker_sched_now`).
  Long loops yield for 2 ms after 50 ms of work or 1 MiB read (`WS_YIELD_MS`,
  `WS_YIELD_BYTES`). Streaming, Range skips, CRC passes and `/preview` stop on
  client disconnect or OFF.
- `/preview/<seq>` uses the same single open/read/close pass: the first
  64 KiB of the `.ARW` go into the streaming buffer, `ws_preview_find()` walks
  at most 8 IFDs of at most 256 entries with every offset bounded by the
  buffer and the file size, then the chosen JPEG (IFD0's pair first) is
  skipped to and streamed. The choice rule and error codes are in the mod
  README.
- CRC-32 is slice-by-4 with four runtime-built tables in bss; it is computed
  once per file (during the first `/file` stream that reaches the end of the
  file, or by an `/ack` carrying a CRC before that) and cached in the queue
  record.
  The camera timing target (< 80 ms for 24 MB) is **not** measured; only the
  host correctness is proven.

### Card catalog (`/catalog`, `/cpreview`, `/cfile`, `/cinfo`)

The phone needs to see every photo of the card and fetch one by name, which the
send queue (1,024 records, forgotten at power-off, filled only by the scan)
cannot give. The catalog is a second, read-only view beside it; the mod README
has the routes, their JSON and their limits. Design choices:

- **Directory listings only.** A page is built from `Fsys_FindFirst`/`FindNext`
  walks: name, size, the FAT write date and time and the attribute byte are in
  the find information block Sony's Fsys fills (`+0x08`, `+0x14`, `+0x16`,
  `+0x26`; read in the three `libInfraFsys.so` builds the profiles use: the
  helper `PrFILE_fsfirst` and `PrFILE_fsnext` share copies them from PrFILE's
  DTA, which PrFILE fills from the directory entry). No file is opened to make
  a page.
- **Nothing kept between requests.** Fsys gives entries in directory order, and
  a walk's state lives in a stack buffer that must not outlive the call (the
  loader zeroes the mod's state at ON). So each page walks the folders it needs
  whole and keeps the `limit` smallest names after the cursor in a heap in the
  streaming buffer (O(n log limit) for n entries, any directory order). A cut
  walk is never used in part, as for the folder listings.
- **Bounded like the listings.** 5 ms of sleep after each 50 ms of walking, 6 s
  for all the walks of one request (`503 busy` when not even one folder could
  be walked whole), 12,000 entries a walk; the worker's maintenance runs after
  each request, so the new-capture scan is never more than one page behind.
- **By-name routes share the queue routes' code.** `/file/<seq>` and
  `/cfile/<folder>/<name>` stream through one by-path function (Range, size,
  CRC computed in the same pass), `/preview/<seq>` and `/cpreview` through
  another (an `.ARW`'s TIFF from byte 0, a `.JPG`'s EXIF APP1 TIFF). A request's
  name is checked (DCF folder, DCF name, 21 characters, nothing else) before
  any Fsys call. CRCs computed by `/cfile` streams are kept in 16 slots for
  `/cinfo`.
- **A card that cannot be read is not an empty card.** Only Fsys's "no (more)
  entry" code (2, read statically in `libInfraFsys.so` `8.2.5.7`) ends a
  catalog walk or says a folder is absent; any other code (drive not mounted,
  drive state bits, PrFILE errors) cuts it, so the phone gets `503 busy`
  instead of `200` with no file and `done` true. The queue's listings keep
  their old rule (any code ends the folder): changing what ON and the folder
  listings do with a card in that state is a separate decision. `walk_end`
  logs the code of the first folder end once per ON, for a camera to confirm.
- **A page stops for a client that left.** Its walks ask the connection every
  128 entries and between folders, as a stream asks between reads.
- **A kept CRC follows the file, not its name.** It is stored with the file's
  size and a change stamp (its creation and write dates and times from
  `Fsys_Stat`, which hands its buffer to `PrFILE_fstat`), taken before the
  read and checked again after it; `?crc=1` always reads the file.
- **No passphrase lock on the catalog (the owner's choice).** With a published
  passphrase (`weak_passphrase` in `/status`, logged at ON) anyone nearby can
  join the AP, then list and fetch every photo of the card, as they can fetch
  and acknowledge the queue's. Nothing is refused; a `psk` of the owner's keeps
  others off the AP.

## 5. Smart Single-Best and dedup

- Per stem: `.ARW` wins if present; otherwise `.JPG`.
- A late `.ARW` marks a queued `.JPG` of the same stem as superseded
  (`ready=0`); `/manifest` and `/file` skip it and `ws_queue_ack` advances the
  watermark past it.
- A growth in an already queued file updates its size and re-arms the CRC.
- `/ack` is per file and idempotent; a size/CRC mismatch returns `409` and
  records nothing. The client acks only after `fsync` + atomic rename. The
  record is marked `done`; the watermark moves over the contiguous run of
  `done` or superseded records from the bottom, so an out-of-order ack never
  passes an older pending record, and an in-order client sees the cumulative
  watermark of before. `/status` reports `ack_mode:"per_file"`,
  `acked_ahead` and `ring_free`.
- Each accepted `/ack` also sets the stem's bit in a 1,250-byte delivered
  bitmap (DCF stems 0..9999); so does a duplicate `/ack` of a record the
  watermark passed, when the ring still holds it and the size matches. OFF
  saves it to `/tmp_bt/wifisync/delivered.bin` (magic, FNV-1a key of the
  folder and the effective prefix, bitmap, CRC-32; 1,262 bytes). ON hands the
  saved highest acknowledged seq, the highest acknowledged stem (the legacy
  `acked_index` floor) and the record to `ws_restore()`: with
  `folder=` a valid record replaces the `acked_index` high-water mark as the
  skip rule, so a photo is skipped only if the phone acknowledged that photo
  (B17); without `folder=` the "new photos only" floor still applies.
- Photos the full queue refused during the first sweep are walked by a
  separate backfill cursor behind the watch window, after the window has been
  offered each free slot.
- The first sweep uses the floor of the ON, not one raised by acks during it.
  A folder listing of 1,000 entries or more is checked once it has served:
  each stem up to its highest that it did not name is probed once, last
  (see the mod README, "Card listings").

## 6. Power state machine

```text
OFF --(menu ON + AP up)--> ACTIVE --(idle_sec, empty queue)--> STANDBY
STANDBY --(capture or request)--> ACTIVE
any --(menu OFF / shutdown)--> OFF
```

`standby=low`: `wl pm 2`, AP stays associated (wake < 200 ms claimed by the
plan; not measured). `standby=deep`: AP down + WL_REG_ON low, which is only
useful once the Phase 2.5 BLE wake exists; the phone currently has to retry, so
`low` is the default. On a body without the suspend hook neither `wl pm` call
is made (the AP stays at full power): see the mod README, "Without the suspend
hook".

## 7. Safety boundaries

- No bulk physical reads, no flash reads/writes, no SD mount. `/dev/mem` only
  for the Live ISP routes on the ILCE-6400 2.00 `8.2.6.0`: `/isp/status` reads,
  `/isp/matrix` and `/isp/reset` write only with `isp_write=1`. Never on
  `8.2.5.7` or any other build.
- WL_REG_ON uses `/dev/gpio` ioctl `0xC0104702` on the pin decided at ON (the camera
  profile's, compared with the one Sony's backup service gives; group 9, bit 18 on the
  ILCE-6400; mode 9 = high, 17 = low), the same contract as the physically verified
  `custom_os/launcher/wlan_gpio.c`; the mod does not use the helper binary. With no
  pin decided, nothing is driven.
- Only `/tmp_bt/wifisync/` is written (script, config mirror, log, state,
  leases, pid files, wpa config), except the station settings overlay
  (`A:/mods/ws_sta.cfg`, else `A:/ws_sta.cfg`) that `POST /config` and BLE
  provisioning write through Fsys. Otherwise the card is only read, via Fsys
  (`A:/mods/wifisync.cfg`, optional `A:/mods/wifisync_ap.sh`, the photos).
- `bcmdhd` is unloaded on OFF only when the mod created `/tmp_bt/wifisync/owned`;
  a Sony-owned Wi-Fi session makes `up` refuse with `busy Sony WiFi ON`.
- The 5 GHz band gate: if `wl bands` has no `a`, the script logs
  `5g_unavailable` and returns failure unless `allow_2g=1`.

## 8. Verification receipts

| Suite                                                                                                                                                                                             | Result                                                                                                        | Artifact                                                                                                         |
| ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------- |
| Core assertions (x86-64)                                                                                                                                                                          | 575/575 (567 portable + 8 host-only)                                                                          | `mods/wifisync/test_checks_host.c` output                                                                        |
| Camera clock unit (host, synthetic, no firmware; library paths on the real ILCE-6400 maps lines)                                                                                                  | 85/85                                                                                                         | `mods/wifisync/test_camclk_host.c` output                                                                        |
| Unicorn Cortex-A5 Thumb + packaging + every camera profile against its firmware files                                                                                                             | 924/924 (the files of the nine profiles)                                                                      | `artifacts/tests/wifisync-unicorn/receipt.json`                                                                  |
| Host protocol matrix (TCP, Range, CRC, SHA-256, ack, events, burst, OFF/ON, `/preview`, the card catalog and its guards, the card watcher, progress fields, cfg parsing, the camera clock routes) | 265/265                                                                                                       | `artifacts/tests/wifisync-host-matrix/receipt.json`                                                              |
| Adapter host shim (`wifisync_mod.c` itself, Linux)                                                                                                                                                | 294/294                                                                                                       | `tests/test_wifisync_adapter_shim.py`                                                                            |
| Phase 0 contracts (not re-run for this revision: needs the extracted firmware)                                                                                                                    | 22/22                                                                                                         | `artifacts/analysis/wifisync-contracts/manifest.json`                                                            |
| Script/config guard and `ap.sh` behaviour tests                                                                                                                                                   | 52/52                                                                                                         | `tests/test_wifisync_scripts.py`                                                                                 |
| Contract unittest (needs the extracted firmware; not re-run for this revision)                                                                                                                    | 6/6                                                                                                           | `tests/test_wifisync_contracts.py`                                                                               |
| Resolver against `tools/fw_profiles`, host self-test, Unicorn                                                                                                                                     | self-test 395/395 (ASan, UBSan, fuzzing); 0 differing from tools/fw_profiles on nine sets; Unicorn 507 checks | `tests/test_wifisync_resolver.py`, `artifacts/tests/wifisync-resolver/receipt.json`                              |
| Wi-Fi pin (host, Unicorn), trust (host), generic trampoline (host, Unicorn)                                                                                                                       | pin host 95/95, pin Unicorn 310; trust 125/125; trampoline Unicorn 1,312                                      | `test_pin_host.c`, `test_wifisync_pin_unicorn.py`, `tests/test_wifisync_trust.py`, `test_wifisync_trampoline.py` |

## 9. Open gates (physical session)

1. **5 GHz exposure.** With stock `bcm4339.bin` + `high/` NVRAM, run `wl bands`
   and `wl chanlist`; a 5 GHz SoftAP on Ch 36/40/44/48 with `iperf ≥ 8 MB/s`,
   one single shot and one burst, then a clean OFF with no reboot.
2. **WFS read.** Probe `A:/DCIM/100MSDCF` through the mod; confirm that
   `Fsys_Stat`/`Fsys_Read` return the same bytes as the card (SHA-256).
3. **Hook.** Confirm `ConPutWriteStill` fires once per still completion in
   JPG, RAW and RAW+JPG, and that the manifest contains only the ARW in RAW+JPG.
4. **Burst.** 15–20 RAW+JPG frames: the trigger cadence must be unchanged.
5. **Resume.** Cut Wi-Fi mid-ARW; the client must resume with `Range` and match
   the SHA-256.
6. **Card watcher.** With `capture_hook=off`: what one `Fsys_Stat` costs in a
   big folder, the worker's CPU, the time from shot to `/manifest` (about 10 s
   seen once), battery per hour against the hook; one burst.
7. **Universal mode.** Seen once on an ILCE-6400 `8.2.5.7` (test build
   `291add7a`): `shadow_same 0`, the hooks placed, the AP up, photos synced; a
   first ON refused (`on_refused_shadow 4`) while another mod held `im.elf`'s
   `open` and `close`. Still to see: the same with this package, and
   `resolver=decide` (never run on a camera).

Do not start Phase 1 without the user's explicit go-ahead: it changes the Wi-Fi
mode, loads kernel modules and starts the radio.

## 10. Collecting a diagnostic

`tools/wifisync_diag.py` collects what is needed to diagnose a WiFiSync problem
on a real camera. It is read-only: it only uses debugger reads, never pushes,
never writes to the camera, and never enters Senser or updater mode.

Plug the camera in over USB, set USB Connection to Mass Storage, then run (use
the repo venv interpreter by absolute path; with `sudo` this is mandatory):

```
sudo /path/to/bionz-x-research/.venv-gui/bin/python -m tools.wifisync_diag collect --out artifacts/wifisync-diag/$(date +%Y%m%d-%H%M%S)
```

Use a new folder for each run. A folder that already holds a diagnostic is
refused before anything is asked of the camera, so the `klog.txt` of an earlier
run is never replaced and two runs never mix.

Keep the output under `artifacts/` (ignored by Git): the raw files hold MAC
addresses and the access point's SSID, and a directory such as `./diag` in the
repository root is not ignored.

Run it **before** any mod push, or right after an unexpected reboot: the kept
kernel ring of the previous boot (`/proc/klog`, 128 KiB) can be overwritten by
a push or a new boot.

The output directory gets one file per artifact (`wifisync.log`, `ap.log`,
`ap.state`, `klog.txt`, `dmesg-grep.txt`, `uptime.txt`, `modules.txt`,
`ls-wifisync.txt`, `ls-mods.txt`, `df.txt`, and, on a protocol v2 debugger,
`dmesg-op.txt`) and a `summary.txt`: `/proc/klog` split on
`WARMBOOT`, `request_cmd52` counts, WiFiSync events, `Entering exception
monitor` / Oops / panic / `page allocation failure` flags and `/tmp_bt` usage.
A missing file is reported and skipped. A command's output is cut after its
first 4 KiB by the camera's debugger, so a long `dmesg-grep.txt` lacks its
newest lines; the summary says so, and `dmesg-op.txt` holds the whole log. A v1 debugger answers error -38 to the
dmesg and ring operations; that is reported and the rest is still collected.

`--with-ring` also saves the debugger's raw klog ring as `klog-ring.bin`. It is
off by default: for each request of that readout the camera daemon reads the
whole 128 KiB ring region from `/dev/mem`, and `/proc/klog` already gives the
same text. An invalid or changing ring is reported and the rest is kept.

MAC addresses and the SSID are redacted in `summary.txt` only. The raw
artifacts keep them, so review them before sharing.
