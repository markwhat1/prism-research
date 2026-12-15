#!/usr/bin/env bash
# Spec #65 check (markwhat1/a6400-wifi #65, fork only): the script-style suites
# check.toml's [run] runs. They are scripts, not pytest modules, so
# scripts/spec65_pytest.sh drops them from pytest.
#
# Usage: bash scripts/spec65_scripts.sh mlv2 | wifisync-host
#   mlv2           a fresh joint ILCE-6400 build with the camera's libc
#                  (SPEC65_COMPACT_LIBC in scripts/spec65_pytest.sh), then a default
#                  build (build_wsl.sh --target ilce_6400) and the guard host test and
#                  the Unicorn core test against that one. About 2 min; passes print
#                  ALL GUARD CASES PASSED and ALL SCENARIOS PASSED.
#   wifisync-host  the WiFiSync host matrix. About 7 min; a pass prints
#                  checks=528 failures=0 (at 475d1fb33).
#
# Each run writes under a new artifacts/spec65-check/<time>-<suite>-XXXXXX/
# (git-ignored), with TMPDIR inside it, and removes nothing there.
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/_common.sh"
cd "$REPO_ROOT"
# shellcheck source=scripts/spec65_pytest.sh
. scripts/spec65_pytest.sh
spec65_toolchain

suite=${1:-}
case $suite in
mlv2 | wifisync-host) ;;
*)
    echo "usage: bash scripts/spec65_scripts.sh mlv2 | wifisync-host" >&2
    exit 2
    ;;
esac

mkdir -p artifacts/spec65-check
run=$(mktemp -d "artifacts/spec65-check/$(date +%Y%m%d-%H%M%S)-$suite-XXXXXX")
mkdir "$run/tmp"
TMPDIR="$PWD/$run/tmp"
export TMPDIR
# Set to 1 it skips the SD boot companions this spec builds.
unset CI_SKIP_SYSROOT
echo "spec65 $suite: output in $run"

failed=()
case $suite in
mlv2)
    MLV2_ILCE6400_FORM=joint MLV2_COMPACT_LIBC=$SPEC65_COMPACT_LIBC \
        bash tools/native_camera/mlv2/build_wsl.sh "$run/build-joint" --target ilce_6400
    build=$run/build
    bash tools/native_camera/mlv2/build_wsl.sh "$build" --target ilce_6400
    "${SPEC65_PY[@]}" -m tools.native_camera.mlv2.test_mlv2_guard_host "$build" "$run/guard-host" ||
        failed+=(test_mlv2_guard_host)
    "${SPEC65_PY[@]}" -m tools.native_camera.mlv2.test_mlv2_unicorn "$build" ||
        failed+=(test_mlv2_unicorn)
    ;;
wifisync-host)
    "${SPEC65_PY[@]}" mods/wifisync/test_wifisync_host.py || failed+=(test_wifisync_host)
    ;;
esac

if ((${#failed[@]})); then
    echo "spec65 $suite: FAIL: ${failed[*]} (output in $run)"
    exit 1
fi
echo "spec65 $suite: pass"
