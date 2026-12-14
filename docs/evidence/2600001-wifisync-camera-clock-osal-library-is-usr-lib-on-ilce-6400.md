# E2600001: On the ILCE-6400, im.elf maps libosal_uipc.so as /usr/lib/libosal_uipc.so, so WiFiSync's camera clock must look for that path; /lib/libosal_uipc.so matches no line

Date: 2026-12-14. Offline only: firmware images read with `debugfs` in read-only mode, a tracked maps capture, and host checks. Nothing in this record touched a camera, and the corrected clock lookup has not run on one.

Labels: [C] confirmed by a file listing, a captured line or a host check, [I] inference.

## Short answer

1. [C] WiFiSync's camera clock found `libosal_uipc.so` by the path `/lib/libosal_uipc.so` (`WS_CAMCLK_OSAL_PATH`, `mods/wifisync/wifisync_camclk_rs.h`). The resolver takes a `/proc/self/maps` line only when its path equals the given path exactly (`maps_path_is`, `mods/wifisync/wifisync_resolver.c`). On the ILCE-6400 the library's lines name `/usr/lib/libosal_uipc.so`, so no line matched, the library image stayed empty and the clock functions were never found. That fails safe: `/status` reports `camera_time` null and `POST /clock` answers 501 `clock_unsupported`; nothing is sent to udate.
2. [C] The path is now `/usr/lib/libosal_uipc.so`. A host check feeds the real ILCE-6400 lines through `rs_maps_line` and finds the library at `0x0400f000`; the same lines with `/lib/libosal_uipc.so` find nothing.
3. [C] `WS_PIN_LIB_PATH` (`/usr/lib/libbackup.so`, the pin unit and the clock's sync call) was already right.

## Evidence

| Source                                                                                                                           | What it shows                                                                                                                                                                                                                                                         |
| -------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| The owner's rootfs image `nflasha7.img` (ext2, `version.txt` `38111_06.2021081003`), `debugfs -c` listing                        | [C] `/lib` holds glibc and its companions only: no `libosal_uipc.so`, no `libbackup.so`, and no symlink to either. `/usr/lib` is an empty directory (a mount point).                                                                                                  |
| The owner's `nflasha15.img`, `debugfs -c` listing                                                                                | [C] `/lib/libosal_uipc.so` inode 22355 (26,644 bytes), `/lib/libbackup.so` inode 22394 (9,336 bytes), `/lib/libgenuinetime.so` inode 22408, `/kmod/udate.ko` inode 20355.                                                                                             |
| The read-only ILCE-6400 `/proc/149/maps` capture (E0261), lines 8-13 of `tools/native_camera/mlv2/reference_layout_ilce6400.txt` | [C] `/usr/lib/libosal_uipc.so` on device `fc:0f`, inode 22355, at `0400f000-04015000 r-xp`, `04015000-0401d000 ---p`, `0401d000-0401e000 rw-p`; `/usr/lib/libbackup.so` on `fc:0f`, inode 22394; the rootfs libraries (`/lib/librt-2.11.2.so` and others) on `fc:07`. |
| Other bodies' maps in this repository                                                                                            | [C] The ILCE-6400A, ILCE-7M3 and ILCE-7RM4A reference layouts (`tools/native_camera/mlv2/reference_layout_*.txt`) and the ZV-E10 captures under `research/zve10/` name `/usr/lib/libosal_uipc.so` on `fc:0f`.                                                         |

[I] The two libraries carry the same inode numbers in `nflasha15` and in the camera's maps, and the rootfs has no copy, so `nflasha15` is the file system on `fc:0f` and the camera mounts it at `/usr`. The "`/lib/`" path that earlier notes gave for these libraries is their path inside the `nflasha15` image, not on the camera.

The images are the owner's and are not in this repository. The listings were made by the rea-52 worker (2026-12-14); the dumped library copies were byte-identical (SHA-256) to the ones used for the clock unit's function hashes.

## Host checks

`mods/wifisync/test_camclk_host.c`, `t_paths` (built as in its header comment with `/usr/bin/gcc`, `-Wall -Wextra -Werror -O2`):

| Check                     | Result                                                                                                                                                                                                                  |
| ------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `osal_path_is_usr_lib`    | `WS_CAMCLK_OSAL_PATH` is `/usr/lib/libosal_uipc.so`                                                                                                                                                                     |
| `osal_resolves_6400`      | the eight real lines (two `librt`, three `libosal_uipc`, three `libbackup`) give one image based at `0x0400f000`: an executable region of `0x6000` bytes and a writable one at `0x0401d000` (the `---p` gap is skipped) |
| `backup_resolves_6400`    | the same lines give `libbackup.so` at `0x0401e000` through `WS_PIN_LIB_PATH`                                                                                                                                            |
| `osal_lib_only_not_found` | lines naming `/lib/libosal_uipc.so` alone build no image                                                                                                                                                                |
| `old_path_misses_6400`    | the old path finds nothing in the real lines                                                                                                                                                                            |

With the previous `wifisync_camclk_rs.h` (old path) the first three osal checks fail (`checks=82 failures=3`); with the fix all 82 pass. A later change on the same branch (the udate year bound) brought the unit to 85 checks.

## Not covered

- The corrected lookup has not run on a camera; the function hashes it then checks were confirmed separately against the dumped libraries (rea-52 report), not in this record.
- `im.elf`'s `DT_NEEDED` entries and run path were not read; the maps capture already shows where the loader put the libraries.
