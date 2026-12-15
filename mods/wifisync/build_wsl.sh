#!/bin/bash
# Build WiFiSync.mod (SMOD v2): one package for every camera profile in
# mods/wifisync/camera_profiles/ (ten today: ILCE-6400 2.00 builds 8.2.5.7 and
# 8.2.6.0, ILCE-6400A 1.01, ILCE-6100, ILCE-6600 1.10 and ILCE-7RM3A 8.2.6.0,
# ILCE-7M3 4.04, and on offline proof only ILCE-7C 2.00, ILCE-7C 2.03 and
# ZV-E10 2.02); the mod
# picks the profile at ON from the body (/version.txt) and the running libraries.
# At ON it also finds its addresses itself in the running camera (wifisync.cfg
# resolver=shadow or decide, mods/wifisync/README.md).
# Usage: build_wsl.sh OUTPUT_DIR [--target multi] [--auto-on-out FILE]
# The former per-body targets (ilce_6400, ilce_6400_8257) and ilce_6400a are
# accepted as names of the same package, so older commands keep working.
# --auto-on-out FILE also packs the same objects with the auto-on flag to FILE,
# for the joint ILCE-6400 SD boot package (MLV2_ILCE6400_FORM=joint in
# tools/native_camera/mlv2/build_wsl.sh). WiFiSync.mod is unchanged by it.
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=${1:?usage: build_wsl.sh OUTPUT_DIR [--target multi] [--auto-on-out FILE]}
shift
TARGET="${MOD_TARGET:-multi}"
AUTO_ON_OUT=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --target) TARGET="$2"; shift 2 ;;
    --target=*) TARGET="${1#*=}"; shift ;;
    --auto-on-out) AUTO_ON_OUT="${2:?--auto-on-out needs a FILE}"; shift 2 ;;
    --auto-on-out=*) AUTO_ON_OUT="${1#*=}"; shift ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

case "$TARGET" in
  multi) ;;
  ilce_6400|ilce_6400_8257|ilce_6400a)
    echo "note: --target $TARGET builds the multi-profile package (every camera profile)" >&2 ;;
  *)
    echo "Unsupported target: $TARGET (expected multi; ilce_6400, ilce_6400_8257 and ilce_6400a are aliases)" >&2
    exit 2 ;;
esac
mkdir -p "$OUT"

MD=mods/wifisync
common=(-mthumb -mcpu=cortex-a5 -mno-unaligned-access -mfpu=vfpv3-d16 -mfloat-abi=softfp -O2
        -ffreestanding -fno-builtin -nostdlib -fno-stack-protector
        -fno-tree-vectorize -fno-unwind-tables -fno-asynchronous-unwind-tables
        -Wall -Wextra -Werror -fpie -fvisibility=hidden)

python3 -m tools.research.wifisync_embed --out "$OUT/wifisync_ap_script.h"
# The camera profile table must match mods/wifisync/camera_profiles/ (docs/WIFISYNC_PORTING.md).
python3 -m tools.research.wifisync_camera_header --check

arm-linux-gnueabi-gcc "${common[@]}" -I"$MD" -I"$OUT" -c "$MD/wifisync_core.c" -o "$OUT/wifisync_core.o"
arm-linux-gnueabi-gcc "${common[@]}" -I"$MD" -I"$OUT" -c "$MD/wifisync_mod.c"  -o "$OUT/wifisync_mod.o"
arm-linux-gnueabi-gcc "${common[@]}" -I"$MD" -c "$MD/wifisync_hook.S" -o "$OUT/wifisync_hook.o"
# The universal mod's units, with the mod's flags: the resolver (addresses found in the
# running camera), the generic capture trampoline, the body identity and trust table, and
# the Wi-Fi power pin read from the camera (with its adapter to the resolver).
UNITS=(wifisync_resolver wifisync_trampoline wifisync_trust wifisync_pin wifisync_pin_rs)
for u in "${UNITS[@]}"; do
  arm-linux-gnueabi-gcc "${common[@]}" -I"$MD" -c "$MD/$u.c" -o "$OUT/$u.o"
done
UNIT_OBJS=()
for u in "${UNITS[@]}"; do UNIT_OBJS+=("$OUT/$u.o"); done

for o in "$OUT/wifisync_core.o" "$OUT/wifisync_mod.o" "$OUT/wifisync_hook.o" "${UNIT_OBJS[@]}"; do
  if arm-linux-gnueabi-readelf -rW "$o" | grep -E "R_ARM_(ABS32|GOT|TARGET1|PLT32|JUMP_SLOT|GLOB_DAT|MOV32|PREL31)"; then
    echo "$o has non-position-independent relocations" >&2
    exit 1
  fi
done

arm-linux-gnueabi-ld --build-id=none -T tools/native_camera/mlv2/mod_v2.ld \
  "$OUT/wifisync_core.o" "$OUT/wifisync_mod.o" "$OUT/wifisync_hook.o" "${UNIT_OBJS[@]}" \
  -o "$OUT/wifisync.elf"

if arm-linux-gnueabi-objdump -d "$OUT/wifisync.elf" | grep -qE "<(__aeabi_[a-z0-9]+|memcpy|memset|memcmp|strlen|strcmp)>"; then
  echo "unexpected runtime helper imported by wifisync.elf" >&2
  arm-linux-gnueabi-objdump -d "$OUT/wifisync.elf" | grep -E "<(__aeabi_[a-z0-9]+|memcpy|memset|memcmp|strlen|strcmp)>" >&2 || true
  exit 1
