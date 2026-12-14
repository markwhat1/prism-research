# AlphaPrism Research (`prism-research`)

Reverse engineering, hardware contracts, dated evidence records, firmware maps, and clean-room analysis tools for Sony **BIONZ X** (`a6400`, `a6400A`, `a6100`, `a6000`, `a5000`, `ZV-E10`, `a7C`, `a7 III`, `a7R IVA`, `RX100 VII`) and **BIONZ XR** (`ILCE-6700`) cameras. Every claim below links to a dated evidence record.

**[AlphaPrism Ecosystem](#alphaprism-ecosystem--which-repo-do-i-need)** · **[What works](#what-works-today)** · **[Install mods](#install-in-5-minutes)** · **[Is it safe?](#is-it-safe-how-do-i-undo-it)** · **[Developers](docs/DEVELOPERS.md)** · **[All docs](docs/INDEX.md)**

---

## AlphaPrism Ecosystem — Which repo do I need?

`AlphaPrism-dev` is split into focused repositories. **Please open issues and pull requests in the owning repository** (see [`CONTRIBUTING.md`](CONTRIBUTING.md)):

| If you are looking for… | Repository |
| :--- | :--- |
| **Reverse engineering, evidence records, firmware maps, research tools** | [`AlphaPrism-dev/prism-research`](https://github.com/AlphaPrism-dev/prism-research) *(this repo)* |
| **Camera mods, manifests, and mod releases** | [`AlphaPrism-dev/prism-mods`](https://github.com/AlphaPrism-dev/prism-mods) |
| **Mod Manager desktop client & installer** | [`AlphaPrism-dev/prism-manager`](https://github.com/AlphaPrism-dev/prism-manager) |
| **SD ELF Loader, payloads, hook tables, Mod Loader v2 SDK** | [`AlphaPrism-dev/prism-loader`](https://github.com/AlphaPrism-dev/prism-loader) |
| **BIONZ Look Lab (desktop/Android) & LUT converter** | [`AlphaPrism-dev/look-lab`](https://github.com/AlphaPrism-dev/look-lab) |
| **QEMU & software emulators (`sony-a6400`, `sony-a6700`, etc.)** | [`AlphaPrism-dev/emulators`](https://github.com/AlphaPrism-dev/emulators) |
| **Sony camera firmware identity database & capabilities** | [`AlphaPrism-dev/devices`](https://github.com/AlphaPrism-dev/devices) |
| **User guides, per-body support pages, mod catalogue** | [`AlphaPrism-dev/website`](https://github.com/AlphaPrism-dev/website) |
| **Multi-repo developer/agent workspace (`repos.lock`)** | [`AlphaPrism-dev/workspace`](https://github.com/AlphaPrism-dev/workspace) |

---

## What works today

Status labels ([definitions](docs/STATUS_LABELS.md)): **Verified on camera** · **Emulator only** (Unicorn/QEMU) · **Not run on a camera yet**.

| Mod | What it does | Status |
| :--- | :--- | :--- |
| **[Fujifilm Film Simulations & FilmPost](mods/film_sims/README.md)** | 13 Fujifilm & film looks across Photo & Movie (`PP Off` + `S-Log3 PP8`) with Live View ribbon, plus companion in-camera JPEG grain, halation & Color Chrome (`FilmPost`), built in [BIONZ Look Lab](docs/BIONZ_LOOK_LAB.md) | **Verified on camera:** `ILCE-6400` 2.00 (`8.2.5.7`; [E0822](docs/evidence/0822-a6400-8257-physical-hardware-filmsims-and-mlv2-post-menu-fix.md), [E0823](docs/evidence/0823-a6400-8257-physical-hardware-movie-film-sims.md)), `ILCE-7C` 2.03 ([E0888](docs/evidence/0888-ilce-7c-203-automated-filmsims-verification.md)), `ILCE-7M3` 4.04 (`LCC1` stills; [multibody notes](docs/evidence/notes/2026-12-08-multibody-liro-cc-and-zerotouch-learnings.md)), and `ILCE-7RM4A` 1.13 ([E0904](docs/evidence/0904-ilce-7rm4a-113-filmsimulations-on-hardware.md)); **Emulator only:** `ILCE-6400` `8.2.6.0` ([E9316](docs/evidence/9316-m4-filmsims-round4-hardening-and-qemu-follow-ipc.md)) |
| **[Arrivederci Live & Classic](mods/arri_isp/arrivederci/README.md)** | 60 fps 2D Live-View cinema preset selector (`ArrivederciLive.mod`: Phantom G4 5 variants, ARRI Classic, S-Cinetone, Aerochrome) + stock v5 (`Arrivederci.mod`) for S-Log3 / S-Gamut3.Cine | **Verified on camera:** `ILCE-6400` 2.00 ([E0556](docs/evidence/0556-arrivederci-classic-fitted-matrix.md), Live v3 2026-12-12). **Select `0: STOCK (OFF)` before power-off** (see below) |
| **[Open Gate 3:2 (`OpenGate v3`)](mods/opengate_v3/README.md)** | Unified Path A 3:2 Open Gate Movie recording (`5.1K -> 3840×2160` 4K & `1080p M10`) with live `tkhd` 3:2 DAR metadata and stock encoder canvas | **Verified on camera:** `ILCE-6400` 2.00 (`8.2.6.0` / `8.2.5.7`; [OpenGate v3 guide](mods/opengate_v3/README.md), [E0813](docs/evidence/0813-a6400-camera-lab-opengate-hd-m10-and-tkhd-writers.md), [E0814](docs/evidence/0814-a6400-opengate-longterm-hd32-10bit-and-tkhd-unicorn.md)). Legacy 3-tier / sensor kits: [OpenGate](mods/open_gate/README.md) |
| **[Cine422](mods/cine422/README.md)** | 4K `10-bit 4:2:0`, `8-bit 4:2:2`, `10-bit 4:2:2 Intra`, `6K-1080 10-bit`, 150–240 Mbps bitrate tiers, Short GOP & 50% softer debayer (`SMNU` submenu) | **Verified on camera:** `ILCE-6400` 2.00 (`dd8f8d0c...`, `Menu -> Mods -> Cine422`) |
| **[MenuTouchFull (`MTF2`)](mods/menu_touch_full/README.md)** | Tap tabs, swipe pages, scroll popups and tap outside to close in Sony's menu with the touchscreen | **Verified on camera:** `ILCE-6400` ([E0520](docs/evidence/0520-mtf2-full-menu-touch-verified-on-a6400.md)), `ZV-E10` by direct RAM injection ([guide](tools/native_camera/zve10/README.md)); **Emulator only:** `ILCE-6400A`, `ILCE-7C`, `ILCE-7M3`, `ILCE-7RM4A` |
| **[ModsTabLook](mods/README.md)** | Renders the custom `MODS` tab icon artwork (`E0522`) instead of reusing the 6th tab icon | **Verified on camera:** `ILCE-6400`, `ILCE-7C` 2.03 ([E0888](docs/evidence/0888-ilce-7c-203-automated-filmsims-verification.md)), `ILCE-7RM4A` 1.13 ([E0903](docs/evidence/0903-ilce-7rm4a-113-modstablook-first-ported-mod-on-hardware.md)) |
| **[SilentShutterUnlock](mods/silent_shutter_unlock/README.md)** | Picture Profile, Picture Effect, Auto HDR/DRO, Multi Frame NR and Auto/SCN while **Silent Shooting** is on | **Verified on camera:** `ILCE-6400` 2.00 (v5, RAM-only); **Emulator only** for combined v6 with [SilentFlashUnlock](mods/silent_flash_unlock/README.md) |
| **[PhotonBin 6MP](docs/evidence/9104-a6100-photonbin-6mp-port.md)** | 6 MP low-light binned `.ARW` with high conversion gain | **Verified on camera:** `ILCE-6100` ([E9104](docs/evidence/9104-a6100-photonbin-6mp-port.md)), `ILCE-6000` 3.21 ([a6000 port](mods/a6000/photon_bin_6mp/README.md)); **Emulator only:** `ILCE-6400A` ([E0680](docs/evidence/0680-photonbin-6mp-and-mlv2-nested-submenus.md)) |
| **[ISO Min SS](mods/iso_min_ss/README.md)** | Enables **ISO AUTO Minimum Shutter Speed** (`1/250s` floor) on ZV-E10 | **Verified on camera:** `ZV-E10` FW 2.02/2.03 (`A` mode with `ISO AUTO`) |
| **[ILCE-6000 Look & Mods Menu](mods/a6000/mods_menu/README.md)** | RAM-only rows on Sony's Setup menu (`Look` Off/LogC3/S-Log2/B&W/Classic Chrome + PhotonBin) | **Verified on camera:** `ILCE-6000` 3.21 ([receipt](docs/evidence/external-a6000-mods/README.md)) |
| **[WiFiSync](mods/wifisync/README.md)** | Background `.JPG`/`.ARW` transfer over 5 GHz Wi-Fi HTTP `:8765` (Smart Single-Best, CRC-32, Range resume) | **Proof of concept on camera:** earlier test builds ran on `ILCE-6400` `8.2.5.7` (5 GHz AP up) and `8.2.6.0` ([E0893](docs/evidence/0893-busybox-shell-and-wifi-tools-on-ilce-6400-8260.md)–[E0895](docs/evidence/0895-ilce-6400-8260-power-switch-off-is-suspend-to-ram-with-ddr-self-refresh.md)); tracked package & 5 GHz throughput still need camera verification |
| **[Picture Profile Unlock](mods/pp_unlock/README.md)** | Unlocks the built-in Picture Profile UI and ISP pipeline on `ILCE-6100` | **Not run on a camera yet:** Unicorn/QEMU verified for `ILCE-6100` FW 1.00 |
| **[Rear LCD 60 fps](mods/rear_lcd_60fps/README.md)** | 59.94 fps live view on the rear LCD with Display Quality High | **Emulator only** ([E0740](docs/evidence/0740-rear-lcd-60fps-high-quality-mod.md)); tried once on physical `ILCE-6400` `8.2.5.7` (no log collected) |
| **[BitrateBoost](mods/bitrate_boost/README.md) & [MovieNR](mods/movie_nr/README.md)** | Raises XAVC S bitrate (`config_start_param_avc`) and toggles `CAMNRMOV`/`CAMNRSTL` noise reduction | **Emulator only** (`ILCE-6400` `8.2.5.7` & `ILCE-7RM4A` 1.13; Unicorn/QEMU) |
| **[DcvSoft](mods/dcv_soft/README.md) & [SLog3Ext](mods/slog3_ext/README.md)** | Halves movie deconvolution sharpening tables (`DCV Soft 50%`) and extends S-Log3 highlights above 4096 | **Emulator only** (`ILCE-6400` `8.2.5.7` & `ILCE-7RM4A` 1.13; Unicorn/QEMU) |
| **[Remote Keypad v3](mods/remote_keypad/README.md) & [LVQ+](mods/liveview_quality/README.md)** | PC Remote PTP controls (`MENU`, `Fn`, `C1`/`C2`, arrows, wheel, dial) and higher 1024×680 live-view JPEG quality | **Emulator only** (QEMU, [E0825](docs/evidence/0825-qemu-pc-remote-keypad-v3-wheel-dial-disp-c2-and-advertised-codes.md), [E0826](docs/evidence/0826-qemu-pc-remote-live-view-jpeg-producer-and-lvq-plus.md)); never run on a camera |
| **FocusBracket** ([a6100](mods/focus_bracket_a6100/README.md) · [a7C](mods/focus_bracket_a7c/README.md)) | Focus bracketing (`Landscape`, `Macro`, `Custom`) in the Mods tab | **Not run on a camera yet:** built & Unicorn-tested (`ILCE-6100`, `ILCE-7C`) |
| **[ILCE-5000 Mods Menu & Loader](mods/a5000/mods_menu/README.md)** | RAM-only Application-tab menu rows, `LD_PRELOAD` SD autostart and `SMOD v2` loader for `ILCE-5000` 1.10 | **Emulator only** ([receipt](docs/evidence/external-a5000-mods/README.md), [port guide](docs/a5000/SD_LOADER_PORT.md)) |

More mods, formats and per-build notes: [mods/README.md](mods/README.md).

### Cameras

| Camera | Level |
| :--- | :--- |
| `ILCE-6400` | Mods (`FilmSimulations`, `FilmPost`, `Arrivederci`, `OpenGate v3`, `Cine422`, `MenuTouchFull`, `SilentShutterUnlock`, `ModsTabLook`) and SD auto-boot verified on camera; full-system QEMU + user-space Unicorn emulation |
| `ILCE-6400A` | Mods (`11` `SMOD v2` ports) and standalone SD auto-boot verified in QEMU ([`mods/ilce_6400a/`](mods/ilce_6400a/README.md)) |
| `ILCE-6100` | `PhotonBin 6MP` and Mod Loader v2 SD boot verified on camera; `PPUnlock` & `FocusBracket` offline |
| `ILCE-6000` | `Look` (LogC3/S-Log2/B&W/Classic Chrome), `Mods menu` and `PhotonBin 6MP` verified on camera ([receipt](docs/evidence/external-a6000-mods/README.md)); QEMU machine available |
| `ILCE-5000` | Mods menu, `LD_PRELOAD` SD autostart and `SMOD v2` loader verified in emulator ([receipt](docs/evidence/external-a5000-mods/README.md)) |
| `DSC-RX100M7` | Firmware 1.00 (`29110_03.2021050601`): Phase B menu core verified offline against owner's dump ([target guide](docs/evidence/mods/rx100m7-phase-b-core.md)) |
| `ZV-E10` | `MenuTouchFull` (direct RAM injection) and `ISO Min SS` verified on camera; `mlv2 --target zv_e10` offline ([E2770](docs/evidence/2770-zve10-202-mod-loader-v2-target-and-two-hand-resolved-sites.md)) |
| `ILCE-7C` | `FilmSimulations` (`LCC1` Photo + Movie `PP Off`/`PP8`) & `ModsTabLook` verified on camera ([E0888](docs/evidence/0888-ilce-7c-203-automated-filmsims-verification.md)); `sony-a7c` QEMU machine ([E9203](docs/evidence/9203-ilce-7c-qemu-and-mlv2-port.md)) |
| `ILCE-7M3` | `FilmSimulations` (`LCC1` stills) verified on camera via Jiritsu RAM launch ([notes](docs/evidence/notes/2026-12-08-multibody-liro-cc-and-zerotouch-learnings.md)); `FilmPost` offline |
| `ILCE-7RM4A` | Volatile USB-chunk MLv2 install, `ModsTabLook`, and `FilmSimulations` (`13` looks) verified on camera ([E0900](docs/evidence/0900-ilce-7rm4a-113-physical-run-probe-ok-card-read-eio.md)–[E0904](docs/evidence/0904-ilce-7rm4a-113-filmsimulations-on-hardware.md)); `sony-a7rm4a` QEMU |
| `ILCE-6600` | Reference profile: symbols and USB IDs mapped offline, waiting for testers |
| `ILCE-6700` (BIONZ XR) | Research only: AP boots kernel through userspace & first GPE draw; standalone CP AArch64 EL3 loader + `tsk_init` + co-sim link, first OSD post and GO in co-sim (`E9230`–`E9883`). Details: [CP reports](docs/a6700-cp/README.md), [qemu-a6700 map](docs/map/qemu-a6700.md), [milestones](docs/a6700-cp/MILESTONES.md) |

Another Sony body? See [Adding a BIONZ X camera](docs/ADDING_A_BIONZX_CAMERA.md).

---

## Install in 5 minutes

Windows, `ILCE-6400` / `ILCE-6400A` / `ILCE-6100`, no coding:

1. Install [Python 3.11+](https://www.python.org/downloads/) with **"Add python.exe to PATH"** (or use a `BionzX-Mod-Manager.exe` release).
2. Double-click [`scripts/launch_mod_manager.bat`](scripts/launch_mod_manager.bat) (macOS/Linux: [`scripts/launch_mod_manager.sh`](scripts/launch_mod_manager.sh)).
3. Click **Download Official Release** when asked.
4. On the camera: `MENU → Setup → USB Connection` → **Mass Storage**. Connect USB and click **Scan Camera**.
5. Switch the mods you want **ON**, click **1-Click Install to Camera**, unplug, and open `MENU → Mods`.

Full guide: [Mod Manager](docs/MOD_MANAGER_GUI.md).

---

## Is it safe? How do I undo it?

- **Nothing is flashed.** Mods live in camera RAM through Mod Loader v2. Internal firmware partitions are never written.
- **Power-off normally returns the camera to stock.** One exception: Sony saves some settings to its own backup at power-off. **Arrivederci's color matrix is one of them**, so turn Arrivederci **OFF** in `MENU → Mods` before you switch the camera off. A battery pull does not undo it. If you forget, follow the [verified recovery](mods/arri_isp/arrivederci/README.md#color-matrix-persistence-reversible-by-design): ON, OFF, a Color Mode round trip, then a normal power-off.
- **Each camera and firmware build gets its own loader and mods.** Never copy `.mod` files between bodies.
- **Read-only first.** Diagnostic tools read; anything that writes says so and asks first. Bulk `/dev/mem` scans that can reboot a camera are banned ([AGENTS.md](AGENTS.md)).

---

## Help us test

Most rows above say **Not run on a camera yet** because nobody has run them on that body.
If you have the camera:

1. Run the mod or kit as its README says.
2. Open a **[Physical test report](.github/ISSUE_TEMPLATE/physical-test-report.yml)** issue: camera, firmware version, kit commit, what each step printed, what the screen showed, and the log zip.
3. A failed run is as useful as a working one. Say exactly what happened.

---

## For developers

About 90 % of the work runs offline: a QEMU machine family that boots captured firmware to the real
Sony menu ([`emulators/qemu-a6400/`](emulators/qemu-a6400/README.md)) and a fast Unicorn engine
that checks mods and OS contracts in CI ([`src/a6400/`](src/a6400/README.md)). Start with
the **[Interactive Contributor Portal](https://alphaprism-dev.github.io/prism-research/)** or
[docs/DEVELOPERS.md](docs/DEVELOPERS.md); USB video work is in [UVC / PTP](docs/CONTRIBUTING_UVC_PTP.md).

```bash
pip install -r requirements.txt
python -m unittest discover -s tests -q
```

The last recorded full offline suite had 4616 tests (2026-11-30, [`docs/TOOLCHAIN.md`](docs/TOOLCHAIN.md)); skips are never counted as passes. Latest Tier 1 RE record: [`E9890`](docs/evidence/9890-libmpr-retained-avc-count-and-media-timelines.md).

![Research status: demonstrated results and remaining boundaries](docs/images/research-status.svg?v=da1415ee73c5)

[Test suite growth over time](docs/images/test-growth.svg) · [av-cam.bin deep-analysis progress](docs/images/avcam-status.svg) · [DFE output-path progress](docs/DFEOUT_RESEARCH_MAP.md) · [Current technical state](docs/CURRENT_STATE.md) · [Knowledge map](docs/map/README.md)

### Repository map

| Folder | What's inside |
| :--- | :--- |
| [`mods/`](mods/README.md) | Frozen pre-split copy — active home: [`AlphaPrism-dev/prism-mods`](https://github.com/AlphaPrism-dev/prism-mods) |
| [`apps/`](apps/README.md) | Frozen pre-split copy — active homes: [`look-lab`](https://github.com/AlphaPrism-dev/look-lab), [`prism-manager`](https://github.com/AlphaPrism-dev/prism-manager) |
| [`emulators/`](emulators/README.md) | Frozen pre-split copy — active home: [`AlphaPrism-dev/emulators`](https://github.com/AlphaPrism-dev/emulators) |
| `src/a6400/` | Python package: Unicorn engine, camera profiles, Mod Manager logic, USB debugger |
| `tools/` | Research tools (`python -m tools.research.<tool>`), Mod Manager UI, native helpers |
| `tests/` | Offline test suite |
| `scripts/` | Launchers and build scripts (Windows + macOS/Linux) |
| [`research/`](research/README.md) | Preserved prototypes, read-only probes, telemetry captures |
| [`docs/`](docs/INDEX.md) | Guides, [knowledge map](docs/map/README.md), [evidence records](docs/evidence/README.md) |

Layout details: [docs/REPOSITORY.md](docs/REPOSITORY.md).

---

## Credits

- [taylptrsn](https://github.com/taylptrsn): flagship [Fujifilm Film Simulations & FilmPost](mods/film_sims/README.md) mods and BIONZ Look Lab hardware calibration.
- [ma1co/Sony-PMCA-RE](https://github.com/ma1co/Sony-PMCA-RE): the USB service-mode switch the Mod Manager builds on.
- [ma1co/fwtool.py](https://github.com/ma1co/fwtool.py) and [DavidBuchanan314/fwtool.py](https://github.com/DavidBuchanan314/fwtool.py): firmware unpacking.
- [Oein/a5000-emulator](https://github.com/Oein/a5000-emulator) by Park SungHyun (Oein): clean-room reference for DMP SMAPH/P3D GPU commands, interrupt pre-routing and `im.elf` UI bring-up.
- Everyone who sent physical test reports. More upstream work: [docs/RELATED_REPOSITORIES.md](docs/RELATED_REPOSITORIES.md).

Independent research; not affiliated with or endorsed by Sony. Sony, a6400, ILCE-6400 and BIONZ X
are trademarks of their respective owners. [Contributing](CONTRIBUTING.md) · [Roadmap](docs/ROADMAP.md) · [Agent rules](AGENTS.md)
