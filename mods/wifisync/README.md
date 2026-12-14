# WiFiSync — camera-side `.JPG` / `.ARW` background transfer

|                       |                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| :-------------------- | :------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Status**            | **Proof of concept.** Test builds of this code ran on one ILCE-6400 (`8.2.5.7`) in supervised sessions: AP up on 36/80, `ap_health` 15; a camera suspend with the driver loaded rebooted the camera, which the suspend handling below addresses; build `b211c054`, with the same suspend handling, synced about 400 photos and resumed by itself after a real power-save sleep (owner's observation; its `/log` lines were not collected). This tree adds camera profiles: one package for the ILCE-6400 `8.2.5.7` and `8.2.6.0`, the ILCE-6400A 1.01, the ILCE-6100, the ILCE-6600 1.10 and the ILCE-7RM3A (`8.2.6.0`), and the ILCE-7M3 4.04 (`8.2.7.6`), and, on offline proof only, the ILCE-7C 2.00 and 2.03 and ZV-E10 2.02 (a newer Fsys library; on the ZV-E10 ON is refused until its Wi-Fi power pin is known). The package `3d9e46b3` (commit `0c0248f5`: the five profiles before the ILCE-6600's, with the WL_REG_ON pin fixed at group 9, bit 18) ran on one ILCE-6400 `8.2.5.7` on 2026-11-30 (owner's observation: Wi-Fi up after ON; a RAW+JPG burst taken during a sync arrived in full; the sync resumed by itself after a power-save sleep; no restart; no `/status` or log lines were collected). The package `e88c78fd` (the tree before the card catalog) adds the ILCE-6600, ILCE-7M3, ILCE-7C and ZV-E10 profiles and their trampolines, and takes the WL_REG_ON pin from the profile (on the seven bodies before the ILCE-7C, the same ioctl bytes as `3d9e46b3`); it has not run on a camera or in an emulator. Not seen on hardware: OFF and the restore of the 12 bytes, OFF then ON, ON or OFF during a burst. No ILCE-6400A, ILCE-6100, ILCE-6600, ILCE-7RM3A, ILCE-7M3, ILCE-7C or ZV-E10 has run it; build `4b582710` ran on one ILCE-6400 `8.2.6.0` on 2026-12-10 (see Tested on; what backs each body: [Camera profiles](#camera-profiles)). This tree also adds the [card catalog](#card-catalog) (`/catalog`, `/cpreview`, `/cfile`, `/cinfo`) and the DCF folder of each `/manifest` entry. They ran on one ILCE-6400 `8.2.5.7` as the package `09e59195` (this code on the five-profile tree) on 2026-12-01, with a test build of the phone app (owner's observation: the app showed the card's photos as previews; the full files of that test came through the queue; no camera log was collected). The package `6ddc635a` (the nine profiles and the card catalog, before this revision) did not run on a camera; the catalog package `2ac88fb0` (this code plus a passphrase lock removed since) ran in the ILCE-6400 `8.2.5.7` emulator with a 3,004-photo card, the card also removed and put back (see [Card catalog](#card-catalog)), and the package `3d9e46b3` in the ILCE-6400 `8.2.5.7` and ILCE-6400A 1.01 emulators (see [Camera profiles](#camera-profiles)); [E0698](../../docs/evidence/0698-wifisync-camera-side-mod.md) for the first version, [E2760](../../docs/evidence/2760-wifisync-power-save-suspend-dead-wifi-chip-and-pre-suspend-teardown.md) for the suspend crash. This revision adds the universal mode ([Universal mode](#universal-mode)): at every ON the mod also finds its addresses by name in the running camera and compares them with the profile (`resolver=shadow`, the default), reads the Wi-Fi power pin from the camera, keeps a validated list of bodies (others get a dry run, or the [card watcher](#card-watcher-no-capture-hook) with `allow_untested=1`), and has two opt-in modes, `capture_hook=off` and `resolver=decide`. A test build of that code on an older tree (`291add7a`) ran on one ILCE-6400 `8.2.5.7` on 2026-12-04: in shadow mode `shadow_same 0`, the pin read from the camera 9,18 in 0 ms, hooks placed, AP up, photos synced; with `capture_hook=off` `card_watcher 1`, photos about 10 s after the shot (owner's observation); a first ON refused with `on_refused_shadow 4` while another mod held `im.elf`'s `open` and `close`. `resolver=decide` has not run on a camera. The earlier nine-profile package (`7802fe52`) has not run on a camera; it ran in the ILCE-6400 `8.2.5.7` emulator in shadow mode and with `capture_hook=off` (ON, a sync checked by size and CRC-32, OFF, ON). It is verified offline (536 host checks (528 portable, 8 with real processes), 924 Unicorn checks with the files of the nine profiles, 355 Fsys contract checks, 234 end-to-end TCP checks, 236 adapter-shim checks, the resolver equal to `tools/fw_profiles` on every cached set, 62 profile-tool tests). |
| **Tested on**         | Earlier builds on ILCE-6400 `8.2.5.7` (see Status) and `4b582710` on `8.2.6.0` ([E0894](../../docs/evidence/0894-wifisync-capture-hook-fires-in-qemu-on-ilce-6400-8260.md), 2026-12-10). The latter served JPEGs and two RAW files. The QEMU build was `a789f611`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| **Known issues**      | None reported. The physical 5 GHz gate stays open: the AP came up on that camera, but no throughput was measured and no clean OFF was seen                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| **Not tested yet**    | On a camera: this revision's package, `resolver=decide`, the card watcher's cost and battery, the card catalog's timing on a full card, OFF and the restore of the capture hook's 12 bytes, ON or OFF during a burst, transfer speed, battery drain; any body or build but the ILCE-6400 `8.2.5.7` and `8.2.6.0`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| **How to revert**     | Turn it OFF in `MENU → Mods`, or pull the battery (RAM-only). On the ILCE-6400 `8.2.6.0` a power-switch OFF is a suspend to RAM and keeps the mod: on one body WiFiSync stayed loaded through twelve OFF/ON cycles of up to 30 s, and a battery pull unloaded it ([E0895](../../docs/evidence/0895-ilce-6400-8260-power-switch-off-is-suspend-to-ram-with-ddr-self-refresh.md)); other bodies and builds are not checked                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| **What to send back** | The `/status` JSON, the AP channel, files transferred and time taken, via a [physical test report](../../.github/ISSUE_TEMPLATE/physical-test-report.yml)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |

