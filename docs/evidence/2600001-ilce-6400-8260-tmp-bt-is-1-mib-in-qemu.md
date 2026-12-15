# E2600001 - the ILCE-6400 8.2.6.0 firmware mounts `/tmp_bt` at 1 MiB (QEMU)

2026-12-14. Emulator only; not checked on a camera. In the `sony-a6400` QEMU machine running the ILCE-6400 2.00 build (8.2.6.0) from one owner's flash copy, the firmware mounted `/tmp_bt` at 1 MiB. An SD boot package with the 620,732-byte static guard does not unpack there. The same build with the 13,408-byte small guard unpacked and installed Mod Loader v2 in one boot.

Labels: [I] inference.

## Inputs (owner inputs, not committed)

- The owner's ILCE-6400 2.00 flash copy (8.2.6.0), staged as an eMMC overlay with the USB debugger, the joint SD boot hook, worker and card reader in `/setting`, and both preload entries. Every evidence boot passed a host check of the 18 dump partitions and the staged files first.
- Default package: `MLV2.TAR` 808,960 bytes, SHA-256 `c961c78a6be287dbd4245d2f74674add0c680204724d521590c7297b129c3b6f`, static guard.
- Small-guard package: `MLV2.TAR` 204,800 bytes, SHA-256 `eb341b97f493333526413acea0b85bb7e46634ac0f485c1d93218c640d72b36b`.
- QEMU 11.1.3 `qemu-system-arm`, SHA-256 `35c75b357c7b1006876ffa4d670e05e517632c5dc5ee0cdee2b546447149a0fe`.

## Method

Seven boots without gdbstub. A serial root shell read state; keys went in through the emulated rear panel. Separate hands-on runs traced the worker.

## Result

- `MLV2.TAR` lies in `/tmp_bt` beside its unpacked members, so the default package needs about 1.43 MB. A traced run of the worker, started by hand, stopped at `tar: write error: No space left on device`.
- In boots 3 and 8 the worker started by the hook, with the default package, ended without a receipt, a log line or a strike. [I] The cause was the same full mount: the error itself was seen only in the traced run.
- Boot 7, small guard, card in from the start: the boot log read `MLV2_SD_INSTALLED`, then `MLV2_SD_STRIKES_CLEARED`.
- Boot 4, small guard, card just inserted: the unpack passed and `guard install` failed with `MLV2_RESULT=-93 freeze`.
- In the three boots where Airplane Mode stayed On the worker never ran. With Airplane Mode On nothing mounts `/tmp_bt` and the debugger does not start.

The joint package now takes only the small guard, and the packager and the installer refuse a joint archive that needs more than 1,048,576 bytes of `/tmp_bt` ([design](../MOD_LOADER_V2_DESIGN.md)).

## Limits

- One flash copy, one build, in an emulator. The size of `/tmp_bt` on the physical camera was not read.
- Boots 3, 4, 7 and 8 needed Airplane Mode set to Off in the menu by hand; a start from power-on without keys was not shown.
- One install in two tries with the small guard says nothing about the failure rate on a camera.
- The run logs stay outside the repository with the owner.
