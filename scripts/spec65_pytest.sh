#!/usr/bin/env bash
# Spec #65 check (markwhat1/a6400-wifi #65, fork only): check.toml's `quick`
# pytest step, and the shared settings scripts/spec65_check_full.sh and
# scripts/spec65_scripts.sh source.
#
# Usage: bash scripts/spec65_pytest.sh [--pytest-flag ...] [PATH | NODE_ID ...]
#   check.py appends the test files it picked (`check merge` reruns failing node
#   IDs the same way). Words starting with `-` go to pytest as they are, so give
#   a flag's value in --name=value form.
#
# - Drops the script-style suites in SPEC65_SCRIPT_SUITES: they read argv at
#   import or need a build directory, so pytest must never collect them.
#   check.toml's [run] runs them through scripts/spec65_scripts.sh.
# - Exits 0 when no pytest path is left.
# - Deselects the known baseline failures in SPEC65_BASELINE_DESELECT, the one
#   list both check wrappers read, and fails when pytest's deselected count is
#   not the number of those IDs the given paths cover: an ID that no longer
#   exists, or any other deselection, fails the step.
# - Puts the ARM cross toolchain on PATH first: without it the ARM-built tests
#   skip, and the baseline in check.toml was measured with it.
# - Names the camera's libc for the joint build (SPEC65_COMPACT_LIBC) and hides
#   any QEMU build on this PC, both below.
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/_common.sh"

SPEC65_ROOT=$REPO_ROOT

# The libc-2.11.2.so of the ILCE-6400 FW 2.00 dump, with its ld-linux.so.3 in
# the same folder; never in git. Set SPEC65_COMPACT_LIBC to use another copy.
# Joint builds get it as MLV2_COMPACT_LIBC (build_wsl.sh checks both hashes).
# It has its own name so that other builds do not pick it up.
export SPEC65_COMPACT_LIBC=${SPEC65_COMPACT_LIBC:-$HOME/Claude-Code/_scratch/a6400-office/spec31/qemu/libc/libc-2.11.2.so}

# The tests that need a patched QEMU look in these two, or in
# ~/sony-a6400-qemu-11.1.3. The baseline in check.toml was measured without a
# QEMU build, and the one ticket #72 left in the home folder is an ILCE-6400
# build that 19 of them fail on. So the check names a folder that never exists,
# whatever is in the home folder, and they skip as in the baseline.
export A6400_QEMU_DIR=$SPEC65_ROOT/artifacts/spec65-check/no-qemu-build
export A6400_QEMU_BUILD=$A6400_QEMU_DIR

# Every test-level node ID that fails at base (475d1fb33, cad-doctor, ticket
# #66) when its file runs on its own, outside spec #65. 8 IDs; the reason
# heads each group.
SPEC65_BASELINE_DESELECT=(
    # Unicorn harness: unhandled lseek (syscall 19, 0x13) from the ARM-built mod
    # code. These run only with arm-linux-gnueabi-gcc on PATH and skip without.
    "tests/test_mlv2_excl_and_composable.py::TestCine422BitrateBoostAndDcv::test_cine422_and_bitrate_boost_composable_both_orders"
    "tests/test_mlv2_excl_and_composable.py::TestCine422BitrateBoostAndDcv::test_cine422_dcv_own_mount_preserves_foreign_bind_mount"
    "tests/test_open_gate_32_mod.py::TestOpenGateModPackagingAndSyntheticUnicorn::test_full_smnu_matrix_and_relocatability_at_two_bases"
    "tests/test_open_gate_32_mod.py::TestOpenGateModPackagingAndSyntheticUnicorn::test_ilce_6100_build_refuses_other_bodies"
    "tests/test_bitrate_boost_mod.py::TestBitrateBoostMutation::test_wrong_address_builds_write_nothing"
    "tests/test_movie_nr_mod.py::TestMovieNrMutation::test_wrong_camshadow_slot_build_writes_nothing"
    "tests/test_movie_nr_mod.py::TestMovieNrMutation::test_wrong_got_slot_build_writes_nothing"
    # Host ffmpeg 6.1.1 decodes the clip as 875000 us; the test expects 1000000.
    "tests/test_verify_open_gate.py::OpenGateTests::test_decodes_all_frames_of_a_square_pixel_3_to_2_clip"
)

SPEC65_SCRIPT_SUITES=(
    tools/native_camera/mlv2/test_mlv2_guard_host.py
    tools/native_camera/mlv2/test_mlv2_unicorn.py
    mods/wifisync/test_wifisync_host.py
)

# CC: ~/.local/bin/cc on this machine is not a compiler.
SPEC65_PY=(env CC=/usr/bin/gcc uv run --no-project --with pytest --with pyelftools
    --with unicorn --with capstone --with pillow python)