A RAM-only `SMOD v2` mod for the Sony **ILCE-6400** (`CXD90045`, firmware 2.00,
builds `8.2.5.7` and `8.2.6.0`), **ILCE-6400A** (firmware 1.01, build `8.2.7.6`),
**ILCE-6100**, **ILCE-6600** (firmware 1.10) and **ILCE-7RM3A** (build `8.2.6.0`), **ILCE-7M3** (firmware 4.04, build
`8.2.7.6`), and, on offline proof only, **ILCE-7C** (firmware 2.00 and 2.03) and **ZV-E10** (firmware 2.02) (one package for all of them, see
[Camera profiles](#camera-profiles) for what backs each body) that turns the camera into a 5 GHz Wi-Fi access point and serves newly captured
photos over an HTTP/1.1 subset on TCP `:8765`, so a phone can fetch them in the
background without leaving the shooting mode.

Another ILCE-6400 firmware build: see
[docs/WIFISYNC_PORTING.md](../../docs/WIFISYNC_PORTING.md). Its first step checks, without
writing anything, whether your firmware is already covered.

This directory is the **camera half** of the plan; the Android application is a
separate workstream.

| Item                                                                                        | State                                                                                                                                                                                                                                                           |
| ------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Camera-side core (queue, Smart Single-Best, HTTP/Range/CRC-32, power machine, card watcher) | written, host-tested (575 checks: 567 portable, 8 with real processes), Cortex-A5 Unicorn-tested                                                                                                                                                                |
| `WiFiSync.mod` (SMOD v2 + RLC1 + SMNU)                                                      | The [tracked package](#install-ram-only) contains ten profiles, 20 `libmpr.so` relocations and no hook record ([E0841](../../docs/evidence/0841-a7c-203-cine422-silent-wifisync-and-qemu-e2e.md)). The camera and emulator results above apply to other builds. |
| Read-only Sony Fsys contract (`Open/Read/Close/Stat`)                                       | disassembly-verified; prologue identity checks in the mod                                                                                                                                                                                                       |
| 5 GHz AP script                                                                             | Historical ILCE-6400 `8.2.5.7` tests brought up the AP on channel 36 at 80 MHz. The AP alone does not establish transfer speed.                                                                                                                                 |
| Reference PC client (`tools/research/wifisync_client.py`)                                   | end-to-end tested against the host server (234 checks, including OFF/ON, `/preview`, the card catalog, the card watcher, progress fields, cfg parsing, a 3,000-photo folder)                                                                                    |
| Physical camera validation (Phase 1/2 gates)                                                | **Open**. The ILCE-6400 trials above do not establish all [design gates](../../docs/WIFISYNC_MOD.md), including throughput and Range resume.                                                                                                                    |

## Files

| File                                                                             | Role                                                                                                                                                                                                                                                                                                                                                                |
| -------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `WiFiSync.mod`                                                                   | Shared package bundled with the desktop Mod Manager. The Android app pins a separate version (see [Build](#build)).                                                                                                                                                                                                                                                 |
| `wifisync_core.[ch]`                                                             | Portable, freestanding core: ring queue, discovery, Smart Single-Best, CRC-32 slice-by-4, HTTP/1.1 subset (`/status`, `/events`, `/manifest`, `/file`, `/ack`, `/preview`, and the card catalog `/catalog`, `/cpreview`, `/cfile`, `/cinfo`), Range, power state machine. No libc, no heap.                                                                         |
| `wifisync_mod.c`                                                                 | in-`im.elf` adapter: raw syscalls, camera profile choice, Sony Fsys backend with identity checks, `ConPutWriteStill` interposition (written by the mod), WL_REG_ON GPIO ioctl, `/tmp_bt/wifisync/ap.sh` control, SMOD lifecycle.                                                                                                                                    |
| `wifisync_hook.S`                                                                | One 12-byte `ConPutWriteStill` interposition trampoline per camera profile (calls the counter, replays the prologue, resumes at `+0x0C`), and their offset table.                                                                                                                                                                                                   |
| `camera_profiles/*.json`                                                         | One camera profile per body and firmware build: library fingerprints, capture site, Fsys entry points, the `im.elf` suspend-hook section when there is one, what `/status` reports; offsets, sizes and hashes, no firmware code bytes. Written by `tools/wifisync_hook_profile.py analyze` ([porting guide](../../docs/WIFISYNC_PORTING.md)).                       |
| `wifisync_camera_profiles.h`                                                     | Those profiles as a table plus the trampoline list, generated by `python -m tools.research.wifisync_camera_header` (`--check` in `build_wsl.sh`).                                                                                                                                                                                                                   |
| `wifisync_resolver.[ch]`                                                         | The resolver: a bounds-checked reader of the mapped libraries and `im.elf` that finds the mod's addresses by name and checks the code there ([Resolver](#resolver)); called at every ON ([Universal mode](#universal-mode)).                                                                                                                                        |
| `wifisync_resolver_sigs.h`                                                       | Its masked signatures (`ConPutWriteStill`, Fsys families A and B): offsets, lengths and hashes, generated by `python -m tools.research.wifisync_resolver_sigs`.                                                                                                                                                                                                     |
| `wifisync_trampoline.[ch]`                                                       | One generic `ConPutWriteStill` trampoline for every body, with no library address in it, used with `resolver=decide` ([Generic capture trampoline](#generic-capture-trampoline)).                                                                                                                                                                                   |
| `wifisync_trust.[ch]`                                                            | Body identity (`/version.txt`, `/proc/version`), the validated list of `(body code, build)` pairs and the run mode: hooks, card watcher, dry run or refused ([Untested bodies](#untested-bodies)). Pure logic, no addresses.                                                                                                                                        |
| `wifisync_pin.[ch]`, `wifisync_pin_rs.[ch]`                                      | The Wi-Fi power pin read from the camera, Sony's way: `Backup_read_4Byte` by name, its two IDs only, `wl_reg_on=`, the decision and its reason codes ([Wi-Fi power pin from the camera](#wi-fi-power-pin-from-the-camera)); `_rs` is its adapter to the resolver.                                                                                                   |
| `wifisync_ap.sh`                                                                 | Canonical camera-side AP script (RAM-only, `/tmp_bt/wifisync` only).                                                                                                                                                                                                                                                                                                |
| `wifisync.cfg`                                                                   | Example `E:\mods\wifisync.cfg`.                                                                                                                                                                                                                                                                                                                                     |
| `build_wsl.sh`                                                                   | Cross-build + pack (`SMOD v2`, exact `--bss`, RLC1 for `libmpr.so`): one package with every camera profile; `--target ilce_6400`, `ilce_6400_8257` and `ilce_6400a` are names of it.                                                                                                                                                                                |
| `build_checks_arm_wsl.sh`                                                        | Builds the Cortex-A5 check binary used by Unicorn.                                                                                                                                                                                                                                                                                                                  |
| `wifisync_host.c`                                                                | x86-64 reference server (same core, real sockets/files); `--state-dir` stands in for OFF/ON, `--camera-cfg` applies the camera's folder-mode values. `--cfg` parses a `wifisync.cfg` like the mod, `--print-cfg` prints the result and exits.                                                                                                                       |
| `test_wifisync_host.py`                                                          | Protocol matrix over TCP (discovery, Smart rule, resume, ack, events, burst).                                                                                                                                                                                                                                                                                       |
| `test_wifisync_unicorn.py`                                                       | Runs the core on Cortex-A5 Thumb in Unicorn + strict `.mod` packaging checks + each camera profile against its firmware files (`--firmware-dir`).                                                                                                                                                                                                                   |
| `test_checks_host.c`, `wifisync_checks.c`                                        | 567 portable assertions shared by both runners; `test_checks_host.c` adds 8 host-only checks with real processes.                                                                                                                                                                                                                                                   |
| `test_adapter_shim.c`, `test_adapter_shim_sys.c`                                 | Host shim that executes `wifisync_mod.c` (built with `-DWS_ADAPTER_SHIM`: syscalls, clone and barriers go to an emulator): `run_ap` and its wrapper, the worker loop, `sock_send`, OFF, ON, `ap_health_bits`, the camera profile choice and the capture hook. Linux only.                                                                                           |
| `test_resolver_host.c`, `test_resolver_arm.c`, `test_resolver_unicorn.py`        | Resolver self-test on synthetic ELF images (corruptions, fuzzing) under ASan/UBSan, a run mode for real images laid out by `tools/research/wifisync_resolver_check.py`, and the resolver on Cortex-A5 Thumb in Unicorn on the real libraries at several bases.                                                                                                      |
| `test_pin_host.c`, `test_pin_arm.c`, `test_wifisync_pin_unicorn.py`              | The pin unit: host checks (synthetic), and Sony's `initializePort_bcm4339`, `Backup_read_4Byte` and the mod's whole path in Unicorn on each firmware set's files.                                                                                                                                                                                                   |
| `test_camclk_host.c`                                                             | The camera clock unit (`wifisync_camclk.c`): 85 host checks, on synthetic inputs (no firmware) and on the real ILCE-6400 `/proc/self/maps` lines of `libosal_uipc.so` and `libbackup.so` (the library paths, through the resolver). The mod's clock wiring is covered by the adapter shim, `/status` and `POST /clock` by `test_wifisync_host.py` (`--fake-clock`). |
| `test_trust_host.c`, `wifisync_trust_checks.c`                                   | Freestanding identity and trust checks and their host runner; `tests/test_wifisync_trust.py` also runs them on Cortex-A5 Thumb in Unicorn and checks `wifisync_trust.c` built with the mod's flags.                                                                                                                                                                 |
| `test_trampoline_host.c`, `test_trampoline_arm.c`, `test_wifisync_trampoline.py` | The generic trampoline's host checks, its ARM-side test callback and writer, and its Unicorn runner (synthetic function and every firmware set given, several bases).                                                                                                                                                                                               |
| `fuzz_preview.c`                                                                 | Fuzz harness for the `/preview` TIFF walker under AddressSanitizer; a tool, not run by the suite (build line in its header).                                                                                                                                                                                                                                        |

## Build

```bash
wsl.exe --exec bash mods/wifisync/build_wsl.sh artifacts/tests/wifisync-build
```

One package for every camera profile in `camera_profiles/` (see
[Camera profiles](#camera-profiles)). `--target ilce_6400`, `ilce_6400_8257` and
`ilce_6400a` (and `MOD_TARGET`) are still accepted and build the same file, so
older commands keep working.

The build writes `artifacts/tests/wifisync-build/WiFiSync.mod`, `pack.json`, disassembly
and a symbol map. It checks the generated profile table, requires two `libmpr.so`
relocation words per profile and derives page-aligned BSS from `sizeof(struct ws_mod_state)`.
The build rejects absolute/GOT
relocations, runtime helper imports and TBB/TBH jump tables. The Unicorn packaging test requires a file under 256 KiB and file plus BSS at most 1 MiB.
The loader checks code plus BSS against 1 MiB.

The [tracked package](#install-ram-only) has 199,536 bytes of code and 589,824 bytes of BSS.
The earlier Docker builds reproduced the 122,448-byte `7802fe52` package.
[The Android fetcher](../../apps/android/bionz_look_lab/tool/fetch_mods.py) still pins
that file at commit `05179687`. Check each build's digest separately.

## Camera profiles

Each body and firmware build has a JSON file in `camera_profiles/`, made by
`tools/wifisync_hook_profile.py analyze` from that firmware's `im.elf`,
`libmpr.so` and `libInfraFsys.so` (the [porting guide](../../docs/WIFISYNC_PORTING.md)
says how), and compiled into one table (`wifisync_camera_profiles.h`):

| Profile                | Body, firmware, build                             | `target`         | Suspend hook                                               | Source                                                                                                                                                                                                                                                                                                                                                                             |
| ---------------------- | ------------------------------------------------- | ---------------- | ---------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ilce6100-fwunk-8260`  | ILCE-6100, menu version unknown, `8.2.6.0`        | `ilce_6100`      | yes (the `8.2.6.0` `im.elf`, same SHA-256)                 | one owner's read-only dump; `libInfraFsys.so` is the `8.2.6.0` file, `libmpr.so` its own with the `8.2.6.0` fingerprint (body code `38115`) ([porting guide](../../docs/WIFISYNC_PORTING.md#more-bodies-from-camera-dumps))                                                                                                                                                        |
| `ilce6400-fw200-8257`  | ILCE-6400 2.00, `8.2.5.7` (Sony's public updater) | `ilce_6400_8257` | yes                                                        | the updater's files                                                                                                                                                                                                                                                                                                                                                                |
| `ilce6400-fw200-8260`  | ILCE-6400 2.00, `8.2.6.0`                         | `ilce_6400`      | yes (the `8.2.5.7` ranges and GOT words, its own `im.elf`) | a read-only camera dump; every library value equals the one the former `ilce_6400` target pinned                                                                                                                                                                                                                                                                                   |
| `ilce6400a-fw101-8276` | ILCE-6400A 1.01, `8.2.7.6`                        | `ilce_6400a`     | yes                                                        | one owner's read-only dump                                                                                                                                                                                                                                                                                                                                                         |
| `ilce6600-fw110-8260`  | ILCE-6600 1.10, `8.2.6.0`                         | `ilce_6600`      | yes (the `8.2.6.0` `im.elf`, same SHA-256)                 | Sony's public updater (`Update_ILCE6600V110.exe`); `libInfraFsys.so` is the `8.2.6.0` file, `libmpr.so` its own ([porting guide](../../docs/WIFISYNC_PORTING.md#ilce-6600-110-from-sonys-updater))                                                                                                                                                                                 |
| `ilce7c-fw200-8260`    | ILCE-7C 2.00, `8.2.6.0`                           | `ilce_7c`        | yes (its own `im.elf`, `hook_profile 4238570196`)          | one owner's read-only dump, whose `/usr`, root and `/system` images are those of Sony's 2.00 updater; Fsys family B, offline proof only; WL_REG_ON group 7, bit 5 (the updater's factory presets) and radio file `2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt` ([porting guide](../../docs/WIFISYNC_PORTING.md#fsys-family-b-offline-proof-only))                                     |
| `ilce7c-fw203-8276`    | ILCE-7C 2.03, `8.2.7.6`                           | `ilce_7c_203`    | yes (`hook_profile 3976317363`)                            | [E0841](../../docs/evidence/0841-a7c-203-cine422-silent-wifisync-and-qemu-e2e.md)                                                                                                                                                                                                                                                                                                  |
| `ilce7m3-fw404-8276`   | ILCE-7M3 4.04, `8.2.7.6` (Sony's public updater)  | `ilce_7m3`       | yes (the ILCE-6400A 1.01 `im.elf`, same SHA-256)           | the updater's files, whose `/usr` and root images [E0811](../../docs/evidence/0811-ilce-7m3-jiritsu-ram-route-and-read-only-partition-capture-on-the-camera.md) found byte-identical on a 4.04 camera; `libmpr.so` and `libInfraFsys.so` its own, the six Fsys entries at the ILCE-6400A offsets ([porting guide](../../docs/WIFISYNC_PORTING.md#ilce-7m3-404-from-sonys-updater)) |
| `ilce7rm3a-fwunk-8260` | ILCE-7RM3A, menu version unknown, `8.2.6.0`       | `ilce_7rm3a`     | yes (the `8.2.6.0` `im.elf`, same SHA-256)                 | one owner's read-only dump; `libInfraFsys.so` is the `8.2.6.0` file, `libmpr.so` its own ([porting guide](../../docs/WIFISYNC_PORTING.md#more-bodies-from-camera-dumps))                                                                                                                                                                                                           |
| `zve10-fw202-8276`     | ZV-E10 2.02, `8.2.7.6`                            | `zv_e10`         | yes (its own `im.elf`, `hook_profile 1070832054`)          | one owner's read-only dump, settings removed; Fsys family B, offline proof only; WL_REG_ON not known, so ON is refused; radio file `2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt` ([porting guide](../../docs/WIFISYNC_PORTING.md#fsys-family-b-offline-proof-only))                                                                                                                   |

What backs each body, and whether Mod Loader v2 can load WiFiSync there:

| Body (profile)                              | WiFiSync evidence by build                                                                                                                                                                                                                                                                                                                                             | Mod Loader v2 for the body                                                                                                                                                                                                                   |
| ------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| ILCE-6400 `8.2.5.7` (`ilce6400-fw200-8257`) | **Earlier builds on one camera** (owner observations, see Status); **emulator** (QEMU `sony-a6400`); offline checks                                                                                                                                                                                                                                                    | `ilce_6400` target                                                                                                                                                                                                                           |
| ILCE-6400 `8.2.6.0` (`ilce6400-fw200-8260`) | **Physical** build `4b582710` and **QEMU** build `a789f611` ([E0894](../../docs/evidence/0894-wifisync-capture-hook-fires-in-qemu-on-ilce-6400-8260.md))                                                                                                                                                                                                               | `ilce_6400` target                                                                                                                                                                                                                           |
| ILCE-6400A 1.01 (`ilce6400a-fw101-8276`)    | **emulator** (QEMU `sony-a6400a`); offline checks                                                                                                                                                                                                                                                                                                                      | `ilce_6400a` target; never run on a physical ILCE-6400A, which needs a debugger session or a service-shell bootstrap that is not qualified yet ([E0679](../../docs/evidence/0679-ilce-6400a-mod-loader-v2-and-mods-port.md))                 |
| ILCE-6100 (`ilce6100-fwunk-8260`)           | **offline only**: never emulated (the `sony-a6100` QEMU machine has never booted ILCE-6100 firmware)                                                                                                                                                                                                                                                                   | `a6100` target; its SD start ran on a physical ILCE-6100 1.00 ([E9104](../../docs/evidence/9104-a6100-photonbin-6mp-port.md)); whether that build fits this dump's firmware (menu version unknown) was not checked                           |
| ILCE-6600 1.10 (`ilce6600-fw110-8260`)      | **offline only** (tool, Unicorn on the updater's files): never emulated (the `sony-a6600` QEMU machine has never booted ILCE-6600 firmware)                                                                                                                                                                                                                            | **none**: no ILCE-6600 target, so WiFiSync cannot be loaded on this body today                                                                                                                                                               |
| ILCE-7RM3A (`ilce7rm3a-fwunk-8260`)         | **Offline only**                                                                                                                                                                                                                                                                                                                                                       | `ilce_7rm3a` target ([E2768](../../docs/evidence/2768-ilce-7rm3a-mod-loader-v2-port.md))                                                                                                                                                     |
| ILCE-7M3 4.04 (`ilce7m3-fw404-8276`)        | **Offline only**                                                                                                                                                                                                                                                                                                                                                       | `ilce_7m3` loader ran on a physical camera with other mods ([E0843](../../docs/evidence/0843-ilce-7m3-404-real-body-mlv2-and-mods-validation.md)).                                                                                           |
| ILCE-7C 2.00 (`ilce7c-fw200-8260`)          | **offline only** (tool, Unicorn and the Fsys contract test on the dump's files); never emulated with this package. Its WL_REG_ON 7/5 comes from Sony's factory presets and code, not a real 7C: read units `0x00F905ED`/`0x00F905EE` on that camera, read-only, before its first ON ([porting guide](../../docs/WIFISYNC_PORTING.md#fsys-family-b-offline-proof-only)) | `a7c` target, another contributor's work, shown only in the `sony-a7c` QEMU machine ([E9203](../../docs/evidence/9203-ilce-7c-qemu-and-mlv2-port.md)); not checked here, so no route that loads WiFiSync on a 7C has been tested on a camera |
| ILCE-7C 2.03 (`ilce7c-fw203-8276`)          | **Offline profile checks** ([E0841](../../docs/evidence/0841-a7c-203-cine422-silent-wifisync-and-qemu-e2e.md))                                                                                                                                                                                                                                                         | `a7c_203` loader ran with FilmSimulations on a physical camera ([E0888](../../docs/evidence/0888-ilce-7c-203-automated-filmsims-verification.md)).                                                                                           |
| ZV-E10 2.02 (`zve10-fw202-8276`)            | **Offline only**. The profile lacks a verified WL_REG_ON pin.                                                                                                                                                                                                                                                                                                          | `zv_e10` target checked offline ([E2770](../../docs/evidence/2770-zve10-202-mod-loader-v2-target-and-two-hand-resolved-sites.md)).                                                                                                           |

So on an ILCE-6100 the package can start, and its first ON drives WL_REG_ON (group 9, bit
18, the values read in the dump's settings), loads `bcmdhd` and writes the capture jump
into `libmpr.so`, on a body WiFiSync has never run on, not even in an emulator. Make that
first ON a supervised session ([porting guide](../../docs/WIFISYNC_PORTING.md), Part 1,
step 7).

A profile holds (field names shared with the per-body profiles of `tools/fw_profiles`, pull
request #1020, where both describe the same thing):

- `identity`: `body`, `firmware`, `build`, the `target` name, and `system_version`, the
  first line of the root file system's `/version.txt` (its digits before `_` name the body:
  `38111` ILCE-6400, `38114` ILCE-6600, `38115` ILCE-6100, `38117` ILCE-6400A, `37161` ILCE-7RM3A, `37114` ILCE-7M3, `39119` ILCE-7C, `30110` ZV-E10); `/status` reports the first four
  (`model` is the body);
- `camera_id`, what `/status` reports as such, and which the phone maps to a body: on the
  ILCE-6400 `0xA64` and the low 24 bits of `libInfraFsys.so`'s 4 KiB FNV-1a, as the
  single-build packages had it (`a6e41f02` for `8.2.5.7`, `a6c5b626` for `8.2.6.0`); on any
  other body the FNV-1a of its body code is mixed in, since bodies share that library (the
  ILCE-6100, ILCE-6600 and ILCE-7RM3A have the ILCE-6400 `8.2.6.0` one). The ILCE-6400A's is therefore
  `a67af9ef`, no longer the `a6fb59f6` of earlier test builds of this change (the phone app
  still names that id, #1024); the ILCE-6100's is `a6442ad5`, the ILCE-6600's `a6442d46`, the ILCE-7RM3A's `a6e7a869`, the ILCE-7M3's `a6e50571`, the ILCE-7C's `a6c9765c` (2.00) and `a6f88b94` (2.03), the ZV-E10's `a6ead6ce`.
  The generator refuses two profiles with one `camera_id`;
- `radio`: `nvram`, the body's radio file under `/usr/share/network/nvram` that `ap.sh`
  loads unless `wifisync.cfg` names one (`high/bcm4339_H_14.txt` in seven of the ten
  profiles here; `2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt` on the ILCE-7C and ZV-E10, which
  have no `high/` folder; `high/bcm4339_H_14.txt` when a profile leaves it out);
- `wl_reg_on`: `group` and `bit`, the Wi-Fi chip's power pin (WL_REG_ON) that the mod drives
  through `/dev/gpio`, the two values Sony reads from Backup `0x00F905ED` and `0x00F905EE`.
  A `null` value leaves pin selection to the [runtime resolver](#universal-mode).
  The log encodes a resolved pin as `group * 256 + bit` (2322 for group 9, bit 18).
  A missing profile value alone does not establish that the pin is unresolved.
- `files`: size, SHA-256 and FNV-1a of the first 4096 bytes of `libmpr.so` and
  `libInfraFsys.so`;
- `sites`: `WiFiSync.CON_PUT`, `MprMonCtrl::ConPutWriteStill` (`value`, the offset; `patch`,
  the length and FNV-1a of its 12 first bytes, which must be the ones the trampolines
  replay; `literal_word`, the raw word its `ldr r1, [pc, #0x100]` reads in the file, kept
  for the offline checks: the trampoline reads the word from the running library), and
  `WiFiSync.FSYS_OPEN` ... `WiFiSync.FSYS_FINDNEXT`, the six Fsys entry points (`value`;
  `identity`, the length and FNV-1a of the bytes checked at each); each with `lib`,
  `symbol` and `found_by` (`name`, `signature`, or `pinned` for values kept from the
  former packages);
- `suspend_hook`: the `im.elf` ranges and GOT words of [Camera suspend](#camera-suspend), or `null`.

At ON the mod reads the body code of `/version.txt` and the size and
first-4096-byte FNV-1a of `/usr/lib/libInfraFsys.so` and `/usr/lib/libmpr.so`,
and uses the first profile (in file name order) of that body with both
libraries. The library fingerprint alone is not a body identity: an ILCE-6100
`8.2.6.0` has the ILCE-6400 `8.2.6.0` one (and the same `libInfraFsys.so` and
`im.elf`); without the body code the mod would run there as an ILCE-6400 and
drive that body's Wi-Fi power pin. It logs `body_code <n>` and
`camera_profile <camera_id>` (decimal; `/status` shows it in hex). On a profile miss the log records the
library fingerprints and `camera_profile_none`. [Universal mode](#universal-mode)
defaults to a dry run for unknown builds. Watcher-only operation requires
explicit opt-in and successful resolution of the necessary inputs.

For a matched profile, at the library bases `/proc/self/maps` gives, every Fsys entry must hash
as the profile says (`fsys_prologue_refused` otherwise) and the capture site
must hold its original 12 bytes or our own jump (`mpr_hook_refused 3`
otherwise); either refusal is `on_refused_fsys`. Only then are the entry points
used.

The capture hook: a package for one address could let Mod Loader v2 write
the hook from its hook record. One package for several builds cannot, so it
has no hook record and the mod writes the same 12 bytes itself, once the
checks above passed and before the AP comes up: `ldr.w pc, [pc, #4]; nop;
nop` and the address of that profile's trampoline, the page made RWX and left
so (as the loader leaves it), then read back (`capture_hook 1`;
`capture_hook 2` when our own jump was still there from an ON whose OFF did
not run; `capture_hook_refused <1|2|3>` and `on_refused_capture_hook`
otherwise). OFF writes the original bytes back, last, and only over our own
jump (`capture_hook_removed`; `capture_hook_lost` when something else is
there, which is then left alone).

Other `im.elf` threads run `ConPutWriteStill` at each still write, and a core
may still hold the old bytes in its instruction cache, so the 12 bytes never
change in one go (the loader writes its hooks byte by byte). Each change, at
ON and at OFF, takes three steps of aligned 32-bit stores, each followed by a
barrier and a cache flush on every CPU: the first word becomes `bx lr; nop`,
then a 30 ms pause; the words at `+4` and `+8` take their new value; the first
word takes its new value. A thread entering at any moment runs the old code,
the new code, or the stub, which returns to the caller: harmless, read in the
six `libmpr.so` builds (the function only prints to Sony's monitor console;
its one caller ignores `r0` and keeps only callee-saved registers; no other
module imports it); a capture in that moment is not noted by the hook, the
card scan still finds it. The Unicorn suite runs each of those states on each
firmware's own bytes. What is left: a thread preempted inside the original
first 12 bytes for more than the pause when ON changes them, and the
architecture defining concurrent changes of code for only a few
instructions (ARMv7 ARM, concurrent modification and execution). **So press
ON or OFF only while the camera is idle: card lamp off, a few seconds after a
burst** (a reload or an install from the phone runs OFF then ON too). Each trampoline replays
the 12 bytes and resumes at `+0x0C`; the address of the literal word and the
resume address are the only words the loader relocates (RLC1, `libmpr.so`
found by name), so the same file loads on the ILCE-6400 and the ILCE-6400A
builds of Mod Loader v2.

**When and how ON and OFF write the 12 bytes.** The capture hook is the last
write of ON but the suspend hook: it comes after the access point is up and the
worker runs, so an ON refused on the way (`ap.sh up` failing, no listener, no
worker) never leaves it written; a hook refused at that point (`mprotect`
refused, other bytes at the site) undoes ON the way OFF does
(`on_refused_capture_hook`, then `mod_off`). Each word step flushes the cache on
every CPU and returns the CPUs it reached: one it could not run on is logged
(`site_flush_missed_cpus <mask>`), and the thread's affinity is put back, or set
to all four CPUs when it could not be read, so the menu thread is never left
pinned. The 30 ms pause is a clock loop (an early wake from `nanosleep` is
completed). A jump that does not read back marks the site as written by this ON:
the OFF that follows writes the original bytes back (`capture_hook_removed 3`).
At OFF the saved site is read only while `/proc/self/maps` still maps it
(`capture_site_unmapped` otherwise). Not possible on this kernel: waiting until
no other thread's PC is inside the 12 bytes (Linux 3.0 reports another task's PC
in `/proc/<pid>/task/<tid>/stat` only while it dumps core).

The replayed `ldr r1, [pc, #0x100]` reads its word (at `+0x10C`) from the
running `libmpr.so`, through that word's address. In the nine originally checked `libmpr.so`
files the word carries `R_ARM_RELATIVE`: the dynamic linker added the library
base to it, and it points at a log string that the callee reads when the
`MprMonCtrl` byte at `[this+8]` is non-zero. The single-build packages and an
earlier test build of this change passed the raw file word instead
(`0x00B2D17C` on `8.2.5.7`), a wrong pointer in that case; no camera run showed
it, which fits that byte being 0 there. The Unicorn suite now runs the start of
each firmware's `ConPutWriteStill` as it is and through the jump and
trampoline, and compares every register and the stack at `+0x0E`.

The package `3d9e46b3` (the five profiles before the ILCE-6600's) ran in both emulators on 2026-11-30, each with its
body's Mod Loader v2 build and the BCM4339 model: the ILCE-6400 `8.2.5.7` one (QEMU
`sony-a6400`, public-updater inputs, a card of 1,508 `.JPG` and 1,488 `.ARW` files) and the
ILCE-6400A 1.01 one (`sony-a6400a`, one owner's dump). On each, ON from the menu logged
`body_code` (`38111`, `38117`), `camera_profile` (`2799968002`, `2793077231`), `capture_hook
1`, `wlan_power_on 1`, `ap_rc 0`, `hook_profile` (`2254907883`, `3727082674`), `suspend_hook
1` and `mod_active 0`; the effective config held `nvram=high/bcm4339_H_14.txt`, `country=`
and `allow_2g=0`; `ap.log` had `up ok 36/80` (and `no_wpa_cli: ap_completed (wpa_log)` on
the ILCE-6400A); `/status` gave the body's `camera_profile`, `model`, `firmware`, `build`,
`target` and `camera_id` (`a6e41f02`, `a67af9ef`), `ap_health` 15 and `suspend_protection`
`hook`. After a fresh boot the first photos were served with the manifest's size and CRC-32
and acknowledged (10 `.ARW` and 1 `.JPG`). The 12 bytes at `ConPutWriteStill` read back as
the jump to that body's trampoline after ON; OFF from the menu logged `worker_stop`,
`ap_call_down`, `capture_hook_removed` (logged once the mod has read the original 12 bytes
back) and `mod_off`, and the next ON logged the same lines as the first. No kernel Oops on
either. Not seen there: a call through a trampoline (no still capture was delivered in those runs; a later QEMU run on one owner's ILCE-6400 `8.2.6.0` dump, with E0786's still-capture procedure and a drive-by-device test build, did show one, and the still was queued and synced with a matching SHA-256: [E0894](../../docs/evidence/0894-wifisync-capture-hook-fires-in-qemu-on-ilce-6400-8260.md); a card `folder=` line kept that build from queuing a still the camera wrote into a new date folder), and
HTTP after OFF then ON: once the driver was loaded again the emulated BCM4339 sent no frame
(`wlan0`'s transmit count stayed put while frames came in, port 8765 listening), as after the
low-power standby; the host matrix and the adapter shim cover OFF then ON, the emulator
case was not investigated. On a camera: that package ran on one ILCE-6400 `8.2.5.7`, without
logs (see Status).

The `8.2.5.7` and `8.2.6.0` profiles keep the addresses, checks and
`camera_id` the former `ilce_6400_8257` and `ilce_6400` packages pinned
(`tests/test_wifisync_hook_profile.py` checks them value by value); the Fsys
identity bytes are now compared as length + FNV-1a.

## Card watcher (no capture hook)

`capture_hook=off` in `wifisync.cfg` runs WiFiSync without the capture hook:
ON does not write `ConPutWriteStill` (OFF still takes back our own jump if an
earlier ON whose OFF did not run left one), and the card scan alone finds new
photos. It is also the mode when the camera profile's capture site is not the 12
bytes the trampolines replay (`capture_site_unusable 4` in the log; the profile
generator still requires a site, so today only a hand-made profile gets there).
A capture site that holds other bytes still refuses ON (`mpr_hook_refused 3`),
with or without the switch. The default stays the hook.

ON logs `card_watcher <why>` (1 `capture_hook=off`, 2 no usable capture site, 3 a
body outside the validated list started with `allow_untested=1`, 4
`resolver=decide` found no verified capture site);
`/status` has `capture_mode` (`hook` or `watcher`), `capture_reason` (empty with
the hook), `settling` (stems waiting, below) and `folder_switches`.

What replaces the hook, in the core (`wifisync_core.c`, `watch_pick`,
`ws_watch_folder`):

- **Settle before offering.** A stem above the highest one ON's listing found
  (every new stem without `folder=`) is only looked up (`Fsys_Stat`, no open)
  until the sizes of its `.ARW` and `.JPG` have not changed for 0.8 s, two scans
  on the camera (`WS_SETTLE_MS`). A `.JPG` with no `.ARW` waits 2 s
  (`WS_SETTLE_JPG_MS`): an `.ARW` the camera writes up to about 2 s after its
  `.JPG` is still the one file sent (Smart Single-Best). An `.ARW` name under
  `min_arw` holds its stem (Fsys may show 0 bytes until a file is closed), for
  30 s at most, then its `.JPG` is the shot. Up to 32 stems wait at once; the
  new-capture window stops at a stem the table cannot hold and comes back to it.
- **Look-behind.** Every 30 s the `probe_back` stems behind the mark are looked
  at again, nearest first (the hook's resync runs after a capture): an `.ARW`
  that came more than 2 s after its `.JPG` supersedes it then.
- **Back-off.** A scan in which a waiting stem has grown since the last one reads
  only the waiting stems: the camera is writing, the card is left to it, as the
  hook's quiet window does during a burst.
- **New folder.** Without `folder=`, the worker walks `A:/DCIM` once every 30 s.
  A DCF folder that appears after ON is followed once no photo of the folder in
  use is left to fetch and once it holds a photo; every photo in it is offered,
  with its own delivered record. A new folder with no photo yet is listed again
  at once, then after 10, 20 and 40 s, then every 60 s. With `folder=` the folder
  stays the one named, as with the hook.

Below the highest listed stem, and in the first sweep without a listing at ON (a
cut listing), photos are taken as they are, as with the hook; the `/ack` size
check (`409 file_changed`) stays the net for a file still being written.

Host model (`wifisync_checks.c`, `run_watcher_cost_checks`): one scan a second,
20 RAW+JPG shots at 11 frames a second written `.JPG` first, 3,000 photos in the
folder, a missing name 0/2/10/30 ms to look up and a found one half that. Every
shot sent once, as its `.ARW`, in order; busy over the burst 0% to about 16% of a
core depending on the lookup cost. On a camera (one ILCE-6400 `8.2.5.7`, the
universal test build `291add7a`, 2026-12-04): `card_watcher 1`, and photos
arrived about 10 s after the shot (owner's observation; latency and battery not
measured).

## Universal mode

At every ON the mod also finds its addresses itself in the running camera, by
name, with the [resolver](#resolver), and compares them with the camera profile
before it writes anything (`on_prepare()` in `wifisync_mod.c`). The reads, in order:

1. The body (`/version.txt`, 64 bytes) and the build (`/proc/version`, 256 bytes).
1. The camera profile, as before (libraries' size and first 4 KiB, body code).
1. The resolver, on `libmpr.so`, `libInfraFsys.so`, `im.elf` and `libbackup.so`
   from one pass over `/proc/self/maps` (its working images are kept in the mod's
   state, not on Sony's menu thread stack). The form of each in-memory `.dynamic`
   is logged once (`dyn_form_*`: 1 same, 2 as in the file, 3 relocated).
1. `A:/mods/wifisync.cfg`, read only through Fsys entries both sources agree on.
   When they disagree the config is not read and ON is refused.
1. `ConPutWriteStill`, and the `/sys/power/state` writer of `im.elf` (its string,
   the GOT words of `open` and `close`, the load of the string inside the writer).
1. Last, the Wi-Fi power pin ([Wi-Fi power pin from the camera](#wi-fi-power-pin-from-the-camera)):
   two calls of `Backup_read_4Byte`, not made when ON is already refused for a
   difference, nor with `pin_read=off`.
1. The trust table ([Untested bodies](#untested-bodies)) says hooks, card watcher,
   dry run or refused.

Only then the access point and the worker start; the capture hook is written after
them and the suspend hook last, so an ON refused on the way never leaves a hook
written.

| `wifisync.cfg`                   | Who decides                                                                                                                                                                                | Capture                                                                         | Suspend hook                | Wi-Fi pin                                                                        |
| -------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------- | --------------------------- | -------------------------------------------------------------------------------- |
| `resolver=shadow` (default)      | the camera profile; the resolver must find the same                                                                                                                                        | the profile's trampoline                                                        | the profile's section       | the profile's when the body is in the validated list, compared with the camera's |
| `resolver=decide`                | the resolver; the profile is compared (`decide_differs <bits>`), and on a body of the validated list a capture site or suspend writer that differs refuses ON (`on_refused_decide <bits>`) | the [generic trampoline](#generic-capture-trampoline) at the site found by name | the GOT words found by name | the camera's, else `wl_reg_on=group,bit`, else ON refused                        |
| `capture_hook=off` (either mode) | as above                                                                                                                                                                                   | card watcher, no byte of `ConPutWriteStill` written                             | as above                    | as above                                                                         |
| a body with no profile           | the resolver (nothing to compare)                                                                                                                                                          | as the trust table allows                                                       | as the trust table allows   | the camera's, else `wl_reg_on=`                                                  |

In shadow mode any difference refuses ON before anything is written:
`shadow_differs <bits>` and `on_refused_shadow <bits>` (1 Fsys entries, 2 capture
site, 4 suspend writer, 8 Wi-Fi pin). A camera that gives no pin is not a
difference: the profile's is used. When everything matches, ON writes what the
profile says, as before (the same jump at the same site, the same GOT words, the
same pin).
Mixing modes across an OFF that did not run is refused (`capture_hook_other_mode`):
restart the camera.

The `im.elf` GOT words of `open` and `close`: the resolver takes a lazy stub or an
address in libc's executable mapping; `wifisync_mod.c` also takes an address in
libpthread's (glibc 2.11's libpthread exports cancellable `open` and `close`, and
binds them first when it is loaded before libc), and our own two hooks (an ON whose
OFF did not run). Any other word, for one another mod's hook that holds them, is
not found (`rs_suspend 42`, `RS_E_GOT_WORD`): with a profile that is a difference,
and ON is refused before anything is written (`on_refused_shadow 4`). Before this
check the mod saved such a word as "the original" and restored it at OFF, pointing
`open` back into code the other mod may have unloaded.

Log lines of the resolver (one each per ON): `rs_lib_mpr`, `rs_lib_fsys`,
`rs_im_elf`, `rs_lib_backup` (0, or why the image could not be read), the four
`dyn_form_*`, `rs_libc`, `rs_libpthread`, `rs_fsys` (with `rs_fsys_fn` and
`rs_fsys_why` when refused), `resolver_decide`, `rs_capture` (`rs_capture_off`,
`rs_literal_form`), `rs_suspend` (`rs_suspend_step` when refused),
`radio_file`, the pin lines, then `shadow_same 0`, `decide_differs <bits>` or
`shadow_no_profile 0`, then the trust lines.

`/status` adds `resolver_mode` (`shadow` or `decide`), `resolver_shadow` (`same`,
`compared` in decide, `no_profile`), `resolver_differs` and `resolver_found` (bits
as above), `wl_reg_on` (the pin in use, `9,18`) and `pin_source` (`profile`,
`camera`, `cfg`).

On a real camera (one ILCE-6400 `8.2.5.7`, 2026-12-04, the universal test build
`291add7a`, the same resolver and comparisons as here on an older tree): in shadow
mode `shadow_same 0`, the capture hook and the suspend hook placed, the access point
up and photos synced.
A first ON that day was refused with `on_refused_shadow 4` and `rs_suspend 42`:
another mod held `im.elf`'s `open` and `close` GOT words, which is the refusal above.

## Untested bodies

`ws_on()` decides with `wifisync_trust.c` after everything else was read
([Universal mode](#universal-mode)): a body without a camera profile is no
longer refused as such; it gets the dry run below.

Working code on a body does not make that body tested. The mod keeps one short
list of `(body code, build)` pairs, never addresses:

The trust labels below come from `wifisync_trust.c`. The later 8.2.6.0 camera result in [E0894](../../docs/evidence/0894-wifisync-capture-hook-fires-in-qemu-on-ilce-6400-8260.md) did not change its `offline` classification.

| Trust     | Pairs                                                                                                                                                                                                                                                          | ON                                               |
| --------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------ |
| `camera`  | ILCE-6400 `8.2.5.7` (supervised sessions on a real camera)                                                                                                                                                                                                     | hooks, as before                                 |
| `offline` | ILCE-6400 `8.2.6.0`, ILCE-6100 `8.2.6.0`, ILCE-6400A `8.2.7.6`, ILCE-7RM3A `8.2.6.0`, ILCE-6600 `8.2.6.0`, ILCE-7M3 `8.2.7.6` (a profile verified offline against the body's own files; Fsys family A; the resolver gives `tools/fw_profiles`' values on each) | hooks, as the profile build                      |
| `unknown` | any other pair, the ILCE-7C and ZV-E10 included (Fsys family B, proven offline only; the ILCE-7C's WL_REG_ON from its updater's factory presets, the ZV-E10's not known), and a body code or build the mod cannot read                                         | dry run, or card watcher with `allow_untested=1` |

The body code is the digits of `/version.txt` before `_` (`38111` ILCE-6400,
`38114` ILCE-6600, `38115` ILCE-6100, `38117` ILCE-6400A, `37114` ILCE-7M3, `37161`
ILCE-7RM3A, `39119` ILCE-7C, `30110` ZV-E10, `32001` ILCE-6700). The build is the
`Sony CE Linux a.b.c.d` of `/proc/version`; a banner cut inside it gives no build,
never a shorter one. When the banner gives none, a `/version.txt` that is exactly a
listed firmware's names it. Identity never picks an address or the Wi-Fi power pin.
On a body outside the list the profile's pin is never used: the camera's
(`Backup_read_4Byte`) or `wl_reg_on=`, else ON is refused.

ON then follows this table, where "needed" is the six Fsys entries, the Wi-Fi power
pin and a radio settings file, all resolved and verified before anything is written:

| Trust           | `allow_untested` | Needed      | Capture site | `mode` (`mode_reason`)                                           | Written                                                      |
| --------------- | ---------------- | ----------- | ------------ | ---------------------------------------------------------------- | ------------------------------------------------------------ |
| unknown         | not `1`          | any         | any          | `dry_run` (`dry_run`), ON refused                                | nothing                                                      |
| unknown         | `1`              | all         | any          | `watcher` (`allow_untested`)                                     | no code patch, no GOT word; the pin and the access point act |
| any             |                  | one missing | any          | `refused` (`fsys_unresolved`, `pin_unresolved`, `radio_missing`) | nothing                                                      |
| camera, offline | ignored          | all         | found        | `hooks` (none, or `no_suspend_hook`)                             | the capture hook; the suspend hook when its writer was found |
| camera, offline | ignored          | all         | not found    | `watcher` (`no_capture_hook`)                                    | the suspend hook when its writer was found                   |

### What the owner of an unknown body sees

With the default `allow_untested=0`, the menu shows ON but no Wi-Fi comes up: no
access point, no `/status`. The mod has read the camera, checked what it found,
logged it and changed nothing. The log is in RAM, at `/tmp_bt/mods/wifisync.log`,
until the camera restarts. Its identity and trust lines, for an ILCE-7C `8.2.6.0`
with everything found:

```
sys_39119_05.2021111501 39119
resolved 31
allow_untested 0
unknown_dry_run_8.2.6.0 39119
why_dry_run 31
```

- `sys_<version.txt> <body code>`: `sys_missing 0` when the file cannot be read,
  `sys_odd <length>` when it has another shape (none of its bytes are logged then).
- `os_build_unknown <why>` when no build was found (1 `/proc/version` unreadable, 2
  no `Sony CE Linux`, 3 cut or odd, 4 two that differ); `os_build_from_sys <why>`
  when `/version.txt` named it.
- `resolved <bits>`: 1 Fsys, 2 capture site, 4 suspend writer, 8 Wi-Fi pin, 16
  radio file.
- `<trust>_<mode>_<build> <body code>`: the summary, one line.
- `why_<mode_reason> <bits>` when ON is refused or degraded.

**What to send back:** that whole `wifisync.log`, the body's name and the firmware
version its menu shows. No SSID, passphrase or MAC address is logged, and a dry run
stops before `ap.sh` runs. With `allow_untested=1` the same body starts in watcher
mode: the access point comes up, `/status` reports `"trust":"unknown"`,
`"mode":"watcher"`, `"mode_reason":"allow_untested"`. Only `1` or `0` alone on the
line counts (`allow_untested=1 # on` is ignored); the key is ignored on a listed pair.

## Resolver

`wifisync_resolver.c` lets the mod find its own addresses in the running camera
instead of reading them from a camera profile. ON calls it every time
([Universal mode](#universal-mode)). Reads only:

- **The image.** The mappings of one file come from `/proc/self/maps` lines
  (`rs_maps_line()`: exact path, readable mappings only, the one at file offset 0 is
  the base). Every byte it reads must lie in one of those mappings; counts read from
  the file are capped before they are multiplied, sums are checked for wrap-around.
  No libc, no heap, no division helper, no jump table, no pointer in a static table.
- **Header and `.dynamic`.** 32-bit little-endian ARM, the `e_type` asked for
  (`ET_DYN` for a library, `ET_EXEC` for `im.elf`), program headers in the base
  mapping, every `PT_LOAD`'s file bytes mapped, exactly one `PT_DYNAMIC`, a
  terminated `.dynamic`, no tag it uses twice, `DT_SYMENT` 16, `DT_REL` tables only.
- **Symbols by name.** `DT_GNU_HASH` (bloom word, bucket, chain), `DT_HASH` when
  there is no GNU table. The whole chain is walked, so a second definition of the
  name is refused; chains are capped at 4,096 entries.
- **Imports.** The GOT slot of a function by its one `R_ARM_JUMP_SLOT` (else its one
  `R_ARM_GLOB_DAT`), the symbol undefined and `STT_FUNC`, the slot writable and
  outside `PT_GNU_RELRO`; its word must be a stub of the file (lazy) or inside a
  library range the caller gives (bound).
- **A string and its code reference.** The one copy of the bytes in the read-only
  segments, the one aligned word holding its address (in an executable segment), the
  one Thumb `LDR`/`LDR.W` literal load of that word.
- **Masked signatures.** A function's size, the runs of bytes that are equal in every
  member firmware and not relocated, and FNV-1a 32 of the function with every other
  byte read as 0. The table (`wifisync_resolver_sigs.h`) is generated from the member
  files, named by SHA-256, by `tools/research/wifisync_resolver_sigs.py`, which refuses
  a signature that does not match exactly one place in each member and none elsewhere.
  It holds no code byte.

WiFiSync's lookups on top:

| Call                   | Library           | Accepts when                                                                                                                                                                                                                                                                                                                                     |
| ---------------------- | ----------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `rs_conput_resolve()`  | `libmpr.so`       | `MprMonCtrl::ConPutWriteStill` by its mangled name, defined global `STT_FUNC`, 304 bytes, Thumb bit, 4-aligned, in one r-x mapping; its 12 first bytes the original ones or the mod's jump; its masked signature (185 of 304 bytes, the same on the nine bodies' `libmpr.so`); the relocated word at `+0x10C` pointing at the expected log text. |
| `rs_fsys_resolve()`    | `libInfraFsys.so` | `Fsys_Open`, `Read`, `Close`, `Stat`, `FindFirst`, `FindNext` by name, then all six of one family's sizes and masked signatures: family A (ILCE-6400, ILCE-6100, ILCE-6400A, ILCE-6600, ILCE-7M3, ILCE-7RM3A) or family B (ILCE-7C, ZV-E10, its calling contract proven offline only), never a mix.                                              |
| `rs_suspend_resolve()` | `im.elf`          | GOT slots of `open`, `close`, `write`; the words of `open` and `close` lazy or in the libc range given; the one `/sys/power/state`, its one literal word and its one load.                                                                                                                                                                       |
| `rs_backup_resolve()`  | `libbackup.so`    | `Backup_read_4Byte` by name, defined global `STT_FUNC`, Thumb bit.                                                                                                                                                                                                                                                                               |

It refuses, and never guesses: a name found twice, a size, flag or alignment other
than required, a signature or log text that differs, a `.dynamic` whose form it
cannot tell, a string or reference that is not unique, a GOT slot that is read-only
or holds a foreign address, a 64-bit file (the ILCE-6700), Fsys code of no known
family. Reason codes are `RS_E_*` in `wifisync_resolver.h` (`rs_reason_name()` for
the log).

**The in-memory `.dynamic`.** glibc moves the `d_ptr` values of a library loaded at a
non-zero bias, so the camera probably shows them relocated. The reader takes each
value as a virtual address (as in the file) or as bias + address (relocated), accepts
the one reading that fits every tag it uses, refuses a mix or a base so low that both
fit, and reports which (`dyn_form`). `im.elf` is not moved (bias 0): both readings
are one.

Tests (no camera; firmware only through `FW_PROFILES_CACHE`,
`WIFISYNC_FIRMWARE_DIRS`, `WIFISYNC_RESOLVER_EXTRA`):

```bash
python -m unittest tests.test_wifisync_resolver        # self-test, table, oracle (skips without firmware)
python -m tools.research.wifisync_resolver_check --fuzz 300   # the oracle table -> artifacts/tests/wifisync-resolver/receipt.json
python -m tools.research.wifisync_resolver_sigs --check       # the signature table is what the files give
python mods/wifisync/test_resolver_unicorn.py                 # Cortex-A5 Thumb, real libraries at three bases
```

On the cached firmware sets the resolver gives `tools/fw_profiles`' values and the
camera profiles' values for `ConPutWriteStill`, the six Fsys entries, the `open` and
`close` GOT slots, `/sys/power/state` and the PLT stubs: 62 comparisons a set, none
differing, on the ILCE-6400 `8.2.5.7` and `8.2.6.0`, ILCE-6100, ILCE-6400A,
ILCE-7RM3A, ILCE-7C, ZV-E10, ILCE-6600 1.10 and ILCE-7M3 4.04 sets; the ILCE-6700 is
refused as 64-bit (the oracle has no value there either).

### Generic capture trampoline

One trampoline for every body instead of one per profile, used with
`resolver=decide`. `ConPutWriteStill`'s first 12 bytes, its literal at `+0x10C` and
its resume point `+0x0C` are the same on the nine originally checked `libmpr.so` images.
`wifisync_trampoline.c` is compiled once and holds no library address. At ON, from
the site the resolver found, `ws_tramp_prepare()` writes two words in the mod's own
code area (RWX, as Mod Loader v2 maps it; 0 in the package, so the packer relocates
nothing): `site + 0x10C` and `site + 0x0C | 1`. The trampoline saves `r0`-`r3`,
`r12`, `lr` and the APSR flags, calls `ws_hook_note()`, restores them, replays the
12 bytes and resumes at `site + 0x0C`.

- Of the 12 bytes only `ldr r1, [pc, #0x100]` at `+0x0A` reads the PC: the
  trampoline reads that word through its address at call time, as the dynamic linker
  relocated it. `ws_tramp_prepare()` refuses a site that is not 4-aligned.
- Order, unchanged: words first (each followed by a barrier), then `site_change()`'s
  three steps for the jump, then a read-back; at OFF the original bytes back by the
  same three steps, only over our jump; the words are never cleared (a thread may
  still be inside).
- If a word is still 0, the trampoline returns to the caller, as the return stub
  does, instead of jumping to 0.

Tests: `test_wifisync_trampoline.py` builds it with the mod's flags, loads it at two
addresses and maps `ConPutWriteStill` at four bases; it runs prepare, install and
restore, then the call from the site to the return to the caller, every call out of
the function stopped at its entry: the hooked path must record the same registers,
flags, VFP registers and live stack as the original one, write only the stack and
the callback's counter, and run the callback once. Always on a synthetic function;
on each firmware set given, on its own `libmpr.so`. `resolver=decide` has not run on
a camera.

## Install (RAM-only)

One file for every body the package covers:

| Bodies                                                                                                                                  | File                           |  Size (B) | SHA-256                                                            |
| :-------------------------------------------------------------------------------------------------------------------------------------- | :----------------------------- | --------: | :----------------------------------------------------------------- |
| ILCE-6400 2.00 (both builds), ILCE-6400A 1.01, ILCE-6100, ILCE-6600 1.10, ILCE-7RM3A, ILCE-7M3 4.04, ILCE-7C 2.00 and 2.03, ZV-E10 2.02 | [`WiFiSync.mod`](WiFiSync.mod) | `200,152` | `1c615421da94a7c268a33d72e293ce244e2edbff2f47dde253bd26c7aba79a79` |

The tracked file is the ten-profile build from [E0841](../../docs/evidence/0841-a7c-203-cine422-silent-wifisync-and-qemu-e2e.md). Its presence does not establish a
camera run. [Untested bodies](#untested-bodies), including ILCE-7C and ZV-E10, default to
a dry run. The optional card watcher still requires its own prerequisites.

Where to get it:

- **Desktop Mod Manager** lists WiFiSync for ILCE-6400, ILCE-6400A, ILCE-7C 2.03 and ILCE-7M3.
- **Look Lab for Android** selects its pinned package for either identified ILCE-6400 build.
  ILCE-6400A installation remains computer-only.
- **Other profiles** have separate [loader and verification limits](#camera-profiles).
  A loader target alone does not establish a working WiFiSync session.

The Mod Manager and the phone copy only `WiFiSync.mod` into camera memory. `wifisync.cfg`
goes on the card by hand (step 1). Without it the access point uses a published password
(`/status` `weak_passphrase` 1): anyone nearby who knows it can join and fetch the photos.

1. Copy to the card root:
   - `WiFiSync.mod` → `E:\mods\WiFiSync.mod` (not needed when the Mod Manager or the
     phone installs it)
   - `wifisync.cfg` → `E:\mods\wifisync.cfg` (edit SSID/PSK first; `#` comments,
     blank lines and CRLF line ends are fine; up to 2,047 bytes are read. Builds
     before this fix froze the camera at ON as soon as the file had a comment, a
     blank line or a line without `=` (the parser looped forever inside `ws_on()`
     on the menu thread), and read only 767 bytes, so `folder=` in this example
     was never reached). `nvram=`, `country=` and `allow_2g=` go on to `ap.sh`
     through the mod's effective cfg (earlier builds dropped them, so `ap.sh`
     always took its defaults); `nvram=` is best left unset, so that the camera
     profile's radio file is used (a name that does not exist refuses ON:
     `nvram_missing` in `ap.log`, `ap_rc` 6), and a value with a leading `/`, `-`,
     `..` or a character other than letters, digits, `.`, `_`, `-`, `/` is ignored,
     as is a `country=` other than up to 7 letters, digits and `/`
   - optional lines of `wifisync.cfg`, each alone on its line with no space around
     `=` and near the top of the file (only the first 2,047 bytes are read):
     - `capture_hook=off`: the [card watcher](#card-watcher-no-capture-hook)
     - `pin_read=off`, `wl_reg_on=group,bit`: [Wi-Fi power pin from the camera](#wi-fi-power-pin-from-the-camera)
     - `allow_untested=1`: [Untested bodies](#untested-bodies)
     - `resolver=decide`: [Universal mode](#universal-mode); never run on a camera
     - `clock_set=on` (or `1`; default `off`): `POST /clock` may set the camera's
       clock; `clock_mode=1` (default) or `2`: the udate set mode it sends (1 is
       inferred to be the menu's set, 2 the phone auto-correction). `/status`
       reads the clock either way. Not yet tried on a camera
   - optional `wifisync_ap.sh` → `E:\mods\wifisync_ap.sh` (overrides the embedded script)
2. Install/load Mod Loader v2 as usual (`tools/research/install_mlv2.py` or the
   Mod Manager GUI). The `.mod` is RAM-only; a camera restart unloads it.
3. Camera menu → tab 7 (`Mods`) → `WiFiSync` → press center to switch **ON**.
   The first ON takes a few seconds (module load + AP start).
4. Join `A6400-5G-SYNC` from the phone/PC and open `http://192.168.122.1:8765/status`.

**Turn WiFiSync OFF before powering the camera off.** OFF drops the AP,
unloads `bcmdhd` and drives WL_REG_ON low.

## Protocol (TCP `:8765`, no TLS — WPA2-CCMP protects the link)

| Endpoint                         | Method | Purpose                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| -------------------------------- | ------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `/status`                        | GET    | JSON: `camera_id`, `fw`, `target`, `build`, `model` and `firmware` (the camera the package is for, see [Without the suspend hook](#without-the-suspend-hook)), `queue_len`, `queue_head`, `ack`, `power_state`, `ap_chanspec`, `ap_width`, `captures`, `files_served`, `errors`, `uptime_ms`, the camera's own clock read live on each request (`camera_time`, local `YYYY-MM-DDTHH:MM:SS`, null when the mod did not find the clock functions at ON, the read failed or the camera's date is unset; `camera_tz_min` and `camera_dst_min`, minutes, null when the read failed or the area is unset; `clock_set`, the `clock_set=` flag), `next_index`, `discovering`, and for a progress bar `queue_ready` (files still to fetch; unlike `queue_len` it skips a `.JPG` superseded by its `.ARW`) and `bytes_pending` (their total size, may exceed 2^32), `ap_up` (the mod's view of the AP), `ap_rc` (last `ap.sh` exit code; 124 = timed out and killed; in STA mode 7 = not associated within 8 s, 8 = no DHCP address within 2 s plus what the association left of its 8 s, 9 = STA not tried: no `sta_ssid`, or no DHCP client in the firmware and no `static_ip` (see [Known limits](#known-limits)); a STA `up` gets 20 s of the 30 s cap, and after a 7, 8, 9 or a STA `up` cut at 20 s (124) the AP is brought up in the rest by `ap.sh up_ap`), `sta_fallback` (0, or the code of this ON's failed STA attempt: the normal AP was brought up instead and stays until OFF, also across a submenu change or an AP recovery; STA settings sent by `POST /config` or BLE are saved to the card only once the camera has joined that network), `standby_deep` (effective standby mode; the submenu overrides `standby=`), `weak_passphrase` (1: the AP passphrase is a published one, the built-in default, which a `psk` under 8 characters also becomes, or the sample of `wifisync.cfg`; anyone nearby who knows it can join, fetch and acknowledge photos; ON is not refused, `weak_passphrase 1` is logged), `ap_health` (checked every 5 s without forking: 1 wlan0 exists, 2 operstate up, 4 bcmdhd loaded, 8 wpa_supplicant alive, 16 operstate down), `last_ap_action`, `last_ap_ms` and `worker_beat_ms` (uptime ms), and `ack_mode` (`"per_file"`: a client may download and ack out of order), `acked_ahead` (records acked above the watermark) and `ring_free` (records the queue can still take, `1024 - queue_len`), the transfer timing since ON (see [Transfer timing](#transfer-timing)), `ap_recoveries` (AP recoveries since ON) and `last_recover_rc` (0 = AP back; otherwise `ap.sh up`'s code, 126 = stopped by OFF, 254 = WLAN chip not powered; 122 = refused, the chip may be dead, 123 = an older `ap.sh` call of ours still alive), `chip_dead` (0, or why the chip may be dead: 1 the kernel logged SDIO failures, 2 the driver stayed loaded across a camera suspend, 3 found dead before an OFF, 4 without the hook, OFF found no look by the worker for more than 10 s), `restart_needed` (1: the chip is dead with our modules loaded, Wi-Fi stays off until the camera restarts), `wakes` (camera wakes seen since ON), `suspend_hook` (1: the pre-suspend teardown is armed), `suspend_protection` (`"hook"`, `"unavailable for this firmware build"` or `"none"` while OFF), `listing_abandoned` (card listings cut this ON, see [Card listings](#card-listings)), `presuspends` and `last_presuspend_rc` (`ap.sh suspend`'s code, 0 = nothing of ours loaded, 122 = chip already dead, 123 = an older call still alive), `catalog` (1: the [card catalog](#card-catalog) routes below exist; absent in older packages), `catalog_pages`, `catalog_cut` (catalog requests whose listing was cut: its time bound or a card that could not be read), `cfiles_served`, `cpreviews_served`, `capture_mode` (`hook` or `watcher`), `capture_reason`, `settling` and `folder_switches` ([Card watcher](#card-watcher-no-capture-hook)), and of the resolver at ON `resolver_mode`, `resolver_shadow`, `resolver_differs`, `resolver_found` ([Universal mode](#universal-mode)), `wl_reg_on` and `pin_source` (the Wi-Fi power pin in use and where it came from), and the body as read at ON with its trust and run mode ([Untested bodies](#untested-bodies)): `body_code`, `body_name`, `system_version`, `os_build`, `trust`, `mode`, `mode_reason`, `allow_untested` |
| `/log`                           | GET    | The last 32 log lines kept in RAM, oldest first, as `ms message value`, where `ms` is the monotonic clock since the camera booted (not since ON, unlike `uptime_ms`, `last_ap_ms` and `worker_beat_ms` in `/status`) (`ap_call_up` is logged before each `ap.sh` call, `ap_timeout` and `ap_rc` after it); each request adds `req <route> <seq> <range start>` before it is served and `req_end <rc> <ms>` after it. The same lines go to `/tmp_bt/mods/wifisync.log`, which stops just under 64 KiB with one `log_full` line                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `/events?since=N`                | GET    | Long poll (20 s): returns immediately when a scan enqueues a photo or the capture hook fires (`"woke":true`; after a bare capture notice `head` may not have advanced yet)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `/manifest?since=N`              | GET    | Bounded page of unacknowledged files (`seq_id`, `name`, `ext`, `size`, `mtime`, `crc32` or `null`, and last `folder`: the DCF folder the card scan found the file in, e.g. `"100MSDCF"`, kept if the watched folder changes later, `null` when the watched folder is not a DCF folder; absent in older packages). `folder` and `name` are the photo's key in the [card catalog](#card-catalog) (`/cfile/<folder>/<name>`)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `/file/<seq>`                    | GET    | Stream with `X-File-Size`, whole-file `X-CRC32`, `Accept-Ranges: bytes`; `Range: bytes=<start>[-<end>]` returns `206` (an end past the file means the rest of it, an end below the start makes the Range ignored, a start at or past the end gives `416`)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `/ack/<seq>`                     | POST   | Body `{"size":N,"crc32":"hex"}`; reads the file's size on the card again first (a file that changed since it was served, still being written, answers `409` `file_changed` and the next `/file` sends the whole photo), then verifies and acknowledges that one file; the watermark `ack` in the answer moves over the run of acknowledged files from the bottom; idempotent                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| `/preview/<seq>`                 | GET    | Embedded JPEG of a queued `.ARW` (`image/jpeg`, exact `Content-Length`, `X-Preview-Offset`); `404` for a `.JPG`, an unknown seq or no preview; `422` with an error code for a malformed file; read-only, the queue is not touched                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `/catalog?after=<key>&limit=<n>` | GET    | A page of every photo of the card, by folder then name, independent of the queue; see [Card catalog](#card-catalog)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `/cpreview/<folder>/<name>`      | GET    | By name: the embedded JPEG of an `.ARW` (as `/preview`), or the EXIF thumbnail of a `.JPG`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `/cfile/<folder>/<name>`         | GET    | By name: the whole file or a `Range`, with the headers of `/file/<seq>`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| `/cinfo/<folder>/<name>`         | GET    | By name: the size now and the CRC-32 (`?crc=1` computes a missing one)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `/isp/status`                    | GET    | Live ISP tables, ILCE-6400 2.00 8.2.6.0 only: reads them through `/dev/mem`, writes nothing. Every other body and build, 8.2.5.7 included, answers `{"supported":false}` without opening `/dev/mem`                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `/isp/matrix`, `/isp/reset`      | POST   | Write the live ISP tables through `/dev/mem`, only with `isp_write=1` in `wifisync.cfg`; otherwise 403 `isp_write_off` and nothing is written. Where `/isp/status` says `"supported":false` (8.2.5.7 included) nothing is written: matrix answers 501 `isp_unsupported`, reset is a no-op                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `/clock`                         | POST   | Set the camera's clock: body `{"time":"YYYY-MM-DDTHH:MM:SS","tz_min":N,"dst_min":N}` (all required; local time, year 2000 to 2037 (udate resets a later year to its default date yet answers 0), a real calendar date; offsets -1440 to 1440). One udate set message (cmd 0, `clock_mode`), then Sony's backup sync; 200 with a read-back `{"camera_time","camera_tz_min","camera_dst_min"}`. 403 `clock_set_off` without `clock_set=on` (nothing sent), 501 `clock_unsupported` when ON did not find the clock functions (`rs_clock` in the log), 400 `clock_body` for a bad body, 400 `clock_refused` when the clock unit refuses the values, 502 `{"error":"set_failed","result":N}` (the send's return, else the camera's result word). Not yet tried on a camera                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |

Seq numbers keep increasing across OFF/ON: OFF saves the highest seq ever
assigned (`ack=` in `/tmp_bt/wifisync/state.txt`) and the next ON numbers
from there, so a seq a client saw in a manifest never names another photo
(before, the photos listed but not acked got their seqs again, possibly on
other files). A saved seq above 2^31 - 1 is taken as corrupt and numbering
restarts (the queue loops would never end at 4294967295).

### Transfer timing

Summed over every `/file` stream since ON, aborted ones included, so a slow
transfer can be split into card reads and network sends:

| Field                            | Meaning                                                                                                                               |
| -------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------- |
| `xfer_kib`                       | body bytes sent by `/file`, in KiB                                                                                                    |
| `xfer_read_ms`                   | time in `Fsys_Read` while streaming (card read rate: `xfer_kib / xfer_read_ms`)                                                       |
| `xfer_crc_ms`                    | time computing CRC-32 while streaming                                                                                                 |
| `xfer_send_ms`                   | time in `send`; it grows when the socket buffer is full, i.e. when the network is slower than the card                                |
| `xfer_reads`, `xfer_read_max_ms` | `Fsys_Read` calls while streaming (cost per call: `xfer_read_ms / xfer_reads`) and the slowest one                                    |
| `xfer_skip_ms`                   | reading the prefix a `Range` skips (Fsys has no qualified seek)                                                                       |
| `xfer_precrc_ms`                 | whole-file CRC passes outside a stream: an `/ack` with a CRC for a file only fetched in bounded ranges (a resume no longer needs one) |
| `tcp_sndbuf`                     | `SO_SNDBUF` the kernel granted on the last connection (the mod asks for 512 KiB)                                                      |

The RAM log (`/log`) keeps the same split per file (`serve_read_ms`,
`serve_crc_ms`, `serve_send_ms`, `serve_ms`) for the last few files.

The PC client resumes with `Range: bytes=<.part size>-`, verifies size + CRC-32,
renames atomically and only then POSTs the ack.

`X-CRC32` on `/file/<seq>` is the literal `pending` when the server does not
hold the file's CRC yet: it computes the CRC during that same stream and has
it once the last byte is sent. This holds for a whole file and for a resume
(`Range: bytes=<start>-`): the skipped prefix is read once, for the skip and
the CRC together, instead of a whole-file CRC pass first. A client must not
compare the header with `pending`; the reference client then reads the CRC from
`/manifest?since=<seq-1>` before renaming the `.part` file, and `/ack` checks
the CRC it sends. A bounded range that stops before the end of the file leaves
the CRC pending; an `/ack` carrying a CRC then computes it (one read of the
file) before comparing.

## Embedded preview (`/preview/<seq>`)

For the phone's instant preview of a RAW file. A Sony `.ARW` is a TIFF file;
the mod reads its first 64 KiB, walks the IFDs and streams one embedded JPEG
in a single forward pass (Fsys has no qualified seek).

Which JPEG: the `JPEGInterchangeFormat` pair (`0x0201`/`0x0202`) of **IFD0**,
the ARW preview slot (1616x1080 on the A6400 per E0789; also 1616x1080, 218 to
559 KB, in five ILCE-7M5 files checked locally; a real A6400 `.ARW` is still to be
checked). Only if IFD0 has no usable
pair: the largest pair of the IFD0 chain and IFD0's SubIFDs. A pair over
2 MiB is never chosen, so a near full-size JPEG (the ILCE-7M5 keeps a 2.5 to
5 MB one in IFD2) is not sent as a preview.

| Answer                                                                                                                                 | When                                                                           |
| -------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------ |
| `200`                                                                                                                                  | the JPEG, exactly `Content-Length` bytes, after its `FF D8` marker was checked |
| `404` `not_arw` / `unknown_seq` / `no_preview`                                                                                         | a `.JPG` entry, a seq not in the queue, or a TIFF without a pair               |
| `422` `not_tiff` / `bad_ifd` / `ifd_too_many_entries` / `ifd_loop` / `preview_out_of_range` / `preview_too_large` / `preview_not_jpeg` | a malformed or truncated file                                                  |
| `503` `open_failed` / `read_failed`                                                                                                    | Fsys refused the read                                                          |

Bounds: no heap; the 64 KiB header is read into the existing streaming
buffer; at most 8 IFDs visited and 256 entries per IFD; every offset and
length is checked against the header buffer and the file size before use; a
JPEG must be 4 bytes to 2 MiB. IFDs past the first 64 KiB are skipped.

## Card catalog

The queue sends new photos. The catalog lets the phone see every photo of the card and fetch a
preview or a file by name when the user asks, without the queue: nothing is queued, acknowledged
or recorded by these routes, and `/manifest`, `/file/<seq>`, `/ack` and `/preview/<seq>` answer as
before. A phone checks `"catalog":1` in `/status` before using them.

No passphrase lock on these routes (the owner's choice). With a published passphrase
(`"weak_passphrase":1` in `/status`: the built-in default, which a `psk` under 8 characters also
becomes, or the sample of `wifisync.cfg`) anyone who joins the camera's access point can list the
card and fetch any photo of it, as they can already fetch and acknowledge the queued ones. To keep
others off the access point, set a `psk` of your own (8 to 63 characters) in `wifisync.cfg`, then
turn WiFiSync OFF and ON; `/status` then says `"weak_passphrase":0`.

What the app gets besides a `200` (all `Content-Type: application/json`, `Connection: close`):

| Answer                                                       | Routes                          | When                                                                                                               | What the app does                                          |
| ------------------------------------------------------------ | ------------------------------- | ------------------------------------------------------------------------------------------------------------------ | ---------------------------------------------------------- |
| `400 {"error":"bad_after"}`, `400 {"error":"bad_limit"}`     | `/catalog`                      | `after` or `limit` not as below                                                                                    | fix the request                                            |
| `400 {"error":"bad_path"}`                                   | `/cpreview`, `/cfile`, `/cinfo` | not `<DCF folder>/<DCF name>`                                                                                      | fix the request                                            |
| `404 {"error":"not_found"}`                                  | `/cpreview`, `/cfile`, `/cinfo` | no such file now                                                                                                   | drop it from its view                                      |
| `409 {"error":"file_changed"}`                               | `/cinfo?crc=1`                  | the file changed while it was read                                                                                 | ask again later                                            |
| `503 {"error":"busy"}`                                       | `/catalog`                      | no folder could be walked whole: the 6 s bound, or the card could not be read (not mounted, removed, a read error) | keep what it has, retry after a pause; never an empty card |
| `503 {"error":"open_failed"}`, `503 {"error":"read_failed"}` | `/cpreview`, `/cfile`, `/cinfo` | the file could not be opened or read                                                                               | retry later                                                |
| connection closed, no answer                                 | all four                        | OFF came during the request                                                                                        | as for any route                                           |

### Names

Only `A:/DCIM/<folder>/<name>` is reachable:

- `<folder>`: a DCF folder, 3 digits 100 to 999 then 5 of `A`-`Z`, `0`-`9`, `_` (`100MSDCF`);
- `<name>`: a DCF photo, 4 of `A`-`Z`, `0`-`9`, `_`, a number 0001 to 9999, then `.JPG` or `.ARW`
  (`DSC00001.JPG`, `_DSC0001.ARW`).

A request names exactly `<folder>/<name>` (21 characters, folded to upper case); anything else
(another root, `..`, `%`-escapes, a longer or shorter name, a query after it) answers
`400 {"error":"bad_path"}` before any Fsys call. Both parts are 8.3 names, so the camera's Fsys
opens them as they are (it does not open a name longer than 8.3 on FAT32; see `wifisync_ap.sh`).

### `GET /catalog?after=<key>&limit=<n>`

One page of the card's photos in folder order, then name order (byte order of the upper-case
names), the entries after `after`:

- `after`: empty or absent (from the start), `<folder>` (after everything of that folder) or
  `<folder>/<name>` (after that photo; it need not exist); `%2F` is read as `/`. Anything else:
  `400 {"error":"bad_after"}`.
- `limit`: 1 to 500 entries, 100 when absent or 0, a larger value is taken as 500; not a number:
  `400 {"error":"bad_limit"}`.

An exchange with the emulated camera of [Verified](#verified) (line breaks added):

```http
GET /catalog?limit=3 HTTP/1.1

HTTP/1.1 200 OK
Content-Type: application/json

{"after":"","limit":3,"files":[
 {"folder":"100MSDCF","name":"DSC00001.JPG","ext":"JPG","size":3746,"date":"2026-11-02T12:01:02","protected":false},
 {"folder":"100MSDCF","name":"DSC00002.ARW","ext":"ARW","size":120002,"date":"2026-11-03T12:02:04","protected":false},
 {"folder":"100MSDCF","name":"DSC00002.JPG","ext":"JPG","size":3746,"date":"2026-11-03T12:02:04","protected":false}],
 "count":3,"next":"100MSDCF/DSC00002.JPG","done":false,"seen":3006,"ms":45}
```

| Field                           | Meaning                                                                                                                                       |
| ------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------- |
| `files[].folder`, `name`, `ext` | the photo, as the routes below take it (`ext` is `JPG` or `ARW`)                                                                              |
| `files[].size`                  | bytes, from the directory entry                                                                                                               |
| `files[].date`                  | the FAT directory entry's write date and time as the camera stored them (camera local time, no zone, 2 s steps), `null` when not a valid date |
| `files[].protected`             | the FAT read-only attribute; `null` if a listing gave no attribute (not on the camera)                                                        |
| `count`                         | entries in this page                                                                                                                          |
| `next`                          | the `after` of the next page: the last entry's key, or the request's `after` when the page is empty                                           |
| `done`                          | `true`: no photo after `next` when the page was made                                                                                          |
| `seen`, `ms`                    | directory entries the listings went through, and the time the page took                                                                       |

Not listed: other extensions, names that are not DCF names, folders, files of 4 GiB or more, and
files under 1,024 bytes (`.JPG`) or 100,000 bytes (`.ARW`), as the queue's completeness floor
(still being written). New photos land after `next` as long as their names sort after it (the
camera numbers upwards, and a new folder gets a higher number): calling again with the last
`next` lists them. A photo written before the cursor (a numbering reset) is seen only by a sweep
from the start.

How a page is made: Fsys gives a folder's entries in directory order and nothing is kept between
requests, so each page lists `A:/DCIM`, then walks the folders it needs, whole, in name order from
the one of `after`, keeping the `limit` smallest names above `after` (a heap in the streaming
buffer, which no request uses meanwhile). A page of a 3,000-photo folder is one walk of its
3,000 entries; a sweep of that folder in pages of 500 is six walks. Bounds:

- every walk sleeps 5 ms after each 50 ms of FindNext work, like the folder listings, and stops
  at OFF, a suspend or 12,000 entries;
- a card that cannot be read is never an empty one: only Fsys's "no (more) entry" (code 2, read
  statically in `libInfraFsys.so` `8.2.5.7`) ends a folder, or says there is no `A:/DCIM` (then
  `200` with no file, `done` true). Any other code (`0x80000030` the drive is not mounted,
  `0x80010002` its state bits `0x140` are set, other PrFILE errors) cuts the walk like the time
  bound below, and the log gets `cat_fsys_err <code>`. Once per ON the log also gets
  `walk_end <code>`, the code that ended the first folder walk (2 expected), so a first camera
  run shows it. The queue's own listings keep taking any code as the end of the folder, as before;
- a walk asks every 128 entries, and between folders, whether the client left (or OFF came); then
  it stops and nothing is answered (`client_gone` in `/status` counts it);
- all the walks of one request stop at 6 s (`WS_CAT_BUDGET_MS`). A walk cut part way is not used:
  when no folder could be walked whole the answer is `503 {"error":"busy"}` (retry later);
  otherwise the page ends after the last folder walked whole, `done` false. `catalog_cut` in
  `/status` counts them. A folder whose one walk needs more than 6 s cannot be listed: at 1 ms a
  FindNext (the adapter shim's figure) that is past about 5,400 entries;
- the page body is built in the streaming buffer too (up to 500 entries fit in its 256 KiB);
- the worker serves nothing during a page; its maintenance (the new-capture scan) runs after each
  request, as after any other, so a phone paging through the card does not hold the queue back
  by more than one page.

Where `date` and `protected` come from: Sony's `Fsys_FindFirst`/`Fsys_FindNext` fill a find
information block at the start of the caller's 2,112-byte buffer. In `libInfraFsys.so`
`PrFILE_fsfirst` and `PrFILE_fsnext` call one helper (`0x1D930` in the `8.2.5.7` and `8.2.6.0`
builds, `0x1D990` in the ILCE-6400A `8.2.7.6` build) that copies it from PrFILE's DTA at `+0x30`:
`+0x00` the name pointer (the mod's existing use), `+0x08` the size (64 bits), `+0x10`/`+0x12` the
creation date and time, `+0x14`/`+0x16` the write date and time, `+0x18` the access date, `+0x26`
the attribute byte. PrFILE fills that DTA from the directory entry (its bytes `0x18`/`0x16` for
the write date and time, `0x0B` for the attributes), in the same way in the three library builds
the camera profiles use; the ILCE-6100 and ILCE-7RM3A have the `8.2.6.0` file. The emulator run
below read every entry's date and read-only bit back through the camera's own code. Not checked:
a real camera; an exFAT card (SDXC, 64 GB and up), whose entries PrFILE loads by another path
into the same DTA fields; whether the camera's Protect function sets the read-only attribute.

### `GET /cpreview/<folder>/<name>`

The answers of `/preview/<seq>` (`200` `image/jpeg` with `X-Preview-Offset`, `404`, `422`, `503`)
for any photo of the card, plus `400 bad_path` and `404 not_found` (no such file):

- `.ARW`: the same JPEG as `/preview/<seq>` (IFD0's, else the largest pair under 2 MiB);
- `.JPG`: the thumbnail of its EXIF segment (APP1, IFD1's JPEG pair; DCF asks for a 160x120 one),
  found in the first 64 KiB and inside that segment; `404 no_preview` without one, `422 not_jpeg`
  for a file that does not start with SOI. A large preview kept at the end of the file (MPF) is
  not served: reaching it means reading the whole file. Not checked on a real A6400 `.JPG`.

### `GET /cfile/<folder>/<name>`

The whole file, or a `Range` of it, with the headers and the rules of `/file/<seq>` (`200`/`206`,
`416`, `X-File-Size`, `X-File-Name`, `Accept-Ranges`, `X-CRC32`), plus `400 bad_path` and
`404 not_found`. `X-CRC32` is the CRC-32 of the whole file when an earlier read of it to its end
(a `/cfile` stream or `/cinfo?crc=1`) found the file as it is now, else `pending`: this stream
computes it when it reaches the end (a whole file, or a resume `Range: bytes=<start>-`, whose
skipped prefix is read once for both), and `/cinfo` gives it afterwards. The last 16 CRCs are kept
in RAM, until OFF, each with the file's size and change stamp before that read; it is kept only
if both are the same after the read (the file was not being written). The change stamp is the
file's creation and write dates and times as `Fsys_Stat` gives them (the access date left out;
offsets read statically in `libInfraFsys.so` `8.2.5.7`, where `Fsys_Stat` hands its buffer to
`PrFILE_fstat`), so a photo deleted and taken again under the same name, even with the same size
(an uncompressed `.ARW` always has it), does not get the old CRC.

### `GET /cinfo/<folder>/<name>[?crc=1]`

```json
{
  "folder": "101MSDCF",
  "name": "DSC00004.ARW",
  "ext": "ARW",
  "size": 300000,
  "crc32": "6dec2dd3"
}
```

(from the host server, after a `/cfile` of that file).

`size` is the file's size now (Fsys_Stat); `crc32` the kept CRC if the file still has the size
and change stamp it had when that CRC was computed, else `null`. With `?crc=1` the file is read
now, always (one paced read, stopped if the client leaves), and that CRC is answered and kept;
if the file changed during the read the answer is `409 {"error":"file_changed"}` and nothing is
kept. A client checks a download with `/cinfo` first and asks `?crc=1` only when `crc32` is
`null` (a download made of bounded ranges), as `/manifest` serves the queue's CRCs.

### Verified

Offline: the portable checks (paging in order over scrambled listings, a folder appearing between
pages, `after` and `limit` rules, names refused, the time bound, a file-system error on `A:/DCIM` and
on a later folder, a client leaving inside a walk and between folders, `/cfile` Range and CRC,
`/cinfo`, `?crc=1`, a same-size rewrite and a rewrite during a read, the catalog served with a
published passphrase, previews by name of an `.ARW` and of a `.JPG` with and without EXIF, the `/manifest`
folder), the same on Cortex-A5 in Unicorn, the host matrix over TCP (a 3,000-photo folder and three
others: every photo once, in order, stable across page sizes, 16 names outside the catalog
refused; the catalog served with the sample passphrase, an unreadable folder or `A:/DCIM` `503`, a same-size rewrite
with no stale CRC, each `/manifest` entry's folder reaching the same bytes through `/cfile`), and
the adapter shim (`wifisync_mod.c`'s walk: a page of 500 over 3,000 entries at 1 ms a FindNext in
3.3 s with a sleep every 50 ms, the six pages of the folder, a capture during the sweep queued
between pages, a walk too slow for the budget a `503` within 6 s; Fsys codes 2, `0x80000030` and
`0x80010002` through the walk, the queue's walk unchanged; the change stamp from the stat buffer;
the catalog served with the built-in passphrase).

Emulator, 2026-12-01: the first package (`2e96aa01`) in the ILCE-6400 `8.2.5.7` emulator (QEMU
`sony-a6400`, Mod Loader v2, BCM4339 model), ON from the menu (`camera_profile 2799968002`,
`capture_hook 1`, `ap_rc 0`, `suspend_hook 1`, `mod_active 0`), a 4 GiB FAT32 card made by
`tools.research.qemu_media.create_sdhc_fat32_image` with 2,000 `.JPG` and 1,000 `.ARW` in
`100MSDCF` and 4 photos in `101MSDCF`, each directory entry given a write date and time from its
number and the read-only bit on every seventh. Through the camera's own Fsys:

- `/catalog` in pages of 500: 3,004 photos in 7 pages, every entry equal to the card's (folder,
  name, extension, size, date, read-only), `done` on the last page; 3,006 directory entries a
  page in 24 to 62 ms (guest clock, 70 pages); the worker thread used 58% of one CPU while a
  client asked for those 70 pages back to back with no pause;
- `/cpreview` of an `.ARW` and of a `.JPG`'s EXIF thumbnail, `/cfile` whole and in two ranges,
  each CRC-32 equal to the file's; `X-CRC32: pending`, then known from `/cinfo` and on the next
  `/cfile`;
- 9 names outside `A:/DCIM/<folder>/<name>` (`..`, `%2F`, `MODS/WIFISYNC.CFG`, a long name)
  answered `400`; the configuration file was never served;
- the queue went on beside it (79 photos queued, `errors` 0); OFF from the menu logged
  `worker_stop`, `capture_hook_removed` and `mod_off`; no kernel Oops.

FindNext cost there: about 15 microseconds an entry, against the 1 ms the adapter shim assumes.

Emulator, 2026-12-01, the package `2ac88fb0` (this code plus a passphrase lock on these routes,
removed since by the owner's choice), same emulator and card generator, the card's `wifisync.cfg`
with a passphrase of its own:

- ON logged `walk_end 2`: the real firmware's `Fsys_FindNext` ends a directory with code 2;
- `/catalog` in pages of 500: the 3,004 photos in 7 pages equal to the card's, `done` on the last
  page (29 to 46 ms a page); no `cat_fsys_err`;
- `/cfile` of a `.JPG` (`X-CRC32: pending`), then `/cinfo` gave its CRC and the next `/cfile` sent
  it: the change stamp read the same through the two `Fsys_Stat` calls; an `.ARW` read in a
  bounded range gave `crc32` `null`, then `?crc=1` its CRC;
- the card removed (QMP `blockdev-remove-medium`): `/catalog`, `/catalog?after=100MSDCF` and
  `?after=101MSDCF` answered `503 {"error":"busy"}`, the log `cat_fsys_err 2147483697`
  (`0x80000031`), `/cinfo` `404 not_found` (by its code, the package before answered `200` with no file
  and `done` true there; not run);
- while it was out, one `.JPG`'s FAT write time was changed on the image (same bytes, same size);
  card back: `/catalog` `200` again, that `.JPG`'s `crc32` `null` (its stamp changed) and its
  `date` the new time, while the `.ARW` left alone kept its CRC;
- `/manifest` entries ended with `"folder":"100MSDCF"`, and `/cfile/100MSDCF/DSC00001.JPG` gave the
  bytes of `/file/1`;
- after the card came back the emulated screen stayed black and the menu did not answer, so the
  next check ran after a fresh boot with that card, its `wifisync.cfg` now without `psk` (the
  built-in passphrase): ON logged `weak_passphrase 1`, the four routes answered
  `403 {"error":"weak_passphrase"}` (the lock removed since), `/manifest` `200`; OFF from the
  menu logged `worker_stop`, `capture_hook_removed` and `mod_off`; no kernel Oops in either boot.

## Smart Single-Best

One DCF stem (`DSC0xxxx`) produces at most one transfer:

| Camera wrote    | Queued              |
| --------------- | ------------------- |
| `.JPG` only     | `DSC0xxxx.JPG`      |
| `.ARW` only     | `DSC0xxxx.ARW`      |
| `.JPG` + `.ARW` | `DSC0xxxx.ARW` only |

A late `.ARW` supersedes an already queued `.JPG` of the same stem; the
superseded record is skipped by the ack watermark.

## Per-file acknowledgements

`POST /ack/<seq>` acknowledges that one file (same `size` and CRC checks as
before). The watermark `ack` (every seq at or below it is acknowledged or
superseded) then moves over the contiguous run of acknowledged records from
the bottom, so a newer photo acknowledged first no longer passes older ones
still pending.

- A client that acks in order sees exactly the cumulative behaviour of before:
  each ack moves the watermark to that seq.
- A record acked above the watermark leaves `/manifest` and `/file` answers
  `404` for it; acking it again is a `duplicate` answer.
- It still holds its ring slot until the watermark passes it: the queue holds
  1,024 records from the watermark up. `ring_free` in `/status` says how many
  more the scan can queue. A client that fetches new photos first should keep
  fetching the oldest pending one too, or new photos wait for room once the
  ring is full.
- OFF saves the highest seq ever assigned (not only the watermark), so the next
  ON never reuses a seq a client saw, and the highest stem
  acknowledged as the legacy `acked_index` floor, used only when
  `delivered.bin` is unusable.

## Discovery model

The mod reads the card through Sony's **read-only Fsys API** (`Fsys_Open` flag
`1`, `Fsys_Read`, `Fsys_Close`, `Fsys_Stat`). It lists directories with
`Fsys_FindFirst`/`Fsys_FindNext` only to find the newest DCF folder, its
filename prefix and highest number (default mode), and to list the folder at
ON (`folder=`); see [Card listings](#card-listings). The queue itself comes
from probing `DSC0<index>.ARW`/`.JPG` with `Fsys_Stat`:

- first sweep: `first_index` (default 1) + `discover_span` (9999), 128 probes
  per maintenance tick, stopped after 512 consecutive misses once a run was
  found;
- steady state: one bounded forward window (`probe_forward`, default 8) ahead of
  the last known stem — misses never move the cursor, so an idle camera does not
  walk the range;
- a capture event adds one backward resync window (`probe_back`) to catch a
  numbering reset;
- files under `min_arw`/`min_jpg` are ignored, and probing pauses while a burst
  is being written (`last_capture < 300 ms`); the sweep resumes on the same
  stem afterwards;
- a photo that exists but needs nothing (already acknowledged or already
  queued), or that the full queue (1,024 entries) cannot take yet, counts as
  part of the run, not as a miss, so the watch window lands after the last
  photo on the card even when every photo was already sent;
- photos the full queue refused wait on a separate backfill cursor, walked
  behind the watch window as the phone acknowledges: a new capture is offered
  each free slot first, and a missing stem (a deleted shot) only advances the
  walk, so a gap cannot stall it.

### OFF/ON in one camera session

OFF writes `/tmp_bt/wifisync/state.txt` (the highest seq ever assigned, so seq
numbers continue after it) and `delivered.bin` (one bit per DCF stem the phone acknowledged with
`POST /ack`, with a key of the folder and the filename prefix actually used,
and a CRC-32). `/tmp_bt` is a tmpfs, so both live until the camera powers off.

- With `folder=`, the next ON queues every photo of that folder the phone has
  not acknowledged, including photos numbered below an acknowledged one (B17:
  before, everything below the highest acknowledged number was skipped, so a
  phone that acknowledged a later seq first lost the earlier ones). A photo
  the phone acknowledged in this camera session, with or without `folder=`, is
  not queued again.
- Without `folder=`, ON still sends only photos newer than the card's highest
  number at ON.
- A missing, torn or corrupted `delivered.bin` is ignored and the old floor
  (everything up to the highest acknowledged number) applies: photos may be
  skipped, never sent twice.

`POST /ack/<seq>` records that one photo as delivered (see
[Per-file acknowledgements](#per-file-acknowledgements)); the photos below it
that the phone has not acknowledged stay queued in the current session too.

### Card listings

`Fsys_FindFirst(pattern, 0x80, buffer)` clears 2,088 bytes of its buffer and
leaves a pointer to the entry name in its first word; `Fsys_FindNext(buffer)`
moves to the next entry. This layout was read from the code and works on the
earlier POC builds; it is not a verified contract of Sony's (no struct
definition was found). Every walk:

- uses a buffer on its own thread's stack (never in the mod's state, which
  Mod Loader v2 zeroes at every ON);
- looks at 12,000 entries at most; a walk that reaches that cap before
  FindNext says the end counts as cut;
- stops when OFF or a suspend is asked, and at a deadline: 3 s for all the
  listing of one ON on the menu thread, 8 s for one listing on the worker
  (which serves nothing meanwhile; the Android app waits 10 s for an answer);
- sleeps 5 ms after every 50 ms of walking, on both threads;
- is used whole or not at all: a walk cut part way changes no folder, prefix
  or number (`dcim_listing_abandoned` in `/log`, `listing_abandoned` in
  `/status`). A cut walk of `A:/DCIM` (looking for the newest folder) counts
  the same. In folder mode the capped blind sweep applies, and the worker
  lists the folder again (up to three times, 30 s apart), falling back to
  the newest DCF folder like ON when `folder=` names one with no photo;
  once listed, the first sweep starts again over what it found. The worker
  falls back only while nothing is queued: a queued record names a file of
  the folder in use, and photos queued from a folder prove it holds some.
  Whenever a worker listing changes the folder or the filename prefix in
  use (also when the listing of the fallback folder is cut in its turn),
  the delivered record is read again for that folder and prefix and the
  sweep starts from its first stem.

A listing is trusted to name every photo of the folder, with one guard: a
listing of 1,000 entries or more is checked once it has served. Every stem
up to its highest that it did not name is probed once, under both
extensions, after the new-capture window and the refused backfill
(`listing_verified` in `/log`). The check is a net: it does not hold the AP
at full power (the idle rule below), and in a folder with many unused
numbers it lasts long (core harness, 1,530 photos over 9,900 numbers: two
hours at 30 ms a lookup, 14 minutes at 5 ms). An emulated
Fsys was seen to end a listing after 1,024 entries (`folder_files 1022`: one
32 KiB FAT directory cluster of 8.3 entries, `.` and `..` included); whether
the camera's Fsys has such a limit is not known. The host matrix lists 3,000
photos through a 1,024-entry listing, sorted and scrambled, and requires all
3,000 offered across an OFF/ON. Stems above the highest listed one are found
by the forward window, which stops at a run of more than 8 missing stems.

The first sweep tests stems against the floor of the ON (`sweep_floor`), not
the one acks raise during the session: the phone acks the new-capture
window's photos while the sweep runs, and a raised floor skipped the stems
not reached yet for the session.

The card scan runs once a second on the worker and works 150 ms at most
each time (`WS_SCAN_SLICE_MS`), so background discovery stays under about
20% of a CPU however slow Fsys lookups are (a stat in a 3,000-entry FAT
folder is not cheap). A scan has two parts: the new-capture window first,
then the walk behind it (the first sweep; later the backfill and the check
of a big listing). When a walk waits, the window stops 50 ms before the end
of the slice and the walk gets what is left of the slice, 50 ms at least
(`WS_SCAN_WALK_MS`); with nothing behind it the window keeps the whole
slice. The window looks up stems that do not exist yet, the dearest lookup
in a big folder: with the whole slice to itself it left the walk no probe
from 10 ms a lookup on (adapter shim, 3,000 listed stems at 30 ms a lookup:
the sweep still on its first stem after 120 s; a stem a scan with the
share, three at 10 ms). Each part ends after the lookup that passes its
bound, so very slow lookups make a scan longer by one stem for each part.
What a lookup costs on the camera is not measured.

The window itself is cheap now: it looks up its first stem at every scan
(where the next shot lands) and its whole width (`probe_forward`, 8 in folder
mode) only after a capture the hook reported, or every 5 s as a net
(`WS_WINDOW_NET_MS`); a whole pass cut by the scan's bound goes on at the
next scan, so it still reaches 8 stems with slow lookups. The mark only
passes a stem that was looked up in the same scan: when the part of a pass
that goes on from an earlier scan finds a photo, the stems before that part
are looked up again at once (6 at most, whatever the slice says), since a
photo may have landed on one of them in between; left to a later scan they
could be hidden for the session, once the phone has acknowledged the photo
found first. One limit is left: a pass needs time for one stem after the
first in a scan. From 75 ms a lookup (50 ms while a walk waits behind) the
first stem uses the slice, the pass does not move, and the window reaches
its first stem only, as it did before with such lookups.

Below the highest listed stem a photo the floor or the delivered bitmap
covers costs no lookup, and a stem the listing named is looked up under the
extension it saw only (the `.ARW` when one was listed, else the `.JPG`). Two
limits keep a listing that is not whole from hiding a RAW file: a stem the
listing did not name gets both lookups (the check of a big listing, the
resync behind the mark), and in a folder where the listing named any `.ARW`
a stem seen with its `.JPG` alone is looked up as `.ARW` too. A folder of
`.JPG` only costs one lookup a stem. Adapter shim, 3,000 listed photos, a
missing name 2/10/30 ms to look up and a found one half that, no phone,
about 2 minutes: 148/102/20 photos queued in the first 5 s, 1,024/1,024/566
after 2 minutes, 1%/5%/14% of the time busy; steady state with nothing new,
4 lookups a second (16 before). The idle rule (STANDBY after `idle_sec` with
an empty queue) waits while the first sweep or the refused backfill is
running, not for the check of a big listing. Core harness, a folder already
delivered, nothing to send: STANDBY 73 s after ON for 872 photos, about
150 s for 2,922 (a delivered stem costs no lookup, the sweep passes 32 of
them a scan).

With a full ring (1,024 records) nothing more can be
queued: past the first sweep the scan then does no card work until acks
free room, and in the first sweep a listing lets the first refusal end the
sweep (the rest of the listed range is walked by the backfill as room
appears). Without a listing the first sweep still probes on, time-sliced,
to find where the card's run ends.

### ON after OFF

OFF waits 4 s for the worker, then goes on (`worker_stop_timeout` when it has
not ended; the worker is never blocked in a socket call, so a single Fsys
call or folder listing of more than 4 s is the likely cause). ON
is refused (`on_refused_worker <tid>`) while that worker is still alive: its
thread id is in `/tmp_bt/wifisync/worker`, and it is taken as alive while
`/proc/self/task/<tid>/comm` reads `wifisync`. Press ON again a few seconds
later.

Mod Loader v2 zeroes the mod's whole state before the mod can refuse
(`load_code()` runs at every ON), also under a worker that outlived OFF. What
keeps that worker from crashing `im.elf`:

- the refused ON gives it back what it calls through (the Fsys callbacks, the
  streaming buffer, the clock, `should_stop`), and its session no longer
  matches, so it ends at its next check without scanning the card;
- before that, and on any path ON does not reach, every callback is read once
  and called only when not 0, the file loops keep the buffer they started
  with, and a zeroed server (`live` 0) asks every loop to stop: the worker's
  calls fail instead of jumping to address 0 (checked by zeroing the state
  inside `Fsys_Read` in the host shim);
- a folder listing keeps its find buffer on the worker's own stack.

Not covered: Sony's own code called with arguments the worker read just
before the zeroing (an Fsys call in progress finishes on valid memory; what
it returns lands in a buffer whose content may now be zero, and the client's
CRC check rejects such a copy). Keeping the whole state out of the loader's
reach would need every access to go through a pointer held outside both the
bss and the code (the loader rewrites both at ON) and outside the thread's
TLS (Sony's Fsys uses it): not done. **Wait about ten seconds between OFF and
the next ON** still applies.

The worker's 64 KiB stack is mapped once per camera session: its address is
in `/tmp_bt/wifisync/stack`, and an ON reuses it when `/proc/self/maps` still
shows it read-write and its lowest word holds the cookie the mod wrote there
(`stack_reused`). That lookup is not inlined into `ws_on()`: its 640 bytes of
buffers stay off the frame (488 bytes in the ARM build) from which the menu
thread calls Sony's Fsys.

The sender thread (it writes the large transfer buffers while the worker reads
the next ones) runs on bytes 4,096 to 12,288 of that same mapping, not in the
mod state: the loader zeroes the state at each ON, also under a sender that
outlived OFF. OFF waits up to 2 s for it (`tx_stop_timeout` when it does not
end); a sender still running stays named in `/tmp_bt/wifisync/worker`, so the
next ON is refused until it has ended. Waits on it stop after 15 s without a
byte sent, or 0.5 s after OFF asked the worker to stop (so OFF's 4 s wait for
the worker holds). Either way the sender is then marked stuck
(`tx_flush_timeout`, once), so a connection waits for it at most once: 15 s
in all, also when the wait that gave up was in the middle of a response. A
sender still holding the socket then keeps it: its fd is not closed under it
(`tx_fd_left_open`), and no `shutdown()` is called on it (a sender blocked in
`sendto()` holds the socket's lock). The worker closes that fd later, once the
sender holds no buffer any more or has ended (`tx_fd_closed`), never while it
may still be in a call on it; a sender that never comes back keeps it until
the camera restarts. Only that socket is left open: later connections do not
wait for the stuck sender again, send on the worker and close their own socket
as usual. An error of the sender on the stuck socket belongs to that
connection only: it is dropped, not reported to the connection being served.

An ON that cannot start its worker after the AP came up (`stack_mmap_failed`,
`clone_failed`) takes the AP down again and frees port 8765.

## Without the suspend hook

The hook's ranges come from the camera profiles' suspend-hook sections
(`camera_profiles/*.json`, see the [porting guide](../../docs/WIFISYNC_PORTING.md)):
at this revision those of the public updater's `im.elf` (`8.2.5.7`), of one `8.2.6.0`
dump's `im.elf` (same ranges and GOT words) and of one ILCE-6400A 1.01 `im.elf` (`8.2.7.6`).
`python tools/wifisync_hook_profile.py check <im.elf>` tells offline whether
a section fits an `im.elf`. They are read only after `fsys_resolve()` has
chosen a camera profile from the libraries (with none ON is refused first,
`on_refused_profile`), and only where `/proc/self/maps` shows them mapped.
On a body whose `im.elf` no section matches, ON goes on without the hook:
`suspend_hook_unavailable` in the log, `"suspend_hook":0` and
`"suspend_protection":"unavailable for this firmware build"` in `/status`
(`"hook"` with it). A camera sleep then cuts the chip's power under our
loaded driver, and the mod can only learn of it afterwards, in two ways:

- the sleep clock running ahead of the monotonic one (`wake_detected`). Not
  proven on a camera: the one mod log captured across a real sleep (build
  `ac57a84f`, the same comparison) has no `wake_detected` line;
- SDIO failures in the kernel log (`request_cmd52 mmcio_..._ioreg failed!`,
  about one line per millisecond after that sleep and after the one that
  crashed). The worker reads the kernel log every 5 s, and every `ap.sh`
  call reads it first. Whether those lines start by themselves on an idle
  link is not known: in both captures a transfer or a command was under way.

Once seen, the sleep is handled as a dead chip: SIGKILL to our own daemons by
pidfile and `/proc/<pid>/comm`, no ioctl, no unload, `restart_needed` 1,
Wi-Fi off until the camera restarts. Until it is seen, a command on the chip
can block in D state, and the next sleep then reboots the camera (the
captured crash: `wl` and `ifconfig`; whether a command that is the first to
touch the dead chip blocks the same way is not known). So without the hook
`ap.sh standby` and `active` (`wl pm`) are never run: the AP stays at full
power, and `standby=deep` (which is `ap.sh down` and `up` again) is refused
(`standby_deep_refused_no_hook`).

At OFF, `ap.sh down` (`ifconfig`, `wl`, `rmmod`) runs only when no sleep can
have happened since the worker's last look. The worker stamps the clocks at
each look that saw no sleep (each maintenance pass, also inside long
requests, long sends and the worker's `ap.sh` calls, so a long transfer or a
recovery is not a stalled worker). OFF logs `off_no_chip_commands <why>`, marks the chip dead,
SIGKILLs our daemons by pidfile and leaves the modules (restart the camera
to get Wi-Fi back) when: 2 the clocks that count a sleep (BOOTTIME,
REALTIME) ran more than 5 s ahead of the monotonic one since the stamp; 1
the kernel log shows a new SDIO failure; 4 the worker has not looked for more
than 10 s on the monotonic clock, taken as the shortest power-save delay
(`chip_dead` 4). During normal idle the worker looks every 200 ms, so rule 4
only fires for a worker that is stuck. The worker's own wake test also takes
REALTIME running ahead as a sleep on such a body: a date set forward while
ON reads as one (Wi-Fi off until a restart); a date set back is ignored. A
recovery (`ap_recover`) still runs `ap.sh down`, behind the kernel-log gate
only. None of these signs is proven on a camera (the one sleep logged with a
mod showed no clock gap): on such a body turn WiFiSync OFF before the camera
sleeps, and after a sleep with WiFiSync ON restart the camera instead of
pressing OFF. Build `ac57a84f`, without probe or hook, came through the one
sleep that was logged: a catch-up was under way and the AP at full power, so
it ran no command on the chip after the wake.

ON is still refused (`on_refused_hook <why>` in `/tmp_bt/mods/wifisync.log`)
when 2 one of the two GOT words is already ours and the other not, and 3 a
word was not ours at the read-back (the ON is then undone as OFF does it).
The menu still shows ON after a refused ON; there is no `/status` then.

`/status` also says which camera profile this ON uses: `camera_profile`
(its id), `target` (`ilce_6400_8257`, `ilce_6400` or `ilce_6400a`), `build`
(`8.2.5.7`, `8.2.6.0` or `8.2.7.6`), `model` (`ILCE-6400` or `ILCE-6400A`)
and `firmware` (`2.00` or `1.01`, the menu version). All come from the profile;
`build` is checked on the body, since the profile was chosen from its
libraries; `model` and `firmware` are not read from the camera. Empty on the
host server.

## How long ON, OFF and a suspend can hold Sony's threads

Every wait is bounded by the clock (the `ap.sh` caps too: a sleep that lasts
longer than asked no longer stretches them). Worst cases, from the code; the
typical times are readings of the script, not measurements:

| Where                           | Steps                                                                                                                                              | Worst case                                 | Typical   |
| ------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------ | --------- |
| ON, camera's menu thread        | card listing 3 s, `ap.sh up` 30 s, then on failure `ap.sh down` 10 s (or, when the suspend hook is lost at its read-back, the whole OFF row: 17 s) | about 43 s (about 50 s with the lost hook) | 8 to 10 s |
| OFF, camera's menu thread       | worker 4 s, a cut `ap.sh` call 3 s, `ap.sh down` 10 s                                                                                              | about 17 s                                 | 1 to 2 s  |
| Camera suspend, im.elf's thread | the worker's `ap.sh` call and a cut call, 3 s in all; `ap.sh suspend` 4 s; 0.2 s                                                                   | about 7.2 s                                | 1 to 2 s  |

`ap.sh down` stops both daemons with one shared 1 s pause. Whether Sony has a
watchdog on the menu thread or on the suspend sequence is not known; earlier
builds ran multi-second ON and OFF on the camera.

**Do not let the camera sleep during ON or OFF.** The suspend hook is
installed at the very end of ON and removed at the very start of OFF: a
camera sleep while `ap.sh up` or `down` runs on the menu thread is not torn
down (the hook cannot cut a call of the menu thread, and moving it earlier
would run `ap.sh suspend` next to that call). Set the camera's power-save
start time to one minute or more for a session.

## Power states

| State                      | What happens                                                            |
| -------------------------- | ----------------------------------------------------------------------- |
| `OFF`                      | AP down, `bcmdhd` unloaded, WL_REG_ON low                               |
| `ACTIVE`                   | AP up; `wl pm 0`                                                        |
| `STANDBY` (`standby=low`)  | `wl pm 2`, AP stays associated, wake < 200 ms                           |
| `STANDBY` (`standby=deep`) | AP down + WL_REG_ON low; needs the Phase 2.5 BLE wake (not implemented) |

`ACTIVE -> STANDBY` after `idle_sec` (default 45 s) with an empty queue.
Without the suspend hook the two `wl pm` calls are skipped (the states still
change in `/status`): see [Without the suspend hook](#without-the-suspend-hook).

Every `ap.sh` call is capped: `up` 30 s, `down` 10 s, `standby`/`active` 4 s.
Inside `up`, the waits for `wlan0` (3 s) and for the AP (5 s) are bounded by
time: without `usleep` in the camera's BusyBox they pause in whole seconds
and count each one as a second (8 pauses at most, not 30 + 25).
`up` returns 5 (`wpa_not_running` in `ap.log`) when the `wpa_supplicant` it
started is not running at the end: no AP, no success. Whether the AP reached
`wpa_state=COMPLETED` within 5 s is only logged (`ap_not_completed`), because
that state has not been seen on a camera yet. A body without `wpa_cli` (the
ILCE-6400A) gets the same 5 s wait with no request to the chip: the AP counts
as completed when our `wpa_supplicant` runs and either logged
`CTRL-EVENT-CONNECTED` to `wpa.log` or turned `wlan0`'s operstate to `up`
(`no_wpa_cli: ap_completed (wpa_log)` or `(operstate)`), else
`no_wpa_cli: ap_unconfirmed (operstate ...)`, which is not a failure; neither
sign has been seen on a camera yet. `up` also writes the four socket buffer
sizes to `/proc/sys/net` by plain redirection (neither camera's BusyBox has
`tee`) and logs which were applied (`net_buffers ... =applied`).
`up` loads the driver only with a radio file: `nvram=` when given (it must exist),
else the first of `high/bcm4339_H_14.txt` and
`2_4GHz_high_5GHz_high/bcm4339_H_H_14.txt` that exists (the second name is the
ILCE-7C, ZV-E10 and ILCE-6700 layout, same settings); with none it returns 6
(`nvram_missing <name>` or `nvram_none`) before loading or owning anything, and logs
`nvram <name>` otherwise. `compat.ko` and `cfg80211.ko` are loaded only where their
file exists (`module_absent <name>`; the ILCE-6700 has neither); a missing required
module is `module_missing <name>` and code 1.
`standby` and `active` return `wl`'s exit code.
Past the cap the script's process group is killed, `ap_timeout` is logged and
`ap_rc` reads 124. ON and OFF run on the camera's menu thread, so an `ap.sh`
blocked in the Wi-Fi driver (`ifconfig`, `wl`, `rmmod` on a wedged chip) used
to freeze the camera at OFF; now the menu thread waits at most the cap. A new
capture or a request forces `ACTIVE`.

While the AP should be up (`ACTIVE`, or `STANDBY` with `standby=low`), the
worker reads `ap_health` every 5 s. Two checks in a row with `wlan0` missing or
down, `bcmdhd` unloaded or `wpa_supplicant` dead log `ap_lost`, then the worker
(never the menu thread) recovers: bounded `ap.sh down`, the same cold start as
ON (WL_REG_ON pulse when the modules are gone), bounded `ap.sh up`, and
`ap_recover <rc>`. Attempts are spaced 5 s, 15 s, 30 s, then every 60 s until a
healthy check. A wake from sleep (the boot clock ahead of the monotonic one by
more than 5 s) logs `wake_detected` and checks at once, without the second
check or the wait. OFF stops a recovery within one 20 ms step: the `ap.sh`
group is killed and `ap_stopped` logged. When `bcmdhd` is loaded but not by
`ap.sh` (Sony's own Wi-Fi holds the chip), the recovery touches nothing and
logs `ap_recover_busy` (`last_recover_rc` 3, as `ap.sh up` would return).

### Dead chip

Sony power-save suspends Linux, and the Wi-Fi chip loses power. A driver left
loaded then waits on a dead SDIO bus (`request_cmd52 mmcio_read_ioreg failed!`
in the kernel log): any `wl` or `ifconfig` blocks in D state on `rtnl_lock`
behind bcmdhd's SDIO lock, and at the next suspend the freezer gives up on it
(`Freezing of tasks failed`, then `kernel BUG at kernel/power/suspend.c:214`
and a reboot). So the mod never issues an ioctl to a chip that may be dead:

- The chip counts as dead when the kernel log shows a new `mmcio_... failed`
  line (read with `syslog(2)`, no fork, nothing consumed: every 5 s and
  before every `ap.sh` call that would ioctl), or when the camera woke from a
  suspend with our modules still loaded. `chip_dead <why>` is logged and
  `/tmp_bt/wifisync/chip_dead` written. Lines logged up to the end of an
  `ap.sh up` that succeeded (it read the chip's bands) or of a teardown that
  took the driver away are not counted: they may come from that call's own
  `insmod` or `rmmod`. A real loss keeps logging, so it is still seen.
- Then every `ap.sh` action is refused (122). The worker sends SIGKILL to
  wpa_supplicant and dhcpd by pidfile (no fork; SIGTERM would make
  wpa_supplicant deinit through the driver; only while `/proc/<pid>/comm`
  still names the daemon, else `pidfile_stale` is logged: a pid left by a
  daemon that died may have been reused), and stops there. No `rmmod`:
  Sony's `bcmdhd` unload goes `dhd_bus_stop` -> `dhd_os_sdlock`, the lock a
  stuck `wl` was seen waiting on, so it would block in D state and the next
  suspend would reboot the camera. While our modules stay loaded Wi-Fi stays
  off until the camera restarts (which clears `/tmp_bt`): `restart_camera`
  is logged once and `/status` shows `restart_needed: 1`. If the modules are
  already gone, the AP is cold-started as at ON (`dead_modules_gone`).
- One at a time: every `ap.sh` call that timed out or was stopped is tracked
  by process group (`kill(-pgid, 0)`); while one is alive no `ap.sh` call is
  spawned (123). Mod Loader v2 zeroes the mod's state at every ON, so the
  tracked groups are also kept in `/tmp_bt/wifisync/pending` (written when a
  group is tracked and at OFF); ON is refused (`on_refused_pending <pgid>`)
  while one of them is still alive.
- WL_REG_ON is not pulsed while the modules are loaded (the existing rule):
  the SDIO commands already fail within about 1.4 ms each in the kernel log;
  what blocks is the driver's own lock, which a pulse cannot release.
- OFF first waits up to 3 s for the group of a call it just cut, so its
  `ap.sh down` is not refused (`off_busy` when one is still alive).
- Once the mod is OFF nothing watches the driver: no suspend hook, no worker.
  So an OFF whose `ap.sh down` did not unload our modules (refused, cut at
  its 10 s cap, `rmmod_failed`), and an ON that gave up with them loaded,
  leave nothing that would touch them: SIGKILL to wpa_supplicant and dhcpd
  by pidfile, the `chip_dead` marker written, `modules_left_loaded <last
ap.sh code>` logged. The next ON waits for the modules to be gone
  (`on_refused_chip_dead`); before, its `ap.sh up` went on to `ifconfig` and
  `wl` on a chip that a camera sleep in between had left without power.
- `ap.sh` removes `/tmp_bt/wifisync/owned` only once our modules are gone;
  after a failed `rmmod` (`rmmod_failed` in `ap.log`) the driver still
  loaded stays ours, so it is never mistaken for Sony's Wi-Fi (`up` would
  refuse with 3 until a restart), and a wake with it loaded counts as a dead
  chip.
- OFF on a dead chip sends the SIGKILLs only. ON is refused while
  `chip_dead` exists and the modules are still loaded (`on_refused_chip_dead`,
  then `restart_camera 3`): restart the camera to get Wi-Fi back.

### Camera suspend

WiFiSync stops when the camera goes to sleep and comes back when it wakes;
it never keeps the camera awake.

- im.elf writes `mem` or `warm` to `/sys/power/state` when upm allows the
  suspend (message `0x0092014F`, after every component has deactivated). On
  the ILCE-6400 2.00 (8.2.5.7) im.elf this is function `0x93D8`, called from
  the `0x0092014F` handler at `0x9C48`: it opens the file through `open@plt`,
  writes, then `close@plt`. The write returns once Linux has resumed. This is
  the chain of [E0799](../../docs/evidence/0799-ilce-7m3-avcam-suspend-ter-tsk-stall-and-power-lever-chain.md)
  (ILCE-7M3 4.04), checked on this im.elf.
- Where these pieces sit is per build: the suspend-hook section of a camera
  profile (`camera_profiles/*.json`) gives the address, length and FNV-1a of the
  function, the path string and both PLT stubs, and the two GOT words. At ON
  the mod tries the section of the profile its libraries matched first, then
  the other profiles' in file order, takes the first whose four ranges are mapped (per
  `/proc/self/maps`) and hash the same, logs `hook_profile <id>` (the first
  four bytes of that `im.elf`'s SHA-256, in decimal: `2254907883` for
  `8.2.5.7`), then points im.elf's two GOT words for `open` (`0x14C20` in
  `8.2.5.7`) and `close` (`0x14CAC`) at its own functions; OFF puts them back. The
  hooks do not chain to libc: they are raw `open`/`close` syscalls (im.elf's
  own code never reads errno). A mismatch of those bytes runs the ON without
  the hook (`suspend_hook_unavailable`, see [Without the suspend
  hook](#without-the-suspend-hook)) and leaves only the dead-chip handling
  above. After the two stores both words
  are read back (`got_open`, `got_close` in the log); if one is not ours (a
  first call resolved by the dynamic linker at that instant), the words that
  are ours get their originals back and `suspend_hook_refused 3` is logged,
  so `suspend_hook 1` is only reported for a hook that is really in place.
- Opening `/sys/power/state` first runs the pre-suspend teardown on im.elf's
  thread, bounded: the worker is told to stop and start nothing (its running
  `ap.sh` call is cut), up to 1.5 s to let it finish, SIGKILL to
  wpa_supplicant and dhcpd, up to 3 s in all for the group of that cut call
  to be gone (an `insmod` or `ifconfig` finishes its kernel call before it
  dies; while it lives `ap.sh suspend` would be refused with 123, logged
  `presuspend_busy`), `ap.sh suspend` (`ifconfig wlan0 down` and rmmod
  while the chip still answers, capped at 4 s), then WL_REG_ON low. On a
  chip already dead only the SIGKILLs run. Logged as `presuspend` and
  `presuspend_rc`.
- Closing it means Linux has resumed: the worker cold-starts the AP (WL_REG_ON
  pulse, `ap.sh up`), counted as a recovery (`wake 1`). If our modules were
  still loaded across the suspend, the chip counts as dead instead (`wake 2`).
  From the teardown until that wake is handled, a running request (a
  `/events` long poll, a download, a scan) ends as at OFF, so the cold start
  is not held back by a request on a link that is gone, and the worker
  starts no card scan (Fsys is left alone while the camera goes to sleep).
  Each wake carries the number of the suspend it ends: one the worker has not
  handled when im.elf begins the next suspend is dropped, and one it is
  handling at that moment starts nothing (`wake_superseded`), so a cold start
  never begins while the camera is going back to sleep.
- Without the hook, a wake is seen from the boot clock running ahead of the
  monotonic one and handled the same way.

## Wi-Fi power pin from the camera

`wifisync_pin.[ch]`, `wifisync_pin_rs.[ch]`. ON reads the pin once, last of its
reads, on the menu thread, and `gpio_mode()` drives the pin decided then (`/status`
`wl_reg_on`, `pin_source`): the profile's (`wl_reg_on` in `camera_profiles/`),
compared with the camera's; a profile that does not know it takes the camera's, else
`wl_reg_on=`, else ON is refused (`on_refused_pin_unresolved`).

- Sony's `initializePort_bcm4339`, `setPortToStartWlan_bcm4339` and
  `setPortToStopWlan_bcm4339` (`libWlanResource.so`) take the group from the low byte
  of `Backup_read_4Byte(0x00F905ED)`, the bit from the low byte of
  `Backup_read_4Byte(0x00F905EE)`, and skip the GPIO ioctl when either byte is `0xFF`.
  Their request is the mod's (`0xC0104702` on `/dev/gpio`).
- `Backup_read_4Byte` is exported by `libbackup.so`, which `im.elf` links directly.
  On the seven 32-bit sets read (ILCE-6400 `8.2.5.7` and `8.2.6.0`, ILCE-6100,
  ILCE-6400A, ILCE-7RM3A, ILCE-7C, ZV-E10) it is the same 48 bytes, and its helper
  `backup_sync_msg` the same 228 bytes: one synchronous message to Sony's backup
  service, the 4-byte reply returned, `0xFFFFFFFF` when the message could not be sent.
  No timeout: the caller waits for the service. The ILCE-6600's and ILCE-7M3's
  `libbackup.so` were not at hand: if their code differs, nothing is called and the
  profile's pin is used.
- `ws_pin_find` resolves both by name, checks their size and FNV-1a and calls nothing
  on a mismatch. `ws_pin_read` makes exactly two calls, for the two IDs, which are
  constants. `ws_pin_derive` is Sony's rule, stricter: a word of `0xFFFFFFFF`
  (`no_answer`), above `0xFF` (`wide`), a byte `0xFF` (`unset`), a bit above 31
  (`bit_range`) or 0,0 (`zero`) give no pin.
- `wl_reg_on=group,bit` in `wifisync.cfg` (decimal, e.g. `9,18`) is the owner's
  fallback; malformed, doubled, or different from the pin in use refuses ON.
- With the profile's pin, a valid camera pin that differs refuses ON
  (`on_refused_shadow 8`); a camera that gives none does not.
- `pin_read=off` in `wifisync.cfg`: Sony's backup service is not called (for a body
  where that call blocks); the profile's pin or `wl_reg_on=` is used. The log line
  just before the call, `pin_read_start 0`, is written to `wifisync.log` even when the
  log is full, so a call that never returns shows as the last line; `pin_read_ms`
  follows it.
- On a camera (one ILCE-6400 `8.2.5.7`, the universal test build `291add7a`,
  2026-12-04): the pin read from Sony's backup service was 9, 18, the profile's,
  in 0 ms (`pin_shadow 0`). Not seen on any other body.

## Tests and receipts

```bash
# 575 core checks on x86-64 (567 shared assertions + 8 host-only process checks; real files/sockets in the matrix below)
wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && \
  gcc -std=c11 -Wall -Wextra -Werror -O2 -Imods/wifisync \
  -o artifacts/tests/wifisync/host/wifisync_checks \
  mods/wifisync/wifisync_core.c mods/wifisync/wifisync_checks.c \
  mods/wifisync/test_checks_host.c && \
  ./artifacts/tests/wifisync/host/wifisync_checks"

# end-to-end protocol matrix (265 checks; on Linux also the 294 adapter-shim checks) -> artifacts/tests/wifisync-host-matrix/receipt.json
wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && python3 mods/wifisync/test_wifisync_host.py"

# the adapter itself (wifisync_mod.c) under a host shim, Linux only: its raw
# syscalls go to an emulator (mods/wifisync/test_adapter_shim*.c); also run by
# test_wifisync_host.py on Linux and by `python -m unittest discover -s tests`
python3 -m unittest tests.test_wifisync_adapter_shim

# Cortex-A5 Thumb + packaging + every camera profile against its firmware files (924 checks with
# the 8.2.5.7, ILCE-6600 1.10 and ILCE-7C 2.00 updater trees, the /usr trees of the 8.2.6.0, ILCE-6400A 1.01,
# ILCE-6100, ILCE-7RM3A and ZV-E10 2.02 dumps and the /usr tree of the ILCE-7M3 4.04 updater, each with its
# root version.txt beside it; a profile
# whose files are not given is a skip, which fails the run unless --allow-skip)
# -> artifacts/tests/wifisync-unicorn/receipt.json
# (--im-elf PATH also checks which suspend-hook section another im.elf would get)
.\venv\Scripts\python.exe mods\wifisync\test_wifisync_unicorn.py artifacts\tests\wifisync-build --no-build \
    --firmware-dir PATH\fw-ilce6400-2.00-8.2.5.7 --firmware-dir PATH\fw-8260\usr --firmware-dir PATH\fw-ilce6400a-1.01\usr ^
    --firmware-dir PATH\fw-ilce6100\usr --firmware-dir PATH\fw-ilce7rm3a\usr --firmware-dir PATH\fw-ilce6600-1.10\usr ^
    --firmware-dir PATH\fw-ilce7m3-4.04\usr --firmware-dir PATH\fw-ilce7c-2.00 --firmware-dir PATH\fw-zve10-2.02\usr

# the Fsys calling contract, family A against family B: Sony's own Fsys code in Unicorn on card
# images built by the test (355 checks with the nine bodies' files; it needs one library of each family)
python mods/wifisync/test_fsys_family_unicorn.py --firmware-dir PATH/fw-ilce6400-2.00-8.2.5.7 ... --firmware-dir PATH/fw-zve10-2.02/usr

# profile tool (analyze, check, verify, libs), header generator and its refusals, the values the
# former targets pinned, --from-dump; on synthetic ELF images, and on firmware folders listed in
# WIFISYNC_FIRMWARE_DIRS (62 tests with the nine folders, one skipped without an extra im.elf; WIFISYNC_EXTRA_IM_ELF=PATH adds one im.elf)
WIFISYNC_FIRMWARE_DIRS=PATH/fw-ilce6400-2.00-8.2.5.7:PATH/fw-8260/usr:PATH/fw-ilce6400a-1.01/usr:PATH/fw-ilce6100/usr:PATH/fw-ilce7rm3a/usr:PATH/fw-ilce6600-1.10/usr:PATH/fw-ilce7m3-4.04/usr:PATH/fw-ilce7c-2.00:PATH/fw-zve10-2.02/usr \
    python -m unittest tests.test_wifisync_hook_profile
python -m tools.research.wifisync_camera_header --check

# the resolver: self-test, signature table, tools/fw_profiles as the oracle, Unicorn (see Resolver)
FW_PROFILES_CACHE=PATH/fw-cache python -m unittest tests.test_wifisync_resolver
FW_PROFILES_CACHE=PATH/fw-cache python -m tools.research.wifisync_resolver_check --fuzz 300
FW_PROFILES_CACHE=PATH/fw-cache python mods/wifisync/test_resolver_unicorn.py

# Wi-Fi power pin unit: host checks on synthetic inputs (no firmware)
cc -std=c11 -Wall -Wextra -Werror -O2 -Imods/wifisync -o artifacts/tests/pin_host \
    mods/wifisync/test_pin_host.c && ./artifacts/tests/pin_host
# the pin unit in Unicorn on each firmware set's libWlanResource.so and libbackup.so
# (missing files or tools are SKIP lines) -> artifacts/tests/wifisync-pin-unicorn/receipt.json
python mods/wifisync/test_wifisync_pin_unicorn.py --fw-root PATH/sets-with-usr-lib --firmware-dir PATH/fw-ilce6400a-1.01-extract

# camera clock unit: 85 host checks on synthetic inputs and the real ILCE-6400 maps lines (no firmware)
cc -std=c11 -Wall -Wextra -Werror -O2 -Imods/wifisync -o artifacts/tests/camclk_host \
    mods/wifisync/test_camclk_host.c && ./artifacts/tests/camclk_host

# identity and trust (wifisync_trust.c): host checks with gcc or cc; with arm-linux-gnueabi-gcc
# also the mod's flags and the same checks on Cortex-A5 Thumb in Unicorn
python -m unittest tests.test_wifisync_trust

# generic capture trampoline: host checks, then the ARM build and Unicorn paths on a synthetic
# function and each firmware set given -> artifacts/tests/wifisync-trampoline/receipt.json
python mods/wifisync/test_wifisync_trampoline.py --firmware-dir PATH/fw-cache --firmware-dir PATH/fw-ilce6400a-1.01-extract

# Phase 0 firmware contracts (22 checks) -> artifacts/analysis/wifisync-contracts/manifest.json
.\venv\Scripts\python.exe -m tools.research.wifisync_contracts
```

## Safety

- No flash access, no SD mount; WL_REG_ON uses the `/dev/gpio` ioctl only.
  `/dev/mem` only for the Live ISP routes on the ILCE-6400 2.00 8.2.6.0:
  `/isp/status` reads, `/isp/matrix` and `/isp/reset` write only with
  `isp_write=1`. Never on 8.2.5.7 or any other build.
- All writes are under `/tmp_bt/wifisync/`, but the STA settings overlay
  (`A:/mods/ws_sta.cfg`, else `A:/ws_sta.cfg`) that `POST /config` and BLE
  provisioning write through Fsys; otherwise the SD card is only read, through
  Fsys: `A:/mods/wifisync.cfg`, `A:/mods/wifisync_ap.sh` and the photos under
  `A:/DCIM`. The catalog routes reach `A:/DCIM/<DCF folder>/<DCF name>` only; a
  request's name is checked before any Fsys call ([Names](#names)).
- `A:` in those paths names the SD card, not a fixed Fsys letter. Fsys gives a
  mounted device a free letter, so the card is not always `A:`
  ([E0222](../../docs/evidence/0222-physical-sd-volume-device-association.md)
  asks that a write check the drive's device rather than trust a fixed
  letter). On a profile whose `libInfraFsys.so` drive table has been read
  (today the `8.2.6.0` file of the ILCE-6400 2.00, ILCE-6100, ILCE-6600 and
  ILCE-7RM3A profiles), every card path goes to the one drive whose device is
  `/dev/mmca` in Sony's drive table `g_fsys`, read again for each path (log
  `sd_drive <letter's code>`). With no such drive, two, or no table, nothing is
  opened, listed or written on any drive (log `sd_drive_none <1 no table, 2 no
card, 3 two>`; the card listing answers Fsys's "not mounted",
  `0x80000030`), and the `ws_sta.cfg` write checks the drive again before its
  open and before its write (`sta_cfg_no_sd_drive`). On every other profile,
  Fsys family B (ILCE-7C, ZV-E10) among them, and on a body with no camera
  profile (the resolver's Fsys entries alone, as with `allow_untested=1`), the
  table is not read and the card is `A:`, as before (log `sd_drive_fixed_a`).
- The capture hook is written by the mod at ON, at the chosen profile's
  `ConPutWriteStill` (or, with `resolver=decide`, at the one the resolver found),
  only over its original 12 bytes, last of ON, and the original bytes go back at
  OFF, only over the mod's own jump; both in three word steps behind a return
  stub. ON and OFF only with the card lamp off.
- Identity checks fail closed: a body and build outside the validated list get a
  dry run that writes nothing unless `allow_untested=1` (then the card watcher
  only: no code patch, no GOT word); a changed Fsys entry or capture site refuses
  ON.
- The resolver reads only: what it finds is compared with the camera profile, and
  any difference refuses ON before anything is written ([Universal mode](#universal-mode)).

## Known limits

- The AP has come up on one camera only, an ILCE-6400 `8.2.5.7` (test builds on
  36/80; see Status), and no throughput was measured: the Phase 1 Go/No-Go
  gate stays open. If `wl bands` does not expose the `a` band, the script logs
  `5g_unavailable` and refuses unless `allow_2g=1`.
- `Fsys` calls run from the worker thread with shared glibc TLS (the clone does
  not set `CLONE_SETTLS`); only read-only Fsys entry points are called.
- Numbering across DCF folders (`100MSDCF` → `101MSDCF`) is not followed;
  set `folder=` for a different folder.
- The delivered record is keyed by folder name and filename prefix, not by
  card: after swapping in another card with the same folder name in the same
  camera session, photos whose numbers the phone already acknowledged on the
  first card are skipped. Power-cycling the camera clears the record.
- STA mode on the ILCE-6400 2.00 (`8.2.5.7`) needs `static_ip` (with
  `static_mask` and `static_gw`): that firmware has no DHCP client (its
  BusyBox 1.13.4 has no `udhcpc` applet, `/usr/sbin` holds `pump` and `dhcpd`
  only, read from the public firmware). Without `static_ip`, `ap.sh up`
  refuses STA at once with code 9 and the mod brings the AP up instead.
- BLE wake-on-demand (Phase 2.5) is not implemented; `standby=deep` is therefore
  only usable with the phone retrying.
- `ws_on()` writes the same four `/proc/sys/net` buffer sizes as `ap.sh up`
  before calling it (read from the code). Before, `ap.sh` wrote them through
  `printf … | tee`, which did nothing on either body (no `tee` in the
  `8.2.5.7` or the ILCE-6400A 1.01 BusyBox, no `printf` in the `8.2.5.7` one),
  so only the mod's write applied; `ap.sh` now uses plain redirections.
