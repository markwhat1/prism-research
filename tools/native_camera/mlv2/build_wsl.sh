#!/bin/bash
# Build Mod Loader v2. RX100M7 uses its released Phase B core.
# Usage: build_wsl.sh NEW_OUTPUT_DIR [--target ilce_6400|ilce_6400a|a6100|a7c|a7c_203|ilce_7m3|ilce_7rm3a|ilce_7rm4a|zv_e10|rx100m7] [--phase-b-archive FILE]
# MLV2_ILCE6400_FORM=joint (ilce_6400 only; unset or standalone is the default) builds the joint SD boot
# form: the hook fires only inside /setting/a6400_usb_debugd.elf, and MLV2.TAR also carries WiFiSync.mod,
# built from this tree's mods/wifisync and packed with the auto-on flag.
# The joint form needs MLV2_COMPACT_LIBC: this camera's libc-2.11.2.so (ILCE-6400 FW 2.00, /lib in
# nflasha7), with its ld-linux.so.3 in the same folder. Both are checked by SHA-256, and the package takes
# only the small guard linked against them: the static guard does not fit the camera's 1 MiB /tmp_bt.
# Every other build may set MLV2_COMPACT_LIBC for its small guard, and takes the static one without a libc.
# MLV2_ILCE6400_STOP_ONLY=1 (joint form only) builds a diagnostic package, never to be shipped: both guards
# stop and resume im.elf without any write (MLV2_SKIP_POKE), and the worker is sd_boot_ilce6400_stop_only.sh
# (markwhat1/a6400-wifi#73). Everything else is the joint build.
# MLV2_ILCE6400_PATCH_EXIT=1 (joint form only, not with the switch above) builds that issue's second
# diagnostic package, never to be shipped: the joint build with the worker sd_boot_ilce6400_patch_exit.sh.
# It is refused unless MLV2.TAR is the shipped one, byte for byte.
# MLV2_ILCE6400_INSTALL_EXIT=1 (joint form only, not with the two above) builds that issue's fix: the joint
# build with the worker sd_boot_ilce6400_install_exit.sh, which ends after the install and leaves the mods ON.
# The same MLV2.TAR check applies.
set -euo pipefail
cd "$(dirname "$0")/../../.."
usage() {
    echo "Usage: build_wsl.sh NEW_OUTPUT_DIR [--target ilce_6400|ilce_6400a|a6100|a7c|a7c_203|ilce_7m3|ilce_7rm3a|ilce_7rm4a|zv_e10|rx100m7]"
    echo "  rx100m7 selects DSC-RX100M7 1.00 (29110_03.2021050601) and requires --phase-b-archive FILE."
}
if [[ ${1:-} == --help ]]; then usage; exit 0; fi
if [[ $# -eq 0 ]]; then usage >&2; exit 2; fi
OUT=$1
shift
TARGET="${MLV2_TARGET:-ilce_6400}"
phase_b_archive=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --target) TARGET="$2"; shift 2 ;;
        --target=*) TARGET="${1#*=}"; shift ;;
        --phase-b-archive)
            [[ $# -ge 2 && -n "$2" ]] || { echo "Missing --phase-b-archive file" >&2; exit 2; }
            phase_b_archive="$2"; shift 2 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done
FORM="${MLV2_ILCE6400_FORM:-standalone}"
if [[ "$FORM" != standalone && "$FORM" != joint ]]; then
    echo "MLV2_ILCE6400_FORM must be standalone or joint, not '$FORM'" >&2
    exit 2
fi
if [[ "$FORM" == joint && "$TARGET" != ilce_6400 && "$TARGET" != a6400 ]]; then
    echo "MLV2_ILCE6400_FORM=joint is for --target ilce_6400 only" >&2
    exit 2
fi
STOP_ONLY="${MLV2_ILCE6400_STOP_ONLY:-0}"
if [[ "$STOP_ONLY" != 0 && ( "$STOP_ONLY" != 1 || "$FORM" != joint ) ]]; then
    echo "MLV2_ILCE6400_STOP_ONLY must be 0 or 1, and 1 needs MLV2_ILCE6400_FORM=joint" >&2
    exit 2
fi
PATCH_EXIT="${MLV2_ILCE6400_PATCH_EXIT:-0}"
if [[ "$PATCH_EXIT" != 0 && ( "$PATCH_EXIT" != 1 || "$FORM" != joint || "$STOP_ONLY" == 1 ) ]]; then
    echo "MLV2_ILCE6400_PATCH_EXIT must be 0 or 1, and 1 needs MLV2_ILCE6400_FORM=joint" \
        "without MLV2_ILCE6400_STOP_ONLY=1" >&2
    exit 2
fi
INSTALL_EXIT="${MLV2_ILCE6400_INSTALL_EXIT:-0}"
if [[ "$INSTALL_EXIT" != 0 && ( "$INSTALL_EXIT" != 1 || "$FORM" != joint || "$STOP_ONLY" == 1 ||
    "$PATCH_EXIT" == 1 ) ]]; then
    echo "MLV2_ILCE6400_INSTALL_EXIT must be 0 or 1, and 1 needs MLV2_ILCE6400_FORM=joint" \
        "without MLV2_ILCE6400_STOP_ONLY=1 or MLV2_ILCE6400_PATCH_EXIT=1" >&2
    exit 2
fi
# poke() has no caller in the stop-only guard.
guard_defs=()
if [[ "$STOP_ONLY" == 1 ]]; then guard_defs=(-DMLV2_SKIP_POKE=1 -Wno-unused-function); fi
if [[ "$FORM" == joint && "${CI_SKIP_SYSROOT:-0}" == 1 ]]; then
    echo "MLV2_ILCE6400_FORM=joint builds the SD companions, which CI_SKIP_SYSROOT=1 skips" >&2
    exit 2
fi
# What the small guard links against. libc-2.11.2.so refers to symbols of its own ld-linux.so.3, so the
# joint form names both; the linker script beside them in some setups is not needed.
compact_libs=()
if [[ "$FORM" == joint ]]; then
    if [[ -z "${MLV2_COMPACT_LIBC:-}" ]]; then
        echo "MLV2_ILCE6400_FORM=joint needs MLV2_COMPACT_LIBC=/path/to/this camera's libc-2.11.2.so" \
            "(with its ld-linux.so.3 beside it)" >&2
        exit 2
    fi
    compact_libs=("$MLV2_COMPACT_LIBC" "$(dirname "$MLV2_COMPACT_LIBC")/ld-linux.so.3")
    compact_shas=(2b294f4c256aebb2746cacddefc39c33c448a0d7f18c2813daa54109c445b910
        bea521ec613680aae1f9237ccdec52b79169b079969f184d62b3e7f6b1ee5246)
    for i in 0 1; do
        if [[ ! -f "${compact_libs[i]}" ]] ||
            ! sha256sum < "${compact_libs[i]}" | grep -q "^${compact_shas[i]} "; then
            echo "MLV2_COMPACT_LIBC: ${compact_libs[i]} is missing or is not the ILCE-6400 FW 2.00 file" \
                "(sha256 ${compact_shas[i]})" >&2
            exit 2
        fi
    done
fi
if [[ "$TARGET" == "rx100m7" ]]; then
    if [[ -z "$phase_b_archive" ]]; then
        echo "DSC-RX100M7 1.00 (29110_03.2021050601) requires --phase-b-archive FILE" >&2
        exit 2
    fi
    exec python3 -m tools.native_camera.mlv2.rx100m7_core -- "$phase_b_archive" "$OUT"
elif [[ -n "$phase_b_archive" ]]; then
    echo "--phase-b-archive requires --target rx100m7" >&2
    exit 2
fi
if [[ "$TARGET" == "a6400" ]]; then
    TARGET="ilce_6400"
elif [[ "$TARGET" == "ilce_6100" ]]; then
    TARGET="a6100"
elif [[ "$TARGET" == "ilce_7c" ]]; then
    TARGET="a7c"
elif [[ "$TARGET" == "ilce_7c_203" ]]; then
    TARGET="a7c_203"
elif [[ "$TARGET" == "a7m3" || "$TARGET" == "a7iii" ]]; then
    TARGET="ilce_7m3"
elif [[ "$TARGET" == "zve10" || "$TARGET" == "zv-e10" ]]; then
    TARGET="zv_e10"
fi
mkdir "$OUT"
D=tools/native_camera/mlv2
# WSL path only: this gcc/glibc line does not produce the shipped artifact. The guard in
# artifacts/tests/mlv2-fw200-build-1/ is the zig/musl build (resolved by artifact evidence: its six-argument
# __libc_start_main), see docs/evidence/notes/ilce6400-fw200-8257-macos-patch-notes.md.
CC=arm-linux-gnueabi-gcc
common=(-mthumb -mcpu=cortex-a5 -mfloat-abi=softfp -Os -ffreestanding -fno-builtin -nostdlib
        -nostartfiles -fno-stack-protector -fomit-frame-pointer -Wall -Wextra -Werror
        -Wno-unused-parameter)
target_defs=()
if [[ "$TARGET" == "ilce_6400a" ]]; then
    target_defs=(-DMLV2_TARGET_ILCE6400A=1)
    SHIM_LD="$OUT/shim-target.ld"
    sed -e 's/0x05662800/0x05d76800/' -e 's/0x05663000/0x05d77000/' "$D/shim.ld" > "$SHIM_LD"
    sed -e 's/0x05662800/0x05d77800/' -e 's/0x05663000/0x05d78000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05d77800u
    RELOC_VIEW=0x12f56000u
elif [[ "$TARGET" == "a6100" ]]; then
    target_defs=(-DMLV2_TARGET_A6100=1)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "a7c" ]]; then
    target_defs=(-DMLV2_TARGET_A7C=1)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "a7c_203" ]]; then
    # ILCE-7C FW 2.03 (E0828): same body, shim cave and reference bases as a7c; only the
    # viewUnified2.so offsets moved (MLV2_TARGET_A7C_203).
    target_defs=(-DMLV2_TARGET_A7C_203=1)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "ilce_7m3" ]]; then
    # VFPv3-D16 is the FPU the CXD90045 kernel requires (E0656); no NEON may reach the camera (E0807).
    target_defs=(-DMLV2_TARGET_ILCE7M3=1 -mfpu=vfpv3-d16)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "ilce_7rm3a" ]]; then
    # ILCE-7RM3A 8.2.6.0 (E2768): the ILCE-7M3 menu code; same FPU rule, VFP allowed, no NEON.
    target_defs=(-DMLV2_TARGET_ILCE7RM3A=1 -mfpu=vfpv3-d16)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "zv_e10" ]]; then
    # ZV-E10 2.02 (E2770): ILCE-6400 reference bases, guard and core relocate for the live layout.
    target_defs=(-DMLV2_TARGET_ZVE10=1)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "ilce_7rm4a" ]]; then
    # ILCE-7RM4A 1.13 (E0828): ILCE-6400 menu code at other offsets, ILCE-6400 reference bases. Same
    # CXD90045 Cortex-A5 FPU rule as the ILCE-7M3: VFP allowed, no NEON.
    target_defs=(-DMLV2_TARGET_ILCE7RM4A=1 -mfpu=vfpv3-d16)
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
elif [[ "$TARGET" == "ilce_6400" ]]; then
    SHIM_LD="$D/shim.ld"
    sed -e 's/0x05662800/0x05663800/' -e 's/0x05663000/0x05664000/' "$D/shim.ld" > "$OUT/shim-reloc.ld"
    RELOC_SHIM=0x05663800u
    RELOC_VIEW=0x155f6000u