# The last pytest summary line spec65_pytest saw (`N passed, M skipped ... in Ts`).
SPEC65_SUMMARY=""

spec65_toolchain() {
    command -v arm-linux-gnueabi-gcc >/dev/null && return 0
    local env_sh=${SPEC65_ARMTC_ENV:-$HOME/Claude-Code/_scratch/a6400-office/armtc/env.sh}
    if [[ ! -f $env_sh ]]; then
        echo "spec65: no arm-linux-gnueabi-gcc on PATH and no $env_sh;" \
            "set SPEC65_ARMTC_ENV to the ARM toolchain's env.sh" >&2
        return 1
    fi
    # shellcheck source=/dev/null
    . "$env_sh"
}

# tests/test_liveview_quality_mod.py compiles with the first `cc` on PATH, and
# in a Claude shell that is ~/.local/bin/cc, a launcher, not a compiler. This
# puts a `cc` that is /usr/bin/gcc first; every other command resolves as before.
spec65_host_cc() {
    local bin=$SPEC65_ROOT/artifacts/spec65-check/bin
    [[ -x /usr/bin/gcc ]] || return 0
    mkdir -p "$bin" && ln -sfn /usr/bin/gcc "$bin/cc" || return 1
    PATH=$bin:$PATH
}

# How many baseline IDs the given paths cover: a path that is the ID, one of its
# parent node IDs, its file, or a folder above it.
spec65_covered() {
    local id arg n=0
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        for arg in "$@"; do
            arg=${arg#./}
            arg=${arg%/}
            if [[ $arg == . || $id == "$arg" || $id == "$arg"::* || $id == "$arg"/* ]]; then
                n=$((n + 1))
                break
            fi
        done
    done
    echo "$n"
}

# Fails, naming each, when a baseline ID no longer collects. It collects the
# IDs' files, not the IDs: one ID pytest cannot find stops the whole collection.
spec65_ids_exist() {
    local out="" id file files=() missing=0
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        file=${id%%::*}
        [[ -f $SPEC65_ROOT/$file && " ${files[*]} " != *" $file "* ]] && files+=("$file")
    done
    if ((${#files[@]})); then
        out=$(cd "$SPEC65_ROOT" && "${SPEC65_PY[@]}" -m pytest -q --collect-only -p no:cacheprovider \
            "${files[@]}" 2>&1)
    fi
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        if ! grep -qxF "$id" <<<"$out"; then
            echo "spec65: FAIL: baseline ID no longer exists: $id"
            missing=1
        fi
    done
    return "$missing"
}

spec65_pytest() {
    local flags=() paths=() arg file suite script id
    for arg in "$@"; do
        if [[ $arg == -* ]]; then
            flags+=("$arg")
            continue
        fi
        file=${arg%%::*}
        file=${file#./}
        script=0
        for suite in "${SPEC65_SCRIPT_SUITES[@]}"; do
            [[ $file == "$suite" ]] && script=1
        done
        if ((script)); then
            echo "spec65 pytest: dropped $arg (script-style suite; check.toml [run] runs it)"
        else
            paths+=("$arg")
        fi
    done
    if ((${#paths[@]} == 0)); then
        echo "spec65 pytest: no pytest files left; nothing to run"
        return 0
    fi
    spec65_toolchain || return 1
    spec65_host_cc || return 1
    local deselect=() want got log rc
    for id in "${SPEC65_BASELINE_DESELECT[@]}"; do
        deselect+=(--deselect "$id")
    done
    want=$(spec65_covered "${paths[@]}")
    # tee writes our own stdout as it is (never reopened through /dev/fd, which
    # truncates a log file the caller redirected to) and keeps a copy to read.
    mkdir -p "$SPEC65_ROOT/artifacts/spec65-check" || return 1
    log=$(mktemp "$SPEC65_ROOT/artifacts/spec65-check/pytest-XXXXXX.log") || return 1
    (
        set -o pipefail
        cd "$SPEC65_ROOT" &&
            "${SPEC65_PY[@]}" -m pytest -q -p no:cacheprovider "${deselect[@]}" "${flags[@]}" \
                "${paths[@]}" 2>&1 | tee "$log"
    )
    rc=$?
    SPEC65_SUMMARY=$(grep -E '\bin [0-9.]+s\b' "$log" | tail -n 1)
    rm -f "$log"
    got=$(grep -oE '[0-9]+ deselected' <<<"$SPEC65_SUMMARY" | grep -oE '[0-9]+')
    got=${got:-0}
    if ((got != want)); then
        echo "spec65 pytest: FAIL: pytest deselected $got, expected $want (the baseline IDs" \
            "these paths cover): an ID in SPEC65_BASELINE_DESELECT no longer exists, or" \
            "something else deselected a test"
        ((rc)) || rc=1
    fi
    return "$rc"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    spec65_pytest "$@"
    exit
fi
