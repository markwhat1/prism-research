#!/bin/bash
# Build WiFiSync.mod (SMOD v2) on macOS using LLVM@22: one package for every
# camera profile in mods/wifisync/camera_profiles/.
# Usage: build_macos.sh OUTPUT_DIR [--target multi]
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=${1:?usage: build_macos.sh OUTPUT_DIR [--target multi]}
shift
TARGET="${MOD_TARGET:-multi}"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --target) TARGET="$2"; shift 2 ;;
    --target=*) TARGET="${1#*=}"; shift ;;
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

LLVM=/opt/homebrew/opt/llvm@22/bin
LLD=/opt/homebrew/opt/lld@22/bin
CC="$LLVM/clang"
LD="$LLD/ld.lld"
READELF="$LLVM/llvm-readelf"
OBJDUMP="$LLVM/llvm-objdump"
NM="$LLVM/llvm-nm"
for tool in "$CC" "$LD" "$READELF" "$OBJDUMP" "$NM"; do
  [[ -x "$tool" ]] || { echo "$tool not found (brew install llvm@22 lld@22)" >&2; exit 1; }
done

PY=./venv/bin/python
[[ -x "$PY" ]] || PY=python3

mkdir -p "$OUT"
MD=mods/wifisync
common=(
  --target=thumbv7-linux-gnueabi
  -mthumb -mcpu=cortex-a5 -mno-unaligned-access -mfpu=vfpv3-d16 -mfloat-abi=softfp -O2
  -ffreestanding -fno-builtin -nostdlib -fno-stack-protector
  -fno-tree-vectorize -fno-jump-tables -fno-unwind-tables -fno-asynchronous-unwind-tables
  -Wall -Wextra -Werror -Wno-unknown-attributes -fpie -fvisibility=hidden
)

"$PY" -m tools.research.wifisync_embed --out "$OUT/wifisync_ap_script.h"
"$PY" -m tools.research.wifisync_camera_header --check

"$CC" "${common[@]}" -I"$MD" -I"$OUT" -c "$MD/wifisync_core.c" -o "$OUT/wifisync_core.o"
"$CC" "${common[@]}" -I"$MD" -I"$OUT" -c "$MD/wifisync_mod.c"  -o "$OUT/wifisync_mod.o"
"$CC" "${common[@]}" -I"$MD" -c "$MD/wifisync_hook.S" -o "$OUT/wifisync_hook.o"

UNITS=(wifisync_resolver wifisync_trampoline wifisync_trust wifisync_pin wifisync_pin_rs
       wifisync_camclk wifisync_camclk_rs)
for u in "${UNITS[@]}"; do
  "$CC" "${common[@]}" -I"$MD" -c "$MD/$u.c" -o "$OUT/$u.o"
done
UNIT_OBJS=()
for u in "${UNITS[@]}"; do UNIT_OBJS+=("$OUT/$u.o"); done

for o in "$OUT/wifisync_core.o" "$OUT/wifisync_mod.o" "$OUT/wifisync_hook.o" "${UNIT_OBJS[@]}"; do
  if "$READELF" -rW "$o" | grep -E "R_ARM_(ABS32|GOT|TARGET1|PLT32|JUMP_SLOT|GLOB_DAT|THM_MOVW_ABS_NC|THM_MOVT_ABS)"; then
    echo "$o has non-position-independent relocations" >&2
    exit 1
  fi
done

"$LD" --build-id=none -T tools/native_camera/mlv2/mod_v2.ld \
  "$OUT/wifisync_mod.o" "$OUT/wifisync_core.o" "$OUT/wifisync_hook.o" "${UNIT_OBJS[@]}" \
  -o "$OUT/wifisync.elf"

if "$OBJDUMP" -d "$OUT/wifisync.elf" | grep -qE "<(memcpy|memset|__aeabi_[a-z]*)>"; then
  echo "unexpected runtime helper in wifisync.elf" >&2
  exit 1
fi

"$OBJDUMP" -d "$OUT/wifisync.elf" > "$OUT/wifisync.dis"
if grep -E "^\s+[0-9a-f]+:\s+([0-9a-f]{4} ?){1,2}\s+v[a-z]" "$OUT/wifisync.dis"; then
  echo "VFP/NEON instruction found in wifisync.elf" >&2
  exit 1
fi
"$NM" -n "$OUT/wifisync.elf" > "$OUT/wifisync.sym"

BSS_ADDR=$("$READELF" -sW "$OUT/wifisync.elf" |
           awk '$8 == "ws_bss_size_bytes" {print $2}')
if [ -z "$BSS_ADDR" ]; then
  echo "ws_bss_size_bytes symbol missing" >&2
  exit 1
fi
BSS_DEC=$((16#$BSS_ADDR))
SEG_OFF=$("$READELF" -lW "$OUT/wifisync.elf" |
          awk '/LOAD/ {print $2}')
BSS=$(od -An -tu4 -j $((SEG_OFF + BSS_DEC)) -N4 "$OUT/wifisync.elf" | tr -d ' \n')
if [ -z "$BSS" ] || [ "$BSS" -le 0 ]; then
  echo "could not read ws_bss_size_bytes" >&2
  exit 1
fi
BSS_ALIGNED=$(( (BSS + 4095) / 4096 * 4096 ))
echo "bss=$BSS aligned=$BSS_ALIGNED"

"$PY" -m tools.research.pack_mod_v2 \
  --elf "$OUT/wifisync.elf" \
  --name "WiFiSync" \
  --on ws_on --off ws_on \
  --bss "$BSS_ALIGNED" \
  --submenu-bss-off 4 \
  --submenu-cfg ws_cfg \
  --reloc-layout tools/native_camera/mlv2/reference_layout_ilce6400.txt \
  --data-symbol ws_ap_script \
  --submenu-item "Standby Mode:0:Low-Power Wi-Fi|Deep Sleep (BLE)" \
  --submenu-item "AP Width:0:80 MHz|40 MHz|20 MHz" \
  --submenu-item "AP Channel:0:Ch 36|Ch 40|Ch 44|Ch 48" \
  --out "$OUT/WiFiSync.mod" | tee "$OUT/pack.json"

CODE=$("$PY" -c 'import json, sys; print(json.load(open(sys.argv[1]))["code_bytes"])' "$OUT/pack.json")
if [ $((CODE + BSS_ALIGNED)) -gt $((1024 * 1024)) ]; then
  echo "code ($CODE) + bss ($BSS_ALIGNED) exceed the loader's 1 MiB limit" >&2
  exit 1
fi

"$PY" - "$OUT/pack.json" <<'PY'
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

shasum -a 256 "$OUT/WiFiSync.mod" | tee "$OUT/WiFiSync.mod.sha256"