else
    echo "Unsupported target: $TARGET" >&2
    exit 2
fi

# Shim: linked at the reference cave address. A second link moves the shim by 0x1000 and the
# viewUnified2.so base by 0x10000; package.py diffs the two images to record the relocations.
"$CC" "${common[@]}" "${target_defs[@]}" -fno-pic -Wl,--build-id=none -T "$SHIM_LD" \
    "$D/shim.c" "$D/mlv2_trampoline.S" -o "$OUT/shim.elf"
"$CC" "${common[@]}" "${target_defs[@]}" -fno-pic -Wl,--build-id=none -T "$OUT/shim-reloc.ld" \
    -DMLV2_SHIM_ADDR="$RELOC_SHIM" -DMLV2_VIEW_BASE="$RELOC_VIEW" \
    "$D/shim.c" "$D/mlv2_trampoline.S" -o "$OUT/shim-reloc.elf"

# Core: position-independent. Compile to an object first and reject absolute relocations.
"$CC" "${common[@]}" "${target_defs[@]}" -fpie -fvisibility=hidden -c "$D/core.c" -o "$OUT/core.o"
if arm-linux-gnueabi-readelf -rW "$OUT/core.o" | grep -E "R_ARM_(ABS32|GOT|TARGET1|PLT32|JUMP_SLOT|GLOB_DAT)"; then
    echo "core.o has absolute or GOT relocations; it would not be position-independent" >&2
    exit 1