fi

arm-linux-gnueabi-objdump -d "$OUT/wifisync.elf" > "$OUT/wifisync.dis"

# A Thumb TBB/TBH jump table is a data region inside .text: pack_mod_v2
# relocates any of its words that happens to look like a library address, and
# the loader would then rewrite the table (a switch statement once did this).
if grep -qE "[[:space:]]tb[bh][[:space:]]" "$OUT/wifisync.dis"; then
  echo "wifisync.elf contains a TBB/TBH jump table; rewrite the switch without one" >&2
  grep -nE "[[:space:]]tb[bh][[:space:]]" "$OUT/wifisync.dis" >&2 || true
  exit 1
fi
arm-linux-gnueabi-nm -n "$OUT/wifisync.elf" > "$OUT/wifisync.sym"

# The mod embeds sizeof(struct ws_mod_state) as a 4-byte rodata word. The ELF is
# linked at 0 and .text starts at 0, so the symbol value is the file offset.
BSS_ADDR=$(arm-linux-gnueabi-readelf -sW "$OUT/wifisync.elf" |
           awk '$8 == "ws_bss_size_bytes" {print $2}')
if [ -z "$BSS_ADDR" ]; then
  echo "ws_bss_size_bytes symbol missing" >&2
  exit 1
fi
BSS_DEC=$((16#$BSS_ADDR))
SEG_OFF=$(arm-linux-gnueabi-readelf -lW "$OUT/wifisync.elf" |
          awk '/LOAD/ {print $2}')
BSS=$(od -An -tu4 -j $((SEG_OFF + BSS_DEC)) -N4 "$OUT/wifisync.elf" | tr -d ' \n')
if [ -z "$BSS" ] || [ "$BSS" -le 0 ]; then
  echo "could not read ws_bss_size_bytes" >&2
  exit 1
fi
BSS_ALIGNED=$(( (BSS + 4095) / 4096 * 4096 ))
echo "bss=$BSS aligned=$BSS_ALIGNED"

pack_args=(
  --elf "$OUT/wifisync.elf"
  --name "WiFiSync"
  --on ws_on --off ws_on
  --bss "$BSS_ALIGNED"
  --submenu-bss-off 4
  --submenu-cfg ws_cfg
  --reloc-layout tools/native_camera/mlv2/reference_layout_ilce6400.txt
  --data-symbol ws_ap_script
  --submenu-item "Standby Mode:0:Low-Power Wi-Fi|Deep Sleep (BLE)"
  --submenu-item "AP Width:0:80 MHz|40 MHz|20 MHz"
  --submenu-item "AP Channel:0:Ch 36|Ch 40|Ch 44|Ch 48"
)
python3 -m tools.research.pack_mod_v2 "${pack_args[@]}" \
  --out "$OUT/WiFiSync.mod" | tee "$OUT/pack.json"

# Mod Loader v2 refuses a module whose code + bss exceed 1 MiB
# (tools/native_camera/mlv2/core.c, SMOD v2 header check).
CODE=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["code_bytes"])' "$OUT/pack.json")
if [ $((CODE + BSS_ALIGNED)) -gt $((1024 * 1024)) ]; then
  echo "code ($CODE) + bss ($BSS_ALIGNED) exceed the loader's 1 MiB limit" >&2
  exit 1
fi

# No hook record: the mod writes the capture hook itself, at the chosen
# profile's ConPutWriteStill (resolver=shadow) or at the one the resolver
# found (resolver=decide, the generic trampoline, whose two words are written
# at ON and are 0 in the package). The only relocated words are the two of
# each profile trampoline (the address of ConPutWriteStill's literal word and
# the resume address), all in libmpr.so.
python3 - "$OUT/pack.json" <<'PY'
import json, sys
sys.path.insert(0, ".")
from tools.research.wifisync_camera_header import load_profiles, mpr_reference, trampoline_words
pack = json.load(open(sys.argv[1]))
lo, _, _ = mpr_reference()
profiles = load_profiles()
want = sorted(w for v in profiles for w in trampoline_words(v, lo))
got = sorted(int(w["value"], 16) for w in pack.get("reloc_words", []))
libs = {w["lib"] for w in pack.get("reloc_words", [])}
if pack.get("hooks") != 0 or got != want or libs != {"libmpr.so"}:
    sys.exit(f"unexpected packaging: hooks={pack.get('hooks')} reloc={pack.get('reloc_words')} want {[hex(w) for w in want]}")
print(f"profiles={len(profiles)} reloc_words={len(got)} (libmpr.so: a literal address and a resume word each)")
PY

sha256sum "$OUT/WiFiSync.mod" > "$OUT/WiFiSync.mod.sha256"

# The joint SD package's copy: the same pack plus the auto-on flag, after the
# checks above passed on WiFiSync.mod.
if [ -n "$AUTO_ON_OUT" ]; then
  python3 -m tools.research.pack_mod_v2 "${pack_args[@]}" --auto-on \
    --out "$AUTO_ON_OUT" > "$OUT/pack-auto-on.json"
fi