fi
arm-linux-gnueabi-ld --build-id=none -T "$D/core.ld" "$OUT/core.o" -o "$OUT/core.elf" \
    "$(arm-linux-gnueabi-gcc -mthumb -print-libgcc-file-name)"

# Disassembly checks read the whole objdump output first: 'objdump | grep -q' under pipefail lets grep's
# early exit SIGPIPE objdump, and the failed pipeline then reads as "no match".
for f in "$OUT/shim.elf" "$OUT/core.elf"; do
    dis=$(arm-linux-gnueabi-objdump -d "$f")
    if grep -E "<(memcpy|memset|__aeabi_[a-z]*div[a-z]*)>" <<< "$dis"; then
        echo "Unexpected runtime helper in $f" >&2
        exit 1
    fi
done
python3 tools/native_camera/mlv2/package.py "$OUT" --target "$TARGET"

# On-camera guard (static ARM binary, runs as root over ptrace).
"$CC" -static -O2 -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=softfp \
    "${target_defs[@]}" "${guard_defs[@]}" "$D/mlv2_guard.c" -o "$OUT/mlv2_guard_arm"

# Optional compact dynamic guard (~14 KiB vs 525 KiB static) across CXD90045 targets when a
# compatible BIONZ X libc-2.11.2.so is available locally (fail-closed if absent).
if [[ "${CI_SKIP_SYSROOT:-0}" != "1" ]]; then
    COMPACT_LIBC="${MLV2_COMPACT_LIBC:-}"
    if [[ -z "$COMPACT_LIBC" ]]; then
        for cand in \
            "firmware/extracted_a7c_203/firmware.tar_unpacked/0700_part_image/dev/nflasha7_unpacked/lib/libc-2.11.2.so" \
            "firmware/extracted_a6400a_v101/firmware.tar_unpacked/0700_part_image/dev/nflasha7_unpacked/lib/libc-2.11.2.so" \
            "artifacts/native/usb-debugger-e0401/libc.so.6"; do
            if [[ -f "$cand" ]]; then
                COMPACT_LIBC="$cand"
                break
            fi
        done
    fi
    if [[ -n "$COMPACT_LIBC" && -f "$COMPACT_LIBC" ]]; then
        [[ ${#compact_libs[@]} -gt 0 ]] || compact_libs=("$COMPACT_LIBC")
        mkdir -p "$OUT/companion"
        "$CC" -O2 -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=softfp \
            -nostdlib -fno-stack-protector \
            -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -U_TIME_BITS -D_TIME_BITS=32 \
            -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \
            "${target_defs[@]}" "${guard_defs[@]}" \
            -Wl,-e,_start,-z,defs,-z,max-page-size=4096,--dynamic-linker=/lib/ld-linux.so.3,--build-id=none,--hash-style=both \
            tools/native_camera/probe_start.S "$D/mlv2_guard.c" \
            "${compact_libs[@]}" -lgcc \
            -o "$OUT/companion/mlv2_guard_compact.elf"
        arm-linux-gnueabi-strip -s "$OUT/companion/mlv2_guard_compact.elf"
    fi
fi

# The joint debugger package invokes this separate worker in the background.
# Only the matching archive can supply executable code to it.
if [[ "${CI_SKIP_SYSROOT:-0}" != "1" && "$TARGET" != "a7c" && "$TARGET" != "a7c_203" && "$TARGET" != "ilce_7m3" && "$TARGET" != "ilce_7rm3a" && "$TARGET" != "zv_e10" && ( "$TARGET" != "a6100" || -f "mods/ilce_6100/PhotonBin6MP.mod" ) ]]; then
    if [[ "$TARGET" == "ilce_6400" || "$TARGET" == "a6100" || "$TARGET" == "ilce_7rm4a" || -f "mods/ilce_6400a/MenuTouchFull.mod" ]]; then
        mkdir -p "$OUT/companion" "$OUT/card"
        "$CC" -DMLV2_BARE_ARM -nostdlib -static -O2 -ffreestanding -fno-builtin \
            -fno-tree-loop-distribute-patterns -Wall -Wextra -Werror \
            -march=armv7-a -mfloat-abi=softfp \
            -Wl,-e,_start,--build-id=none,-z,max-page-size=4096 \
            "$D/card_read.c" -lgcc -o "$OUT/companion/mlv2_card_read.elf"
        arm-linux-gnueabi-strip -s "$OUT/companion/mlv2_card_read.elf"
        hook_defs=("${target_defs[@]}")
        if [[ "$TARGET" == "ilce_6400" && "$FORM" == standalone ]]; then
            hook_defs+=(-DMLV2_TARGET_ILCE6400_STANDALONE=1)
        fi
        "$CC" -O2 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns \
            -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=softfp -nostdlib -fPIC -shared \
            "${hook_defs[@]}" \
            -Wl,-soname,mlv2_sd_boot_hook.so,-Bsymbolic,-z,defs,-z,noexecstack,--build-id=none,-z,max-page-size=4096,--hash-style=both \
            "$D/sd_boot_hook.c" -lgcc -o "$OUT/companion/mlv2_sd_boot_hook.so"
        arm-linux-gnueabi-strip -s "$OUT/companion/mlv2_sd_boot_hook.so"
        A6400A_LIB_DIR="firmware/extracted_a6400a_v101/firmware.tar_unpacked/0700_part_image/dev/nflasha7_unpacked/lib"
        if [[ "$TARGET" == "ilce_6400a" && -f "$A6400A_LIB_DIR/libc-2.11.2.so" ]]; then
            "$CC" -O2 -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=softfp \
                -nostdlib -fno-stack-protector \
                -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -U_TIME_BITS -D_TIME_BITS=32 \
                -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \
                "${target_defs[@]}" \
                -Wl,-e,_start,-z,defs,-z,max-page-size=4096,--dynamic-linker=/lib/ld-linux.so.3,--build-id=none,--hash-style=both \
                tools/native_camera/probe_start.S "$D/mlv2_guard.c" \
                "$A6400A_LIB_DIR/libc-2.11.2.so" -lgcc \
                -o "$OUT/companion/mlv2_guard_compact.elf"
            arm-linux-gnueabi-strip -s "$OUT/companion/mlv2_guard_compact.elf"
        fi
        # ILCE-7RM4A (E0828): packaged below, once its demo mods are built.
        if [[ "$TARGET" != "ilce_7rm4a" ]]; then
            sd_pkg=()
            if [[ "$FORM" == joint ]]; then
                # WiFiSync from this tree: $OUT/wifisync/WiFiSync.mod is its usual Mod Manager pack, and
                # a second pack of the same objects with the auto-on flag goes into MLV2.TAR.
                bash mods/wifisync/build_wsl.sh "$OUT/wifisync" --auto-on-out "$OUT/wifisync/WiFiSync-auto-on.mod"
                sd_pkg=(--wifisync-auto-on "$OUT/wifisync/WiFiSync-auto-on.mod")
            fi
            if [[ "$STOP_ONLY" == 1 ]]; then sd_pkg+=(--stop-only); fi
            if [[ "$PATCH_EXIT" == 1 ]]; then sd_pkg+=(--patch-exit); fi
            if [[ "$INSTALL_EXIT" == 1 ]]; then sd_pkg+=(--install-exit); fi
            python3 -m tools.research.package_mlv2_sd --build "$OUT" --target "$TARGET" "${sd_pkg[@]}"
        fi
    fi
fi

# SMOD v2 test mod for the Unicorn harness (hook target lives only in the harness).
"$CC" "${common[@]}" -fpie -fvisibility=hidden -c "$D/test_mod.c" -o "$OUT/test_mod.o"
arm-linux-gnueabi-ld --build-id=none -T "$D/mod_v2.ld" "$OUT/test_mod.o" -o "$OUT/test_mod.elf"
python3 -m tools.research.pack_mod_v2 --elf "$OUT/test_mod.elf" --name "Test Mod" --on t_life --off t_life     --hook 0x33000100:2de9f04788b04ff014080122:t_hook --out "$OUT/TestMod.mod" > /dev/null
python3 -m tools.research.pack_mod_v2 --elf "$OUT/test_mod.elf" --name "USB Streaming Test" --on t_life --off t_life     --action --out "$OUT/ActionTest.mod" > /dev/null
python3 -m tools.research.pack_mod_v2 --elf "$OUT/test_mod.elf" --name "Submenu Test" --on t_life --off t_life \
    --bss 16 --submenu-bss-off 4 --submenu-cfg t_cfg \
    --hook 0x33000100:2de9f04788b04ff014080122:t_hook \
    --submenu-item "Binning Mode:0:2x2 Bayer|2x2 Mono|Sensor Only" \
    --submenu-item "Photon Gain:0:+2 EV (4x)|+1 EV (2x)|+0 EV (1x)" \
    --submenu-item "Spatial Kernel:1:Binomial|Box Sum" \
    --submenu-item "ARW Output:0:16-bit Uncomp|14-bit cRAW" \
    --submenu-item "FD Conv Gain:0:Force HCG|Stock Auto|Force LCG" \
    --out "$OUT/SubmenuTest.mod" > /dev/null

# ILCE-7M3: hookless diagnostic mods (E0807) and a NEON check on everything that runs inside im.elf.
# The ILCE-7RM3A (E2768) and ILCE-7RM4A (E0828) builds get the same mods and check.
if [[ "$TARGET" == "ilce_7m3" || "$TARGET" == "ilce_7rm3a" || "$TARGET" == "ilce_7rm4a" ]]; then
    "$CC" "${common[@]}" "${target_defs[@]}" -fpie -fvisibility=hidden -c "$D/hello_mod.c" -o "$OUT/hello_mod.o"
    arm-linux-gnueabi-ld --build-id=none -T "$D/mod_v2.ld" "$OUT/hello_mod.o" -o "$OUT/hello_mod.elf"
    python3 -m tools.research.pack_mod_v2 --elf "$OUT/hello_mod.elf" --name "Hello A7M3" \
        --on hello_life --off hello_life --out "$OUT/HelloA7M3.mod" > /dev/null
    python3 -m tools.research.pack_mod_v2 --elf "$OUT/hello_mod.elf" --name "Hello Action" --action \
        --on hello_action --off hello_action --out "$OUT/HelloAction.mod" > /dev/null
    python3 -m tools.research.pack_mod_v2 --elf "$OUT/hello_mod.elf" --name "Hello Options" \
        --on hello_opts --off hello_opts --bss 8 --submenu-bss-off 0 --submenu-cfg hello_opts_cfg \
        --submenu-item "Greeting:0:Hi|Hello|Hey" --submenu-item "Repeat:1:1x|2x|3x" \
        --out "$OUT/HelloOptions.mod" > /dev/null
    # No address column: offsets such as "d18:" would otherwise read as register d18.
    for f in "$OUT/shim.elf" "$OUT/core.elf" "$OUT/hello_mod.elf"; do
        dis=$(arm-linux-gnueabi-objdump -d --no-addresses --no-show-raw-insn "$f")
        if grep -E $'\t(vld[1-4]|vst[1-4]|vdup|vmov\\.i|vorr|veor|vadd\\.i)|[[:space:],{]q[0-9]+|[[:space:],{]d(1[6-9]|2[0-9]|3[01])\\b' <<< "$dis"; then
            echo "NEON instruction in $f" >&2
            exit 1
        fi
    done
fi

# ILCE-7RM4A SD package (E0828): MLV2.TAR with the guard, core and the three demo mods, and the worker
# with its digest pinned.
if [[ "$TARGET" == "ilce_7rm4a" && -d "$OUT/companion" ]]; then
    python3 -m tools.research.package_mlv2_sd --build "$OUT" --target ilce_7rm4a
fi
